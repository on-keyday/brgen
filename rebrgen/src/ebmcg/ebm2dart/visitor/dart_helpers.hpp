/*license*/
#pragma once
#include "../codegen.hpp"

namespace CODEGEN_NAMESPACE {

    // ADR 0044 (the letters of a name): a name of Dart is ASCII, so every other letter is u<hex>
    // (名前 is u540du524d), and a type starts with a capital letter (データ is U30c7u30fcu30bf)
    inline std::string dart_letters(ebm::StatementKind kind, std::string_view written) {
        std::string name(written);
        if (!std::ranges::any_of(written, [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
            return name;
        }
        const bool starts_other = static_cast<unsigned char>(written[0]) >= 0x80;
        name = ebmcodegen::util::escape_name_letters(written, [](std::uint32_t code) {
            return code < 0x80 && (std::isalnum(static_cast<int>(code)) || code == '_');
        });
        if (starts_other && (kind == ebm::StatementKind::STRUCT_DECL || kind == ebm::StatementKind::ENUM_DECL)) {
            name[0] = 'U';
        }
        return name;
    }

    // A string literal of Dart
    inline std::string dart_string_literal(std::string_view s) {
        std::string r = "\"";
        for (unsigned char c : s) {
            if (c == '\\' || c == '"' || c == '$') {
                r += '\\';
                r += char(c);
            }
            else if (c >= 0x20 && c < 0x7f) {
                r += char(c);
            }
            else {
                r += std::format("\\x{:02x}", c);
            }
        }
        r += "\"";
        return r;
    }

    // An integer is an int and a float a double, in a field and in an expression: an f32 is
    // rounded to one where it is written
    enum class DartValue {
        other,
        integer,
        float32,
        float64,
    };

    struct DartTypeInfo {
        DartValue value = DartValue::other;
        bool optional = false;
        std::string kept;  // the type of a field of the type, without `?`: int or double
    };

    template <typename Ctx>
    expected<DartTypeInfo> dart_type_info(Ctx& ctx, const ebm::TypeRef& type_ref) {
        DartTypeInfo info;
        if (is_nil(type_ref)) {
            return info;
        }
        MAYBE(outer, ctx.get(type_ref));
        ebm::TypeRef inner_ref = type_ref;
        if (outer.body.kind == ebm::TypeKind::OPTIONAL) {
            MAYBE(i, outer.body.inner_type());
            inner_ref = i;
            info.optional = true;
        }
        else if (outer.body.kind == ebm::TypeKind::PTR) {
            // a getter gives the field, or null
            MAYBE(i, outer.body.pointee_type());
            inner_ref = i;
            info.optional = true;
        }
        MAYBE(inner, ctx.get(inner_ref));
        switch (inner.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::USIZE:
                info.value = DartValue::integer;
                break;
            case ebm::TypeKind::FLOAT: {
                auto size = inner.body.size();
                info.value = size && size->value() == 32 ? DartValue::float32 : DartValue::float64;
                break;
            }
            case ebm::TypeKind::VARIANT: {
                // a union of integers of a common type
                if (auto desc = inner.body.variant_desc(); desc && !is_nil(desc->common_type)) {
                    MAYBE(sub, dart_type_info(ctx, desc->common_type));
                    sub.optional = sub.optional || info.optional;
                    return sub;
                }
                return info;
            }
            default:
                return info;
        }
        info.kept = info.value == DartValue::integer ? "int" : "double";
        return info;
    }

    // The type of a value of an expression of the type: a local variable has it
    template <typename Ctx>
    expected<std::string> dart_value_type(Ctx& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(info, dart_type_info(ctx, type_ref));
        std::string base;
        switch (info.value) {
            case DartValue::integer:
                base = "int";
                break;
            case DartValue::float32:
            case DartValue::float64:
                base = "double";
                break;
            default: {
                MAYBE(t, ctx.visit(type_ref));
                return t.to_string();
            }
        }
        return info.optional ? base + "?" : base;
    }

    // a field keeps the value of an expression as it is
    inline bool dart_same_as_value(const DartTypeInfo&) {
        return true;
    }

    // A value kept as the type, as a value of an expression
    template <typename Ctx>
    expected<std::string> dart_to_value(Ctx& ctx, const ebm::TypeRef& type_ref, std::string kept) {
        MAYBE(info, dart_type_info(ctx, type_ref));
        (void)info;
        return kept;
    }

    // A value of an expression of the type `from`, as a value kept as the type `to`: its low bits,
    // as a cast of .bgn takes them. A value that is not set is an error where one is needed.
    template <typename Ctx>
    expected<std::string> dart_to_kept(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        if (value == "null") {
            return value;
        }
        MAYBE(from_info, dart_type_info(ctx, from));
        MAYBE(to_info, dart_type_info(ctx, to));
        if (from_info.optional && !to_info.optional) {
            value = std::format("Bgn.unwrap({})", value);
            from_info.optional = false;
        }
        return value;
    }

    // A value of an expression of the type `from`, as one of the type `to` in an expression
    template <typename Ctx>
    expected<std::string> dart_to_value_of(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(from_info, dart_type_info(ctx, from));
        MAYBE(to_info, dart_type_info(ctx, to));
        if (from_info.optional && !to_info.optional) {
            return std::format("Bgn.unwrap({})", value);
        }
        return value;
    }

    // The first value of a field or an element of an array of the type
    template <typename Ctx>
    expected<std::string> dart_kept_default(Ctx& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(info, dart_type_info(ctx, type_ref));
        if (info.optional) {
            return std::string("null");
        }
        switch (info.value) {
            case DartValue::integer:
                return std::string("0");
            case DartValue::float32:
                return std::string("0.0");
            case DartValue::float64:
                return std::string("0.0");
            default: {
                MAYBE(d, as_DEFAULT_VALUE(ctx, type_ref));
                return d.to_string();
            }
        }
    }

    // An array of bytes is a Uint8List
    template <typename Ctx>
    bool dart_is_bytes(Ctx& ctx, const ebm::TypeRef& type_ref) {
        return is_bytes_type(ctx, type_ref).has_value();
    }

    template <typename Ctx>
    bool dart_is_bytes_expr(Ctx& ctx, const ebm::ExpressionRef& ref) {
        auto expr = ctx.get(ref);
        return expr && dart_is_bytes(ctx, expr->body.type);
    }

    // A field and an element of an array (a variable is not one)
    template <typename Ctx>
    bool dart_is_kept_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        auto expr = ctx.get(target);
        if (!expr) {
            return false;
        }
        if (expr->body.kind == ebm::ExpressionKind::INDEX_ACCESS || expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
            return true;
        }
        if (expr->body.kind == ebm::ExpressionKind::IDENTIFIER) {
            auto id = expr->body.id();
            if (!id) {
                return false;
            }
            auto field = ctx.template get_field<"field_decl">(from_weak(*id));
            return field && !is_nil(field->parent_struct);
        }
        return false;
    }

    template <typename Ctx>
    expected<std::string> dart_place(Ctx& ctx, const ebm::ExpressionRef& target);

    // `place = value`: the value is converted to the type of the place
    template <typename Ctx>
    expected<CodeWriter> dart_store(Ctx& ctx, const ebm::ExpressionRef& target, const ebm::TypeRef& value_type, std::string value) {
        MAYBE(expr, ctx.get(target));
        // A variable that refers to an element is the element
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return dart_store(ctx, var->initial_value, value_type, std::move(value));
            }
        }
        MAYBE(place, dart_place(ctx, target));
        std::string converted;
        if (dart_is_kept_place(ctx, target)) {
            MAYBE(k, dart_to_kept(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        else {
            MAYBE(k, dart_to_value_of(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        CodeWriter w;
        w.writeln(place, " = ", converted, ";");
        return w;
    }

    // An expression as a place to assign to: an element of an array is `a[i]` with its index checked
    template <typename Ctx>
    expected<std::string> dart_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        MAYBE(expr, ctx.get(target));
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return dart_place(ctx, var->initial_value);
            }
        }
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(place, dart_place(ctx, base));
            MAYBE(index_str, ctx.visit(index));
            return std::format("{0}[Bgn.index({0}.length, {1})]", place, index_str.to_string());
        }
        if (expr.body.kind == ebm::ExpressionKind::MEMBER_ACCESS || expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            auto saved = ctx.config().as_place;
            ctx.config().as_place = true;
            auto s = ctx.visit(target);
            ctx.config().as_place = saved;
            if (!s) {
                return unexpect_error(std::move(s.error()));
            }
            return s->to_string();
        }
        MAYBE(s, ctx.visit(target));
        return s.to_string();
    }

    // The type of the value of an enum
    template <typename Ctx>
    expected<std::string> dart_enum_raw_type(Ctx& ctx, ebm::StatementRef enum_ref) {
        MAYBE(decl, ctx.template get_field<"enum_decl">(enum_ref));
        if (is_nil(decl.base_type)) {
            return std::string("int");
        }
        MAYBE(base, ctx.visit(decl.base_type));
        return base.to_string();
    }

    // The enum of the type from an int
    template <typename Ctx>
    expected<std::string> dart_int_to_enum(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, enum_of(ctx, type_ref));
        if (!e) {
            return std::string(v);
        }
        return std::format("{}({})", ctx.identifier(*e), v);
    }

    inline std::string dart_enum_to_int(std::string_view v) {
        return std::format("({}).value", v);
    }

    // How the reader or the writer of the runtime takes or gives an integer or a float of whole
    // bytes: the method, the number of bytes and the order of them.
    struct DartScalarIO {
        std::string method;  // uint, int or float
        std::uint64_t bytes = 0;
        std::string little;  // true, false or the order of this machine
    };

    template <typename Ctx>
    expected<std::optional<DartScalarIO>> dart_scalar_io(Ctx& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(io, ebmcodegen::util::scalar_io_of(ctx, type_ref, attribute, size));
        if (!io) {
            return std::nullopt;
        }
        return std::optional<DartScalarIO>(DartScalarIO{std::string(io->method()), io->bytes, io->order("true", "false", "Bgn.le()")});
    }

    // The kind of an error, a value of BgnErrorKind
    inline std::string_view dart_error_kind(ebm::ErrorKind kind) {
        switch (kind) {
            case ebm::ErrorKind::SHORT_INPUT:
                return "BgnErrorKind.shortInput";
            case ebm::ErrorKind::INVALID:
                return "BgnErrorKind.invalid";
            case ebm::ErrorKind::VALUE:
                return "BgnErrorKind.value";
            case ebm::ErrorKind::SHORT_OUTPUT:
                return "BgnErrorKind.shortOutput";
            case ebm::ErrorKind::UNSUPPORTED:
                return "BgnErrorKind.unsupported";
            default:
                return "BgnErrorKind.unspecified";
        }
    }

    // A failure (ADR 0074). what: an expression of Dart. The place comes from placedIn(), where the
    // error leaves the decode.
    inline std::string dart_new_error(ebm::ErrorKind kind, std::string_view path, std::string_view what) {
        return std::format("BgnException.of({}, {}, {})", dart_error_kind(kind), dart_string_literal(path), what);
    }

    // The variable of Dart with the place of the bytes of a field in the input (util::RangeSourcePlaces)
    inline std::string dart_place_variable(std::string_view variable) {
        return std::format("bgn{}", variable);
    }

    // The place of an error (BgnException only: another error, of a fn of the user, passes as it
    // is) and what it means for the one outside. call: placedIn, inRange, inWholeInput or inEncode,
    // with its arguments
    inline void dart_write_guarded(CodeWriter& w, const CodeWriter& inner, std::string_view call) {
        w.writeln("try {");
        {
            auto scope = w.indent_scope();
            w.write(inner);
        }
        w.writeln("} on BgnException catch (bgn_e) {");
        w.indent_writeln("bgn_e.", call, ";");
        w.indent_writeln("rethrow;");
        w.writeln("}");
    }

}  // namespace CODEGEN_NAMESPACE
