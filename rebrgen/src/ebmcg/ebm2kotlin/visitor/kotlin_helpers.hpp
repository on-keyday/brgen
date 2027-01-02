/*license*/
#pragma once
#include "../codegen.hpp"
#include <ebmcodegen/stub/f32_element.hpp>

namespace CODEGEN_NAMESPACE {

    // The Kotlin integer that holds an integer of n bits: the smallest of 8, 16, 32 and 64 bits
    inline std::string kotlin_int_type(std::uint64_t bits, bool is_signed) {
        if (bits <= 8) return is_signed ? "Byte" : "UByte";
        if (bits <= 16) return is_signed ? "Short" : "UShort";
        if (bits <= 32) return is_signed ? "Int" : "UInt";
        return is_signed ? "Long" : "ULong";
    }

    // A string literal of Kotlin
    inline std::string kotlin_string_literal(std::string_view s) {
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
                r += std::format("\\u{:04x}", c);
            }
        }
        r += "\"";
        return r;
    }

    // The same for a text of people, in UTF-8: kotlin_string_literal has a character for each byte
    inline std::string kotlin_text_literal(std::string_view s) {
        std::string r = "\"";
        for (unsigned char c : s) {
            if (c == '\\' || c == '"' || c == '$') {
                r += '\\';
            }
            if (c < 0x20) {
                r += std::format("\\u{:04x}", c);
            }
            else {
                r += char(c);
            }
        }
        return r + "\"";
    }

    // A failure (ADR 0074). what: an expression of Kotlin. The place comes from BgnException.inInput, where
    // the error leaves the decode.
    inline std::string kotlin_new_error(ebm::ErrorKind kind, std::string_view path, std::string_view what) {
        return std::format("BgnException(BgnException.Kind.{}, {}, {})", error_kind_name(kind), kotlin_text_literal(path), what);
    }

    // inner, and what an error in it means for the one outside: `how` is a call of BgnException
    inline void kotlin_write_guarded(CodeWriter& w, const CodeWriter& inner, std::string_view how) {
        w.writeln("try {");
        {
            auto scope = w.indent_scope();
            w.write(inner);
        }
        w.writeln("} catch (bgn_e: BgnException) {");
        w.indent_writeln("throw bgn_e.", how);
        w.writeln("}");
    }

    // An integer, a float or an optional of one is kept in a field, a parameter or an element of
    // an array as the type of its width, and is a Long or a Double in an expression
    enum class KotlinValue {
        other,
        integer,
        float32,
        float64,
    };

    struct KotlinTypeInfo {
        KotlinValue value = KotlinValue::other;
        bool optional = false;
        std::string kept;  // the type of a field of the type, without `?`
    };

    template <typename Ctx>
    expected<KotlinTypeInfo> kotlin_type_info(Ctx& ctx, const ebm::TypeRef& type_ref) {
        KotlinTypeInfo info;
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
                info.value = KotlinValue::integer;
                break;
            case ebm::TypeKind::FLOAT: {
                auto size = inner.body.size();
                info.value = size && size->value() == 32 ? KotlinValue::float32 : KotlinValue::float64;
                break;
            }
            case ebm::TypeKind::VARIANT: {
                // a union of integers of a common type
                if (auto desc = inner.body.variant_desc(); desc && !is_nil(desc->common_type)) {
                    MAYBE(sub, kotlin_type_info(ctx, desc->common_type));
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
    expected<std::string> kotlin_value_type(Ctx& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(info, kotlin_type_info(ctx, type_ref));
        std::string base;
        switch (info.value) {
            case KotlinValue::integer:
                base = "Long";
                break;
            case KotlinValue::float32:
            case KotlinValue::float64:
                base = "Double";
                break;
            default: {
                MAYBE(t, ctx.visit(type_ref));
                return t.to_string();
            }
        }
        return info.optional ? base + "?" : base;
    }

    inline bool kotlin_same_as_value(const KotlinTypeInfo& info) {
        return info.value == KotlinValue::other || info.value == KotlinValue::float64 || (info.value == KotlinValue::integer && info.kept == "Long");
    }

    inline std::string kotlin_scalar_to_value(KotlinValue v, bool optional, std::string_view s) {
        const char* dot = optional ? "?." : ".";
        switch (v) {
            case KotlinValue::integer:
                return std::format("({}){}toLong()", s, dot);
            case KotlinValue::float32:
                return std::format("({}){}toDouble()", s, dot);
            default:
                return std::string(s);
        }
    }

    inline std::string kotlin_scalar_to_kept(KotlinValue v, std::string_view kept_type, bool optional, std::string_view s) {
        const char* dot = optional ? "?." : ".";
        switch (v) {
            case KotlinValue::integer:
                return std::format("({}){}to{}()", s, dot, kept_type);
            case KotlinValue::float32:
                return std::format("({}){}toFloat()", s, dot);
            default:
                return std::string(s);
        }
    }

    // A value kept as the type, as a value of an expression
    template <typename Ctx>
    expected<std::string> kotlin_to_value(Ctx& ctx, const ebm::TypeRef& type_ref, std::string kept) {
        MAYBE(info, kotlin_type_info(ctx, type_ref));
        if (kotlin_same_as_value(info)) {
            return kept;
        }
        return kotlin_scalar_to_value(info.value, info.optional, kept);
    }

    // A value of an expression of the type `from`, as a value kept as the type `to`: its low bits,
    // as a cast of .bgn takes them. A value that is not set is an error where one is needed.
    template <typename Ctx>
    expected<std::string> kotlin_to_kept(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        if (value == "null") {
            return value;
        }
        MAYBE(from_info, kotlin_type_info(ctx, from));
        MAYBE(to_info, kotlin_type_info(ctx, to));
        if (from_info.optional && !to_info.optional) {
            value = std::format("Bgn.unwrap({})", value);
            from_info.optional = false;
        }
        if (kotlin_same_as_value(to_info)) {
            return value;
        }
        return kotlin_scalar_to_kept(to_info.value, to_info.kept, from_info.optional, value);
    }

    // A value of an expression of the type `from`, as one of the type `to` in an expression
    template <typename Ctx>
    expected<std::string> kotlin_to_value_of(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(from_info, kotlin_type_info(ctx, from));
        MAYBE(to_info, kotlin_type_info(ctx, to));
        if (from_info.optional && !to_info.optional) {
            return std::format("Bgn.unwrap({})", value);
        }
        return value;
    }

    // The first value of a field or an element of an array of the type
    template <typename Ctx>
    expected<std::string> kotlin_kept_default(Ctx& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(info, kotlin_type_info(ctx, type_ref));
        if (info.optional) {
            return std::string("null");
        }
        switch (info.value) {
            case KotlinValue::integer:
                if (info.kept.starts_with("U")) return std::string("0u");
                if (info.kept == "Long") return std::string("0L");
                return std::string("0");
            case KotlinValue::float32:
                return std::string("0.0f");
            case KotlinValue::float64:
                return std::string("0.0");
            default: {
                MAYBE(d, as_DEFAULT_VALUE(ctx, type_ref));
                return d.to_string();
            }
        }
    }

    // An array of bytes is a ByteArray: its elements are Byte, not UByte
    template <typename Ctx>
    bool kotlin_is_bytes(Ctx& ctx, const ebm::TypeRef& type_ref) {
        return is_bytes_type(ctx, type_ref).has_value();
    }

    template <typename Ctx>
    bool kotlin_is_bytes_expr(Ctx& ctx, const ebm::ExpressionRef& ref) {
        auto expr = ctx.get(ref);
        return expr && kotlin_is_bytes(ctx, expr->body.type);
    }

    // A field and an element of an array keep the type of their width; a variable is a Long
    template <typename Ctx>
    bool kotlin_is_kept_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        auto expr = ctx.get(target);
        if (!expr) {
            return false;
        }
        if (ebmcodegen::util::is_f32_element(ctx, target)) {
            return true;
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
    expected<std::string> kotlin_place(Ctx& ctx, const ebm::ExpressionRef& target);

    // Is the place an f32 that is kept as one? It is read and written without a way through a Double, which
    // makes a signalling NaN quiet
    template <typename Ctx>
    expected<bool> kotlin_keeps_f32(Ctx& ctx, const ebm::ExpressionRef& target) {
        MAYBE(expr, ctx.get(target));
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return kotlin_keeps_f32(ctx, var->initial_value);
            }
        }
        if (!kotlin_is_kept_place(ctx, target)) {
            return false;
        }
        MAYBE(info, kotlin_type_info(ctx, expr.body.type));
        return info.value == KotlinValue::float32 && !info.optional;
    }

    // The f32 in the value of a place that keeps one: x of `(x).toDouble()`. Nothing if the value is of another form
    inline std::optional<std::string> kotlin_f32_of_value(std::string_view value) {
        constexpr std::string_view begin = "(", end = ").toDouble()";
        if (value.size() < begin.size() + end.size() || !value.starts_with(begin) || !value.ends_with(end)) {
            return std::nullopt;
        }
        value.remove_prefix(begin.size());
        value.remove_suffix(end.size());
        int depth = 0;
        for (char c : value) {
            depth += c == '(' ? 1 : c == ')' ? -1 : 0;
            if (depth < 0) {
                return std::nullopt;
            }
        }
        return std::string(value);
    }

    // `place = value`: the value is converted to the type of the place
    template <typename Ctx>
    expected<CodeWriter> kotlin_store(Ctx& ctx, const ebm::ExpressionRef& target, const ebm::TypeRef& value_type, std::string value) {
        MAYBE(expr, ctx.get(target));
        // A variable that refers to an element is the element
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return kotlin_store(ctx, var->initial_value, value_type, std::move(value));
            }
        }
        MAYBE(place, kotlin_place(ctx, target));
        std::string converted;
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            if (kotlin_is_bytes_expr(ctx, base)) {
                // an element of a ByteArray
                MAYBE(v, kotlin_to_value_of(ctx, value_type, expr.body.type, std::move(value)));
                CodeWriter w;
                w.writeln(place, " = (", v, ").toByte()");
                return w;
            }
        }
        if (kotlin_is_kept_place(ctx, target)) {
            MAYBE(k, kotlin_to_kept(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        else {
            MAYBE(k, kotlin_to_value_of(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        CodeWriter w;
        w.writeln(place, " = ", converted);
        return w;
    }

    // An expression as a place to assign to: a field is not converted to a Long, and an element
    // of an array is `a[i]` with its index checked
    template <typename Ctx>
    expected<std::string> kotlin_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        MAYBE(expr, ctx.get(target));
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return kotlin_place(ctx, var->initial_value);
            }
        }
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(place, kotlin_place(ctx, base));
            MAYBE(index_str, ctx.visit(index));
            return std::format("{0}[Bgn.index({0}.size, {1})]", place, index_str.to_string());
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
    expected<std::string> kotlin_enum_raw_type(Ctx& ctx, ebm::StatementRef enum_ref) {
        MAYBE(decl, ctx.template get_field<"enum_decl">(enum_ref));
        if (is_nil(decl.base_type)) {
            return std::string("Long");
        }
        MAYBE(base, ctx.visit(decl.base_type));
        return base.to_string();
    }

    // The enum of the type from a Long
    template <typename Ctx>
    expected<std::string> kotlin_int_to_enum(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, enum_of(ctx, type_ref));
        if (!e) {
            return std::string(v);
        }
        MAYBE(raw, kotlin_enum_raw_type(ctx, *e));
        auto name = ctx.identifier(*e);
        if (raw == "Long") {
            return std::format("{}({})", name, v);
        }
        return std::format("{}(({}).to{}())", name, v, raw);
    }

    inline std::string kotlin_enum_to_int(std::string_view v) {
        return std::format("({}).value.toLong()", v);
    }

    // How the reader or the writer of the runtime takes or gives an integer or a float of whole
    // bytes: the method, the number of bytes and the order of them.
    struct KotlinScalarIO {
        std::string method;  // uint, int or float
        std::uint64_t bytes = 0;
        std::string little;  // true, false or the order of this machine
    };

    template <typename Ctx>
    expected<std::optional<KotlinScalarIO>> kotlin_scalar_io(Ctx& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(io, ebmcodegen::util::scalar_io_of(ctx, type_ref, attribute, size));
        if (!io) {
            return std::nullopt;
        }
        return std::optional<KotlinScalarIO>(KotlinScalarIO{std::string(io->method()), io->bytes, io->order("true", "false", "Bgn.le()")});
    }

}  // namespace CODEGEN_NAMESPACE
