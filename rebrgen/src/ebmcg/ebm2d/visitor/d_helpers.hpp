/*license*/
#pragma once
#include "../codegen.hpp"
#include <unordered_set>

namespace CODEGEN_NAMESPACE {

    // The keywords of D (2.113)
    inline const std::unordered_set<std::string>& d_keywords() {
        static const std::unordered_set<std::string> words = {
            "abstract", "alias", "align", "asm", "assert", "auto", "body", "bool", "break", "byte", "case", "cast",
            "catch", "cdouble", "cent", "cfloat", "char", "class", "const", "continue", "creal", "dchar", "debug",
            "default", "delegate", "delete", "deprecated", "do", "double", "else", "enum", "export", "extern",
            "false", "final", "finally", "float", "for", "foreach", "foreach_reverse", "function", "goto",
            "idouble", "if", "ifloat", "immutable", "import", "in", "inout", "int", "interface", "invariant",
            "ireal", "is", "lazy", "long", "macro", "mixin", "module", "new", "nothrow", "null", "out", "override",
            "package", "pragma", "private", "protected", "public", "pure", "real", "ref", "return", "scope",
            "shared", "short", "static", "struct", "super", "switch", "synchronized", "template", "this", "throw",
            "true", "try", "typeid", "typeof", "ubyte", "ucent", "uint", "ulong", "union", "unittest", "ushort",
            "version", "void", "wchar", "while", "with"};
        return words;
    }

    // The names that the generated code has of its own, or that D gives a type or a struct:
    // a name of the .bgn that is one of them gets `_` after it (ADR 0082). The functions of the
    // runtime start with `bgn` and its types with `Bgn`.
    inline bool d_is_reserved(std::string_view name) {
        static const std::unordered_set<std::string> reserved = {
            // the properties of every type and of an enum
            "init", "sizeof", "alignof", "mangleof", "stringof", "tupleof", "min", "max",
            // the names of the generated code
            "decode", "decodeNext", "decodeInto", "encode", "encodeTo", "object", "string", "size_t", "ptrdiff_t",
            "Object", "Exception", "Error", "std", "core", "input", "pos", "buf", "main"};
        return reserved.contains(std::string(name)) || name.starts_with("bgn") || name.starts_with("Bgn");
    }

    // A name of D for a name of the .bgn: a keyword and a reserved name get `_` after them
    inline std::string d_fix_name(std::string name) {
        if (name.empty()) {
            return "x_";
        }
        // D reserves the names that start with `__`
        if (name.starts_with("__")) {
            name.insert(0, "x");
        }
        if (d_keywords().contains(name) || d_is_reserved(name)) {
            name += "_";
        }
        return name;
    }

    // the functions of a format that encode and decode it keep their names: `encode` and `decode`
    // are overloads of the public ones (ADR 0082)
    inline void d_set_identifier_modifier(auto&& ctx) {
        auto* module_ = &ctx.module();
        ctx.module().set_identifier_modifier([module_](ebm::StatementRef ref, std::string& name) {
            if (auto stmt = module_->get_statement(ref)) {
                if (auto fd = stmt->body.func_decl(); fd && (fd->kind == ebm::FunctionKind::ENCODE || fd->kind == ebm::FunctionKind::DECODE)) {
                    return;
                }
            }
            name = d_fix_name(std::move(name));
        });
    }

    // a name made of two
    inline std::string d_name(std::string_view a, std::string_view b) {
        auto r = std::string(a) + std::string(b);
        if (d_keywords().contains(r)) {
            r += "_";
        }
        return r;
    }

    // The D integer that holds an integer of n bits: the smallest of 8, 16, 32 and 64 bits
    inline std::string d_int_type(std::uint64_t bits, bool is_signed) {
        if (bits <= 8) return is_signed ? "byte" : "ubyte";
        if (bits <= 16) return is_signed ? "short" : "ushort";
        if (bits <= 32) return is_signed ? "int" : "uint";
        return is_signed ? "long" : "ulong";
    }

    // A string literal of D
    inline std::string d_string_literal(std::string_view s) {
        std::string r = "\"";
        for (unsigned char c : s) {
            if (c == '\\' || c == '"') {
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

    // An integer, a float or an optional of one is kept in a field, a parameter or an element of
    // an array as the type of its width, and is a long or a double in an expression
    enum class DValue {
        other,
        integer,
        float32,
        float64,
    };

    struct DTypeInfo {
        DValue value = DValue::other;
        bool optional = false;
        std::string kept;  // the type of a field of the type, without the BgnOpt
    };

    template <typename Ctx>
    expected<DTypeInfo> d_type_info(Ctx& ctx, const ebm::TypeRef& type_ref) {
        DTypeInfo info;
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
            // a getter gives the field, or none
            MAYBE(i, outer.body.pointee_type());
            inner_ref = i;
            info.optional = true;
        }
        MAYBE(inner_type, ctx.get(inner_ref));
        if (inner_type.body.kind == ebm::TypeKind::RECURSIVE_STRUCT) {
            info.optional = false;  // a pointer: null is none
        }
        switch (inner_type.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::USIZE:
                info.value = DValue::integer;
                break;
            case ebm::TypeKind::FLOAT: {
                auto size = inner_type.body.size();
                info.value = size && size->value() == 32 ? DValue::float32 : DValue::float64;
                break;
            }
            case ebm::TypeKind::VARIANT: {
                // a union of integers of a common type
                if (auto desc = inner_type.body.variant_desc(); desc && !is_nil(desc->common_type)) {
                    MAYBE(sub, d_type_info(ctx, desc->common_type));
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
    expected<std::string> d_value_type(Ctx& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(info, d_type_info(ctx, type_ref));
        std::string base;
        switch (info.value) {
            case DValue::integer:
                base = "long";
                break;
            case DValue::float32:
            case DValue::float64:
                base = "double";
                break;
            default: {
                MAYBE(t, ctx.visit(type_ref));
                return t.to_string();
            }
        }
        return info.optional ? "BgnOpt!(" + base + ")" : base;
    }

    inline bool d_same_as_value(const DTypeInfo& info) {
        return info.value == DValue::other || info.value == DValue::float64 || (info.value == DValue::integer && info.kept == "long");
    }

    inline std::string d_scalar_to_value(DValue v, std::string_view s) {
        switch (v) {
            case DValue::integer:
                return std::format("bgnVal({})", s);
            case DValue::float32:
                return std::format("cast(double) ({})", s);
            default:
                return std::string(s);
        }
    }

    // The one place where an integer of an expression is cut to the width of where it is kept
    inline std::string d_scalar_to_kept(DValue v, std::string_view kept_type, std::string_view s) {
        switch (v) {
            case DValue::integer:
                return std::format("bgnKeep!({})({})", kept_type, s);
            case DValue::float32:
                return std::format("cast(float) ({})", s);
            default:
                return std::string(s);
        }
    }

    // A value kept as the type, as a value of an expression
    template <typename Ctx>
    expected<std::string> d_to_value(Ctx& ctx, const ebm::TypeRef& type_ref, std::string kept) {
        MAYBE(info, d_type_info(ctx, type_ref));
        if (d_same_as_value(info)) {
            return kept;
        }
        if (info.optional) {
            return std::format("bgnMap!(x => {})({})", d_scalar_to_value(info.value, "x"), kept);
        }
        return d_scalar_to_value(info.value, kept);
    }

    // A value of an expression of the type `from`, as a value kept as the type `to`: its low bits,
    // as a cast of .bgn takes them. A value that is not set is an error where one is needed.
    template <typename Ctx>
    expected<std::string> d_to_kept(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(from_info, d_type_info(ctx, from));
        MAYBE(to_info, d_type_info(ctx, to));
        if (value == "bgnNone") {
            if (to_info.optional) {
                MAYBE(t, ctx.visit(to));
                return std::format("({}).init", t.to_string());
            }
            return value;
        }
        if (from_info.optional && !to_info.optional) {
            value = std::format("bgnGet({})", value);
            from_info.optional = false;
        }
        if (!from_info.optional && to_info.optional) {
            if (d_same_as_value(to_info)) {
                return std::format("bgnSome({})", value);
            }
            return std::format("bgnSome({})", d_scalar_to_kept(to_info.value, to_info.kept, value));
        }
        if (d_same_as_value(to_info)) {
            return value;
        }
        if (from_info.optional) {
            return std::format("bgnMap!(x => {})({})", d_scalar_to_kept(to_info.value, to_info.kept, "x"), value);
        }
        return d_scalar_to_kept(to_info.value, to_info.kept, value);
    }

    // A value of an expression of the type `from`, as one of the type `to` in an expression
    template <typename Ctx>
    expected<std::string> d_to_value_of(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(from_info, d_type_info(ctx, from));
        MAYBE(to_info, d_type_info(ctx, to));
        if (from_info.optional && !to_info.optional) {
            return std::format("bgnGet({})", value);
        }
        if (!from_info.optional && to_info.optional && value != "bgnNone") {
            return std::format("bgnSome({})", value);
        }
        if (value == "bgnNone" && to_info.optional) {
            MAYBE(t, d_value_type(ctx, to));
            return std::format("({}).init", t);
        }
        return value;
    }

    // A field and an element of an array keep the type of their width; a variable is a long
    // A variable with the default value, which ebmgen makes for an element that is read: an f32 stays an
    // f32 in it, as a way through an f64 makes a signalling NaN quiet
    template <typename Ctx>
    bool d_is_f32_element(Ctx& ctx, const ebm::VariableDecl& var) {
        auto type = ctx.get(var.var_type);
        return type && type->body.kind == ebm::TypeKind::FLOAT && type->body.size() && type->body.size()->value() == 32 &&
               ctx.is(ebm::ExpressionKind::DEFAULT_VALUE, var.initial_value) && !var.is_reference();
    }

    template <typename Ctx>
    bool d_is_f32_element(Ctx& ctx, const ebm::ExpressionRef& ref) {
        auto expr = ctx.get(ref);
        if (!expr || expr->body.kind != ebm::ExpressionKind::IDENTIFIER || !expr->body.id()) {
            return false;
        }
        auto var = ctx.template get_field<"var_decl">(from_weak(*expr->body.id()));
        return var && d_is_f32_element(ctx, *var);
    }

    template <typename Ctx>
    bool d_is_kept_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        if (d_is_f32_element(ctx, target)) {
            return true;
        }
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
    expected<std::string> d_place(Ctx& ctx, const ebm::ExpressionRef& target);

    // `, "<path>"`: the last argument of a read, for its error (ADR 0074), or nothing
    template <typename Ctx>
    expected<std::string> d_io_path(Ctx& ctx, const ebm::WeakStatementRef& field) {
        if (is_nil(field)) {
            return std::string();
        }
        MAYBE(path, ebmcodegen::util::io_error_path(ctx, from_weak(field)));
        if (path.empty()) {
            return std::string();
        }
        return ", " + d_string_literal(path);
    }

    // The bytes that a value of the type takes in D, about (0 where it is not known: a slice, a
    // pointer, a format of a dynamic size)
    template <typename Ctx>
    std::uint64_t d_array_bytes(Ctx& ctx, const ebm::TypeRef& type_ref) {
        auto type = ctx.get(type_ref);
        if (!type) {
            return 0;
        }
        switch (type->body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::FLOAT: {
                auto size = type->body.size();
                return size ? std::max<std::uint64_t>(1, (size->value() + 7) / 8) : 8;
            }
            case ebm::TypeKind::BOOL:
                return 1;
            case ebm::TypeKind::ARRAY: {
                auto length = type->body.length();
                auto elem = type->body.element_type();
                return length && elem ? length->value() * d_array_bytes(ctx, *elem) : 0;
            }
            case ebm::TypeKind::STRUCT: {
                auto id = type->body.id();
                if (!id) {
                    return 0;
                }
                auto decl = ctx.template get_field<"struct_decl">(from_weak(*id));
                if (!decl) {
                    return 0;
                }
                auto size = decl->size();
                if (size && size->unit == ebm::SizeUnit::BYTE_FIXED) {
                    if (auto v = size->size()) {
                        return v->value();
                    }
                }
                return 0;
            }
            default:
                return 0;
        }
    }

    // A fixed length array is a `T[N]`: a value that may be a slice (what is read, a vector, a
    // mapped array) is made one with the number of elements checked
    template <typename Ctx>
    expected<std::string> d_as_array(Ctx& ctx, const ebm::TypeRef& type_ref, std::string value) {
        MAYBE(type, ctx.get(type_ref));
        if (type.body.kind != ebm::TypeKind::ARRAY || value.ends_with(".init") || value.starts_with("bgnArrFill!") || value.starts_with("bgnZero!")) {
            return value;
        }
        MAYBE(length, type.body.length());
        MAYBE(elem, type.body.element_type());
        MAYBE(elem_type, ctx.visit(elem));
        return std::format("bgnToArr!({}, {})({})", length.value(), elem_type.to_string(), value);
    }

    // `place = value;`: the value is converted to the type of the place
    template <typename Ctx>
    expected<CodeWriter> d_store(Ctx& ctx, const ebm::ExpressionRef& target, const ebm::TypeRef& value_type, std::string value) {
        MAYBE(expr, ctx.get(target));
        // A variable that refers to an element is the element
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return d_store(ctx, var->initial_value, value_type, std::move(value));
            }
        }
        MAYBE(place, d_place(ctx, target));
        std::string converted;
        if (d_is_kept_place(ctx, target)) {
            MAYBE(k, d_to_kept(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        else {
            MAYBE(k, d_to_value_of(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        MAYBE(arr, d_as_array(ctx, expr.body.type, std::move(converted)));
        CodeWriter w;
        w.writeln(place, " = ", arr, ";");
        return w;
    }

    // An expression as a place to assign to: a field is not converted to a long, and an element
    // of an array is `a[i]` with its index checked
    template <typename Ctx>
    expected<std::string> d_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        MAYBE(expr, ctx.get(target));
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return d_place(ctx, var->initial_value);
            }
        }
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(place, d_place(ctx, base));
            MAYBE(index_str, ctx.visit(index));
            return std::format("{0}[bgnIdx({0}, {1})]", place, index_str.to_string());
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
    expected<std::string> d_enum_raw_type(Ctx& ctx, ebm::StatementRef enum_ref) {
        MAYBE(decl, ctx.template get_field<"enum_decl">(enum_ref));
        if (is_nil(decl.base_type)) {
            return std::string("long");
        }
        MAYBE(base, ctx.visit(decl.base_type));
        return base.to_string();
    }

    // The enum of the type from a long
    template <typename Ctx>
    expected<std::string> d_int_to_enum(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, enum_of(ctx, type_ref));
        if (!e) {
            return std::string(v);
        }
        MAYBE(raw, d_enum_raw_type(ctx, *e));
        auto name = ctx.identifier(*e);
        return std::format("cast({}) bgnKeep!({})({})", name, raw, v);
    }

    template <typename Ctx>
    expected<std::string> d_enum_to_int(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, enum_of(ctx, type_ref));
        if (!e) {
            return std::format("bgnVal({})", v);
        }
        MAYBE(raw, d_enum_raw_type(ctx, *e));
        return std::format("bgnVal(cast({}) ({}))", raw, v);
    }

    // How the reader or the writer of the runtime takes or gives an integer or a float of whole
    // bytes: the method, the number of bytes and the order of them.
    struct DScalarIO {
        std::string method;  // uint, int or float
        std::uint64_t bytes = 0;
        std::string little;  // true, false or the order of this machine
    };

    template <typename Ctx>
    expected<std::optional<DScalarIO>> d_scalar_io(Ctx& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(io, ebmcodegen::util::scalar_io_of(ctx, type_ref, attribute, size));
        if (!io) {
            return std::nullopt;
        }
        return std::optional<DScalarIO>(DScalarIO{std::string(io->method()), io->bytes, io->order("true", "false", "bgnLe()")});
    }

}  // namespace CODEGEN_NAMESPACE
