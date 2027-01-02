/*license*/
#pragma once
#include "../codegen.hpp"
#include <unordered_set>

namespace CODEGEN_NAMESPACE {

    // The keywords of Julia (1.13), and the words that are keywords in some places
    inline const std::unordered_set<std::string>& jl_keywords() {
        static const std::unordered_set<std::string> words = {
            "baremodule", "begin", "break", "catch", "const", "continue", "do", "else", "elseif", "end", "export",
            "false", "finally", "for", "function", "global", "if", "import", "let", "local", "macro", "module",
            "quote", "return", "struct", "true", "try", "using", "while",
            // keywords in some places
            "abstract", "mutable", "primitive", "type", "where", "in", "isa", "outer", "public", "var"};
        return words;
    }

    // The names that the generated code has of its own, or that every module of Julia has: a name
    // of the .bgn that is one of them gets `_` after it (ADR 0085). The functions of the runtime
    // start with `bgn` and its types with `Bgn`. The generated code names every function and type
    // of Base and Core with the module (`Base.length`), so the others are free.
    inline bool jl_is_reserved(std::string_view name) {
        static const std::unordered_set<std::string> reserved = {
            // every module has them
            "eval", "include", "Base", "Core", "Main",
            // the names of the generated code
            "decode", "encode", "self", "nothing", "missing"};
        return reserved.contains(std::string(name)) || name.starts_with("bgn") || name.starts_with("Bgn");
    }

    // A name of Julia for a name of the .bgn: a keyword and a reserved name get `_` after them
    inline std::string jl_fix_name(std::string name) {
        if (name.empty()) {
            return "x_";
        }
        if (jl_keywords().contains(name) || jl_is_reserved(name)) {
            name += "_";
        }
        return name;
    }

    // the functions of a format that encode and decode it keep their names: `encode` and `decode`
    // are methods of the public ones, of other arguments (ADR 0085)
    // module_names: the names of the module (types, functions, variables of the file), which a
    // local variable or a parameter of the same name would hide in a function (`size = size(x)`
    // is an error of Julia): those get `_` too. globals: the ids of the variables of the file
    inline void jl_set_identifier_modifier(auto&& ctx, std::shared_ptr<const std::set<std::string>> module_names = nullptr,
                                           std::shared_ptr<const std::set<std::uint64_t>> globals = nullptr) {
        auto* module_ = &ctx.module();
        ctx.module().set_identifier_modifier([module_, module_names, globals](ebm::StatementRef ref, std::string& name) {
            auto stmt = module_->get_statement(ref);
            if (stmt) {
                if (auto fd = stmt->body.func_decl(); fd && (fd->kind == ebm::FunctionKind::ENCODE || fd->kind == ebm::FunctionKind::DECODE)) {
                    return;
                }
            }
            name = jl_fix_name(std::move(name));
            if (module_names && stmt &&
                (stmt->body.kind == ebm::StatementKind::PARAMETER_DECL ||
                 (stmt->body.kind == ebm::StatementKind::VARIABLE_DECL && !globals->contains(get_id(ref))))) {
                while (module_names->contains(name)) {
                    name += "_";
                }
            }
        });
    }

    // a name made of two
    inline std::string jl_name(std::string_view a, std::string_view b) {
        auto r = std::string(a) + std::string(b);
        if (jl_keywords().contains(r)) {
            r += "_";
        }
        return r;
    }

    // The Julia integer that holds an integer of n bits: the smallest of 8, 16, 32 and 64 bits
    inline std::string jl_int_type(std::uint64_t bits, bool is_signed) {
        if (bits <= 8) return is_signed ? "Core.Int8" : "Core.UInt8";
        if (bits <= 16) return is_signed ? "Core.Int16" : "Core.UInt16";
        if (bits <= 32) return is_signed ? "Core.Int32" : "Core.UInt32";
        return is_signed ? "Core.Int64" : "Core.UInt64";
    }

    // A string literal of Julia (`$` is an interpolation there)
    inline std::string jl_string_literal(std::string_view s) {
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

    // An integer, a float or an optional of one is kept in a field, a parameter or an element of
    // an array as the type of its width, and is an Int64 or a Float64 in an expression
    enum class JlValue {
        other,
        integer,
        float32,
        float64,
    };

    struct JlTypeInfo {
        JlValue value = JlValue::other;
        bool optional = false;
        std::string kept;  // the type of a field of the type, without the Union with Nothing
    };

    template <typename Ctx>
    expected<JlTypeInfo> jl_type_info(Ctx& ctx, const ebm::TypeRef& type_ref) {
        JlTypeInfo info;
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
            // a getter gives the field, or nothing
            MAYBE(i, outer.body.pointee_type());
            inner_ref = i;
            info.optional = true;
        }
        MAYBE(inner_type, ctx.get(inner_ref));
        if (inner_type.body.kind == ebm::TypeKind::RECURSIVE_STRUCT) {
            info.optional = false;  // a Union with Nothing of itself
        }
        switch (inner_type.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::USIZE:
                info.value = JlValue::integer;
                break;
            case ebm::TypeKind::FLOAT: {
                auto size = inner_type.body.size();
                info.value = size && size->value() == 64 ? JlValue::float64 : JlValue::float32;
                break;
            }
            case ebm::TypeKind::VARIANT: {
                // a union of integers of a common type
                if (auto desc = inner_type.body.variant_desc(); desc && !is_nil(desc->common_type)) {
                    MAYBE(sub, jl_type_info(ctx, desc->common_type));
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
    expected<std::string> jl_value_type(Ctx& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(info, jl_type_info(ctx, type_ref));
        std::string base;
        switch (info.value) {
            case JlValue::integer:
                base = "Core.Int64";
                break;
            case JlValue::float32:
            case JlValue::float64:
                base = "Core.Float64";
                break;
            default: {
                MAYBE(t, ctx.visit(type_ref));
                return t.to_string();
            }
        }
        return info.optional ? "Core.Union{Core.Nothing, " + base + "}" : base;
    }

    inline bool jl_same_as_value(const JlTypeInfo& info) {
        return info.value == JlValue::other || info.value == JlValue::float64 || (info.value == JlValue::integer && info.kept == "Core.Int64");
    }

    inline std::string jl_scalar_to_value(JlValue v, std::string_view s) {
        switch (v) {
            case JlValue::integer:
                return std::format("bgnval({})", s);
            case JlValue::float32:
                return std::format("Core.Float64({})", s);
            default:
                return std::string(s);
        }
    }

    // The one place where an integer of an expression is cut to the width of where it is kept
    inline std::string jl_scalar_to_kept(JlValue v, std::string_view kept_type, std::string_view s) {
        switch (v) {
            case JlValue::integer:
                return std::format("bgnkeep({}, {})", kept_type, s);
            case JlValue::float32:
                return std::format("{}({})", kept_type, s);
            default:
                return std::string(s);
        }
    }

    // A value kept as the type, as a value of an expression
    template <typename Ctx>
    expected<std::string> jl_to_value(Ctx& ctx, const ebm::TypeRef& type_ref, std::string kept) {
        MAYBE(info, jl_type_info(ctx, type_ref));
        if (jl_same_as_value(info)) {
            return kept;
        }
        if (info.optional) {
            return std::format("bgnmap(x -> {}, {})", jl_scalar_to_value(info.value, "x"), kept);
        }
        return jl_scalar_to_value(info.value, kept);
    }

    // A value of an expression of the type `from`, as a value kept as the type `to`: its low bits,
    // as a cast of .bgn takes them. A value that is not set is an error where one is needed.
    template <typename Ctx>
    expected<std::string> jl_to_kept(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(from_info, jl_type_info(ctx, from));
        MAYBE(to_info, jl_type_info(ctx, to));
        if (value == "nothing") {
            return value;
        }
        if (from_info.optional && !to_info.optional) {
            value = std::format("bgnget({})", value);
            from_info.optional = false;
        }
        if (jl_same_as_value(to_info)) {
            return value;
        }
        if (from_info.optional) {
            return std::format("bgnmap(x -> {}, {})", jl_scalar_to_kept(to_info.value, to_info.kept, "x"), value);
        }
        return jl_scalar_to_kept(to_info.value, to_info.kept, value);
    }

    // A value of an expression of the type `from`, as one of the type `to` in an expression
    template <typename Ctx>
    expected<std::string> jl_to_value_of(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(from_info, jl_type_info(ctx, from));
        MAYBE(to_info, jl_type_info(ctx, to));
        if (from_info.optional && !to_info.optional) {
            return std::format("bgnget({})", value);
        }
        return value;
    }

    // A field and an element of an array keep the type of their width; a variable is an Int64
    template <typename Ctx>
    bool jl_is_kept_place(Ctx& ctx, const ebm::ExpressionRef& target) {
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
    expected<std::string> jl_place(Ctx& ctx, const ebm::ExpressionRef& target);

    // `, "<path>"`: the last argument of a read, for its error (ADR 0074), or nothing
    template <typename Ctx>
    expected<std::string> jl_io_path(Ctx& ctx, const ebm::WeakStatementRef& field) {
        if (is_nil(field)) {
            return std::string();
        }
        MAYBE(path, ebmcodegen::util::io_error_path(ctx, from_weak(field)));
        if (path.empty()) {
            return std::string();
        }
        return ", " + jl_string_literal(path);
    }

    // `place = value`: the value is converted to the type of the place
    template <typename Ctx>
    expected<CodeWriter> jl_store(Ctx& ctx, const ebm::ExpressionRef& target, const ebm::TypeRef& value_type, std::string value) {
        MAYBE(expr, ctx.get(target));
        // A variable that refers to an element is the element
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return jl_store(ctx, var->initial_value, value_type, std::move(value));
            }
        }
        MAYBE(place, jl_place(ctx, target));
        std::string converted;
        if (jl_is_kept_place(ctx, target)) {
            MAYBE(k, jl_to_kept(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        else {
            MAYBE(k, jl_to_value_of(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        CodeWriter w;
        w.writeln(place, " = ", converted);
        return w;
    }

    // An expression as a place to assign to: a field is not converted to an Int64, and an element
    // of a vector is `a[i]` with its index (from 0) checked
    template <typename Ctx>
    expected<std::string> jl_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        MAYBE(expr, ctx.get(target));
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return jl_place(ctx, var->initial_value);
            }
        }
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(place, jl_place(ctx, base));
            // the index is a value (an Int64), not a place
            auto saved = ctx.config().as_place;
            ctx.config().as_place = false;
            auto index_res = ctx.visit(index);
            ctx.config().as_place = saved;
            if (!index_res) {
                return unexpect_error(std::move(index_res.error()));
            }
            auto& index_str = *index_res;
            return std::format("{0}[bgnidx({0}, {1})]", place, index_str.to_string());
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
    expected<std::string> jl_enum_raw_type(Ctx& ctx, ebm::StatementRef enum_ref) {
        MAYBE(decl, ctx.template get_field<"enum_decl">(enum_ref));
        if (is_nil(decl.base_type)) {
            return std::string("Core.Int64");
        }
        MAYBE(base, ctx.visit(decl.base_type));
        return base.to_string();
    }

    // The enum of the type from an Int64
    template <typename Ctx>
    expected<std::string> jl_int_to_enum(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, enum_of(ctx, type_ref));
        if (!e) {
            return std::string(v);
        }
        MAYBE(raw, jl_enum_raw_type(ctx, *e));
        auto name = ctx.identifier(*e);
        return std::format("{}(bgnkeep({}, {}))", name, raw, v);
    }

    template <typename Ctx>
    expected<std::string> jl_enum_to_int(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, enum_of(ctx, type_ref));
        if (!e) {
            return std::format("bgnval({})", v);
        }
        return std::format("bgnval(({}).value)", v);
    }

    // How the reader or the writer of the runtime takes or gives an integer or a float of whole
    // bytes: the method, the number of bytes and the order of them.
    struct JlScalarIO {
        std::string method;  // uint, int or float
        std::uint64_t bytes = 0;
        std::string little;  // true, false or the order of this machine
    };

    template <typename Ctx>
    expected<std::optional<JlScalarIO>> jl_scalar_io(Ctx& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(io, ebmcodegen::util::scalar_io_of(ctx, type_ref, attribute, size));
        if (!io) {
            return std::nullopt;
        }
        return std::optional<JlScalarIO>(JlScalarIO{std::string(io->method()), io->bytes, io->order("true", "false", "bgnle()")});
    }

}  // namespace CODEGEN_NAMESPACE
