/*license*/
#pragma once
#include "../codegen.hpp"

namespace CODEGEN_NAMESPACE {

    // The Swift integer that holds an integer of n bits: the smallest of 8, 16, 32 and 64 bits
    inline std::string swift_int_type(std::uint64_t bits, bool is_signed) {
        std::uint64_t w = bits <= 8 ? 8 : bits <= 16 ? 16 : bits <= 32 ? 32 : 64;
        return std::format("{}Int{}", is_signed ? "" : "U", w);
    }

    // `(try x)`: each call that can throw is in its own parentheses, so that an operator around it
    // does not need a `try` on its left
    inline std::string swift_try(std::string_view s) {
        return std::format("(try {})", s);
    }

    // `(try (a && b))` when b can throw: the right side of && and || is a closure
    inline std::string swift_try_if_needed(std::string s) {
        if (s.find("try ") != std::string::npos) {
            return std::format("(try {})", s);
        }
        return s;
    }

    // A string literal of Swift
    inline std::string swift_string_literal(std::string_view s) {
        std::string r = "\"";
        for (unsigned char c : s) {
            if (c == '\\' || c == '"') {
                r += '\\';
                r += char(c);
            }
            else if ((c >= 0x20 && c < 0x7f) || c >= 0x80) {
                r += char(c);  // a byte of UTF-8 as it is: the source is UTF-8 (a path of the .bgn may not be ASCII)
            }
            else {
                r += std::format("\\u{{{:x}}}", c);
            }
        }
        r += "\"";
        return r;
    }

    // An integer, a float or an optional of one is kept in a field, a parameter or an element of
    // an array as the type of its width, and is an Int or a Double in an expression
    enum class SwiftValue {
        other,
        integer,
        float32,
        float64,
    };

    struct SwiftTypeInfo {
        SwiftValue value = SwiftValue::other;
        bool optional = false;
        std::string kept;  // the type of a field of the type, without `?`
    };

    template <typename Ctx>
    expected<SwiftTypeInfo> swift_type_info(Ctx& ctx, const ebm::TypeRef& type_ref) {
        SwiftTypeInfo info;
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
            // a getter gives the field, or nil
            MAYBE(i, outer.body.pointee_type());
            inner_ref = i;
            info.optional = true;
        }
        MAYBE(inner_type, ctx.get(inner_ref));
        const ebm::Type* inner = &inner_type;
        switch (inner->body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::USIZE:
                info.value = SwiftValue::integer;
                break;
            case ebm::TypeKind::FLOAT: {
                auto size = inner->body.size();
                info.value = size && size->value() == 32 ? SwiftValue::float32 : SwiftValue::float64;
                break;
            }
            case ebm::TypeKind::VARIANT: {
                // a union of integers of a common type
                if (auto desc = inner->body.variant_desc(); desc && !is_nil(desc->common_type)) {
                    MAYBE(sub, swift_type_info(ctx, desc->common_type));
                    sub.optional = sub.optional || info.optional;
                    return sub;
                }
                return info;
            }
            default:
                return info;
        }
        MAYBE(kept, ctx.visit(inner_ref));
        info.kept = kept.to_string();
        return info;
    }

    // The type of a value of an expression of the type: a local variable has it
    template <typename Ctx>
    expected<std::string> swift_value_type(Ctx& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(info, swift_type_info(ctx, type_ref));
        std::string base;
        switch (info.value) {
            case SwiftValue::integer:
                base = "Int";
                break;
            case SwiftValue::float32:
            case SwiftValue::float64:
                base = "Double";
                break;
            default: {
                MAYBE(t, ctx.visit(type_ref));
                return t.to_string();
            }
        }
        return info.optional ? base + "?" : base;
    }

    inline bool swift_same_as_value(const SwiftTypeInfo& info) {
        return info.value == SwiftValue::other || info.value == SwiftValue::float64 || (info.value == SwiftValue::integer && info.kept == "Int");
    }

    inline std::string swift_scalar_to_value(SwiftValue v, std::string_view s) {
        switch (v) {
            case SwiftValue::integer:
                return std::format("Int(truncatingIfNeeded: {})", s);
            case SwiftValue::float32:
                return std::format("Double({})", s);
            default:
                return std::string(s);
        }
    }

    inline std::string swift_scalar_to_kept(SwiftValue v, std::string_view kept_type, std::string_view s) {
        switch (v) {
            case SwiftValue::integer:
                return std::format("{}(truncatingIfNeeded: {})", kept_type, s);
            case SwiftValue::float32:
                return std::format("Float({})", s);
            default:
                return std::string(s);
        }
    }

    // A value kept as the type, as a value of an expression
    template <typename Ctx>
    expected<std::string> swift_to_value(Ctx& ctx, const ebm::TypeRef& type_ref, std::string kept) {
        MAYBE(info, swift_type_info(ctx, type_ref));
        if (swift_same_as_value(info)) {
            return kept;
        }
        if (info.optional) {
            return std::format("({}).map {{ {} }}", kept, swift_scalar_to_value(info.value, "$0"));
        }
        return swift_scalar_to_value(info.value, kept);
    }

    // A value of an expression of the type `from`, as a value kept as the type `to`: its low bits,
    // as a cast of .bgn takes them. A value that is not set is an error where one is needed.
    template <typename Ctx>
    expected<std::string> swift_to_kept(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        if (value == "nil") {
            return value;
        }
        MAYBE(from_info, swift_type_info(ctx, from));
        MAYBE(to_info, swift_type_info(ctx, to));
        if (from_info.optional && !to_info.optional) {
            value = swift_try(std::format("Bgn.unwrap({})", value));
            from_info.optional = false;
        }
        if (swift_same_as_value(to_info)) {
            return value;
        }
        if (from_info.optional) {
            return std::format("({}).map {{ {} }}", value, swift_scalar_to_kept(to_info.value, to_info.kept, "$0"));
        }
        return swift_scalar_to_kept(to_info.value, to_info.kept, value);
    }

    // A value of an expression of the type `from`, as one of the type `to` in an expression
    template <typename Ctx>
    expected<std::string> swift_to_value_of(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(from_info, swift_type_info(ctx, from));
        MAYBE(to_info, swift_type_info(ctx, to));
        if (from_info.optional && !to_info.optional) {
            return swift_try(std::format("Bgn.unwrap({})", value));
        }
        return value;
    }

    // A field and an element of an array keep the type of their width; a variable is an Int
    template <typename Ctx>
    bool swift_is_kept_place(Ctx& ctx, const ebm::ExpressionRef& target) {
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
            // a field of the format of the method
            auto field = ctx.template get_field<"field_decl">(from_weak(*id));
            return field && !is_nil(field->parent_struct);
        }
        return false;
    }

    template <typename Ctx>
    expected<std::string> swift_place(Ctx& ctx, const ebm::ExpressionRef& target);

    // `place = value`: the value is converted to the type of the place
    template <typename Ctx>
    expected<CodeWriter> swift_store(Ctx& ctx, const ebm::ExpressionRef& target, const ebm::TypeRef& value_type, std::string value) {
        MAYBE(expr, ctx.get(target));
        // A variable that refers to an element is the element
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return swift_store(ctx, var->initial_value, value_type, std::move(value));
            }
        }
        MAYBE(place, swift_place(ctx, target));
        std::string converted;
        if (swift_is_kept_place(ctx, target)) {
            MAYBE(k, swift_to_kept(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        else {
            MAYBE(k, swift_to_value_of(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        CodeWriter w;
        w.writeln(place, " = ", converted);
        return w;
    }

    // An expression as a place to assign to: a field is not converted to an Int, and an element
    // of an array is `a[i]` with its index checked
    template <typename Ctx>
    expected<std::string> swift_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        MAYBE(expr, ctx.get(target));
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return swift_place(ctx, var->initial_value);
            }
        }
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(place, swift_place(ctx, base));
            MAYBE(index_str, ctx.visit(index));
            return std::format("{0}[(try Bgn.idx({0}, {1}))]", place, index_str.to_string());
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

    // The type of the raw value of an enum
    template <typename Ctx>
    expected<std::string> swift_enum_raw_type(Ctx& ctx, ebm::StatementRef enum_ref) {
        MAYBE(decl, ctx.template get_field<"enum_decl">(enum_ref));
        if (is_nil(decl.base_type)) {
            return std::string("Int");
        }
        MAYBE(base, ctx.visit(decl.base_type));
        return base.to_string();
    }

    // The enum of the type from an Int
    template <typename Ctx>
    expected<std::string> swift_int_to_enum(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, enum_of(ctx, type_ref));
        if (!e) {
            return std::string(v);
        }
        MAYBE(raw, swift_enum_raw_type(ctx, *e));
        auto name = ctx.identifier(*e);
        if (raw == "Int") {
            return std::format("{}(rawValue: {})", name, v);
        }
        return std::format("{}(rawValue: {}(truncatingIfNeeded: {}))", name, raw, v);
    }

    inline std::string swift_enum_to_int(std::string_view v) {
        return std::format("Int(truncatingIfNeeded: {}.rawValue)", v);
    }

    // How the reader or the writer of the runtime takes or gives an integer or a float of whole
    // bytes: the method, the number of bytes and the order of them.
    struct SwiftScalarIO {
        std::string method;  // uint, int or float
        std::uint64_t bytes = 0;
        std::string little;  // true, false or the order of this machine
    };

    template <typename Ctx>
    expected<std::optional<SwiftScalarIO>> swift_scalar_io(Ctx& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(io, ebmcodegen::util::scalar_io_of(ctx, type_ref, attribute, size));
        if (!io) {
            return std::nullopt;
        }
        return std::optional<SwiftScalarIO>(SwiftScalarIO{std::string(io->method()), io->bytes, io->order("true", "false", "Bgn.le()")});
    }

    // The kind of an error (ADR 0074), a case of BgnError.Kind
    inline std::string_view swift_error_kind(ebm::ErrorKind kind) {
        switch (kind) {
            case ebm::ErrorKind::SHORT_INPUT:
                return ".shortInput";
            case ebm::ErrorKind::INVALID:
                return ".invalid";
            case ebm::ErrorKind::VALUE:
                return ".value";
            case ebm::ErrorKind::SHORT_OUTPUT:
                return ".shortOutput";
            case ebm::ErrorKind::UNSUPPORTED:
                return ".unsupported";
            default:
                return ".unspecified";
        }
    }

    // A failure (ADR 0074). what: an expression of Swift. The place comes from BgnError.placed(in:),
    // where the error leaves the decode.
    inline std::string swift_new_error(ebm::ErrorKind kind, std::string_view path, std::string_view what) {
        return std::format("BgnError({}, {}, {})", swift_error_kind(kind), swift_string_literal(path), what);
    }

    // The path of the error of a range: that of the first read or write in it
    expected<std::string> swift_range_path(auto&& ctx, const ebm::SubByteRange& range) {
        std::vector<ebm::StatementRef> pending{range.io_statement};
        while (!pending.empty()) {
            const auto ref = pending.back();
            pending.pop_back();
            MAYBE(stmt, ctx.get(ref));
            if (stmt.body.read_data() || stmt.body.write_data()) {
                return ebmcodegen::util::io_error_path(ctx, ref);
            }
            if (auto block = stmt.body.block()) {
                pending.insert(pending.end(), block->container.rbegin(), block->container.rend());
            }
        }
        return std::string();
    }

    // The field whose bytes `input = data` reads, nil if they are not those of a field
    ebm::StatementRef swift_range_source(auto&& ctx, const ebm::SubByteRange& range) {
        auto bytes = range.expression();
        if (!bytes || range.stream_type != ebm::StreamType::INPUT) {
            return {};
        }
        auto id = ctx.template get_field<"member.body.id">(*bytes);
        return id ? from_weak(*id) : ebm::StatementRef{};
    }

    // The variable with the place of the bytes of a field in the input
    inline std::string swift_place_name(ebm::StatementRef field) {
        return std::format("bgn_at{}", get_id(field));
    }

    // Whether another field is read from the bytes of this one
    bool swift_is_range_source(auto&& ctx, ebm::StatementRef field) {
        auto& sources = ctx.config().range_sources;
        if (!sources) {
            sources.emplace();
            for (auto& stmt : ctx.module().module().statements) {
                if (auto range = stmt.body.sub_byte_range()) {
                    if (auto source = swift_range_source(ctx, *range); !is_nil(source)) {
                        sources->insert(get_id(source));
                    }
                }
            }
        }
        return !is_nil(field) && sources->contains(get_id(field));
    }

    // The place of an error (BgnError only: an error of a reader or a fn of the user keeps its type)
    // and what it means for the one outside. method: placed(in:), inRange, inWholeInput or inEncode
    inline void swift_write_guarded(CodeWriter& w, const CodeWriter& inner, std::string_view call) {
        w.writeln("do {");
        {
            auto scope = w.indent_scope();
            w.write(inner);
        }
        w.writeln("} catch let bgn_e as BgnError {");
        w.indent_writeln("throw bgn_e.", call);
        w.writeln("}");
    }

}  // namespace CODEGEN_NAMESPACE
