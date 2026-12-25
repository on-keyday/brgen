/*license*/
#pragma once
#include "../codegen.hpp"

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

    // The type of the value of an expression: a cast to an optional is not written, and the value
    // is of the type before it
    template <typename Ctx>
    expected<ebm::TypeRef> kotlin_effective_type(Ctx& ctx, const ebm::ExpressionRef& ref) {
        MAYBE(expr, ctx.get(ref));
        if (expr.body.kind == ebm::ExpressionKind::OPTIONAL_OF || expr.body.kind == ebm::ExpressionKind::ADDRESS_OF) {
            MAYBE(target, expr.body.target_expr());
            return kotlin_effective_type(ctx, target);
        }
        if (auto desc = expr.body.type_cast_desc(); desc && !desc->cast_call()) {
            MAYBE(to, ctx.get(expr.body.type));
            MAYBE(from, ctx.get(desc->from_type));
            if (to.body.kind == ebm::TypeKind::OPTIONAL && from.body.kind != ebm::TypeKind::OPTIONAL) {
                return desc->from_type;
            }
        }
        return expr.body.type;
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

    // The element type of an array type, if it is one
    template <typename Ctx>
    std::optional<ebm::TypeRef> kotlin_element_type(Ctx& ctx, const ebm::TypeRef& type_ref) {
        auto type = ctx.get(type_ref);
        if (!type || (type->body.kind != ebm::TypeKind::ARRAY && type->body.kind != ebm::TypeKind::VECTOR)) {
            return std::nullopt;
        }
        if (auto elem = type->body.element_type()) {
            return *elem;
        }
        return std::nullopt;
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

    // The name of a getter property: a field of the format of the same name (a union member of
    // the same name as a field) makes it `name_`
    template <typename Ctx>
    std::string kotlin_accessor_name(Ctx& ctx, const ebm::StatementRef& format, std::string name) {
        auto decl = ctx.template get_field<"struct_decl">(format);
        if (!decl) {
            return name;
        }
        for (auto& f : decl->fields.container) {
            if (ctx.get_kind(f) == ebm::StatementKind::FIELD_DECL && ctx.identifier(f) == name) {
                return name + "_";
            }
        }
        return name;
    }

    // A field and an element of an array keep the type of their width; a variable is a Long
    template <typename Ctx>
    bool kotlin_is_kept_place(Ctx& ctx, const ebm::ExpressionRef& target) {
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
    expected<std::string> kotlin_place(Ctx& ctx, const ebm::ExpressionRef& target);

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

    // The value of a member of an enum: a member whose value is another member has the value of it
    template <typename Ctx>
    expected<std::string> kotlin_enum_member_value(Ctx& ctx, ebm::StatementRef member_ref) {
        MAYBE(member, ctx.template get_field<"enum_member_decl">(member_ref));
        MAYBE(value, ctx.get(member.value));
        if (value.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, value.body.id());
            if (ctx.template get_field<"enum_member_decl">(from_weak(id))) {
                return kotlin_enum_member_value(ctx, from_weak(id));
            }
        }
        if (value.body.kind == ebm::ExpressionKind::ENUM_MEMBER) {
            MAYBE(m, value.body.member());
            MAYBE(m_expr, ctx.get(m));
            if (auto id = m_expr.body.id()) {
                return kotlin_enum_member_value(ctx, from_weak(*id));
            }
        }
        MAYBE(s, ctx.visit(member.value));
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

    template <typename Ctx>
    expected<std::optional<ebm::StatementRef>> kotlin_enum_of(Ctx& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(type, ctx.get(type_ref));
        if (type.body.kind != ebm::TypeKind::ENUM) {
            return std::nullopt;
        }
        MAYBE(id, type.body.id());
        return from_weak(id);
    }

    // The enum of the type from a Long
    template <typename Ctx>
    expected<std::string> kotlin_int_to_enum(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, kotlin_enum_of(ctx, type_ref));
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

    inline bool kotlin_is_u64(const ebm::Type& t) {
        auto size = t.body.size();
        // a count or a length (usize) is unsigned too: a u64 cast to it keeps its bits
        return t.body.kind == ebm::TypeKind::USIZE || (t.body.kind == ebm::TypeKind::UINT && size && size->value() == 64);
    }

    // The lowered statements of an integer or a float of whole bytes only take or give its bytes one
    // by one. Those of a field in a group of bits take it from the bits of the group.
    inline bool kotlin_whole_bytes_lowering(const ebm::LoweredIOStatement* lowered) {
        if (!lowered) {
            return true;
        }
        switch (lowered->lowering_type) {
            case ebm::LoweringIOType::INT_TO_BYTE_ARRAY:
            case ebm::LoweringIOType::ENUM_UNDERLYING_TO_INT:
            case ebm::LoweringIOType::FLOAT_TO_BYTE_ARRAY:
                return true;
            default:
                return false;
        }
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
        MAYBE(type, ctx.get(type_ref));
        KotlinScalarIO io;
        switch (attribute.endian()) {
            case ebm::Endian::little:
                io.little = "true";
                break;
            case ebm::Endian::big:
            case ebm::Endian::unspec:
                io.little = "false";
                break;
            case ebm::Endian::native:
                io.little = "Bgn.le()";
                break;
            default:
                return std::nullopt;
        }
        if (size.unit != ebm::SizeUnit::BYTE_FIXED || !size.size()) {
            return std::nullopt;
        }
        io.bytes = size.size()->value();
        switch (type.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::ENUM:
                if (io.bytes < 1 || io.bytes > 8) {
                    return std::nullopt;
                }
                io.method = attribute.sign() ? "int" : "uint";
                return io;
            case ebm::TypeKind::FLOAT:
                if (io.bytes != 4 && io.bytes != 8) {
                    return std::nullopt;
                }
                io.method = "float";
                return io;
            default:
                return std::nullopt;
        }
    }

}  // namespace CODEGEN_NAMESPACE
