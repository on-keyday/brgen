/*license*/
#pragma once
// The parts of ebm2ocaml that more than one hook uses (ADR 0077)
#include "../codegen.hpp"
#include "ocaml_helpers.hpp"

namespace CODEGEN_NAMESPACE {

    // The value name of a function: `<format>__<name>` for a method, the name for one outside of
    // all formats
    template <typename Ctx>
    std::string function_value_name(Ctx& ctx, ebm::StatementRef fn_ref) {
        auto& c = ctx.config();
        if (auto found = c.ocaml_function_names.find(get_id(fn_ref)); found != c.ocaml_function_names.end()) {
            return found->second;
        }
        auto decl = ctx.template get_field<"func_decl">(fn_ref);
        std::string name(ctx.identifier(fn_ref));
        if (decl) {
            if (is_setter_func(decl->kind)) {
                name = "set_" + name;
            }
            if (!is_nil(decl->parent_format)) {
                name = format_value_name(ctx, from_weak(decl->parent_format)) + "__" + name;
            }
        }
        auto unique = name;
        for (int i = 2; !c.used_ocaml_function_names.insert(unique).second; i++) {
            unique = std::format("{}_{}", name, i);
        }
        c.ocaml_function_names[get_id(fn_ref)] = unique;
        return unique;
    }

    // The field `name` of a value of the format that declares it
    template <typename Ctx>
    std::string field_of(Ctx& ctx, std::string base, ebm::StatementRef field_ref) {
        auto decl = ctx.template get_field<"field_decl">(field_ref);
        std::string mod = decl ? type_module(ctx, from_weak(decl->parent_struct)) : std::string("?");
        return std::format("{}.{}.{}", base, mod, ctx.identifier(field_ref));
    }

    // A type that is written as an option
    template <typename Ctx>
    bool is_option_type(Ctx& ctx, ebm::TypeRef t) {
        return ctx.is(ebm::TypeKind::OPTIONAL, t) || ctx.is(ebm::TypeKind::PTR, t);
    }

    // The type of the value that an option or a pointer holds, or the type itself
    template <typename Ctx>
    ebm::TypeRef value_type(Ctx& ctx, ebm::TypeRef t) {
        if (auto inner = ctx.template get_field<"inner_type">(t); inner && ctx.is(ebm::TypeKind::OPTIONAL, t)) {
            return *inner;
        }
        if (auto inner = ctx.template get_field<"pointee_type">(t); inner && ctx.is(ebm::TypeKind::PTR, t)) {
            return *inner;
        }
        return t;
    }

    // The value that an option (a pointer, a recursive format, a getter that can give nothing)
    // holds, where the value is used; a value that is not there is invalid
    template <typename Ctx>
    expected<std::string> visit_value(Ctx& ctx, ebm::ExpressionRef ref) {
        MAYBE(expr, ctx.get(ref));
        MAYBE(code, ctx.visit(ref));
        auto t = expr.body.type;
        if (expr.body.kind != ebm::ExpressionKind::SELF && (ctx.is(ebm::TypeKind::OPTIONAL, t) || ctx.is(ebm::TypeKind::PTR, t) || ctx.is(ebm::TypeKind::RECURSIVE_STRUCT, t))) {
            return std::format("(Bgn.unwrap \"\" {})", atom(code.to_string()));
        }
        return code.to_string();
    }

    // The value of a member of a union field, as the format of the member: the field holds it
    template <typename Ctx>
    expected<std::string> arm_or_value(Ctx& ctx, ebm::ExpressionRef base, ebm::StatementRef member_struct) {
        MAYBE(base_expr, ctx.get(base));
        MAYBE(base_code_str, visit_value(ctx, base));
        Result base_code(std::move(base_code_str));
        if (!ctx.is(ebm::TypeKind::STRUCT_UNION, base_expr.body.type)) {
            return base_code.to_string();
        }
        MAYBE(type, ctx.get(base_expr.body.type));
        MAYBE(desc, type.body.struct_union_desc());
        MAYBE(name, union_type_name(ctx, base_expr.body.type));
        MAYBE(path, error_path(ctx, from_weak(desc.related_field)));
        return std::format("(match {} with Bgn_t.{}.{} v -> v | _ -> Bgn.fail `Invalid {} \"the union holds another case\")", base_code.to_string(), name, ctx.identifier(member_struct), ocaml_string_literal(path));
    }

    // The loop that is written for a loop: the last of its lowered statements
    template <typename Ctx>
    expected<ebm::StatementRef> written_loop(Ctx& ctx, ebm::StatementRef loop_ref) {
        while (!is_nil(loop_ref)) {
            MAYBE(loop_stmt, ctx.get(loop_ref));
            MAYBE(loop, loop_stmt.body.loop());
            if (is_nil(loop.lowered_statement.id)) {
                break;
            }
            loop_ref = loop.lowered_statement.id;
        }
        return loop_ref;
    }

    // `target <- value`, `target := value` or a function that sets it, as a statement
    template <typename Ctx>
    expected<CodeWriter> ocaml_assign(Ctx& ctx, const ebm::ExpressionRef& target, std::string value) {
        MAYBE(expr, ctx.get(target));
        CodeWriter w;
        switch (expr.body.kind) {
            case ebm::ExpressionKind::IDENTIFIER: {
                MAYBE(id, expr.body.id());
                auto ref = from_weak(id);
                if (auto var = ctx.template get_field<"var_decl">(ref)) {
                    if (var->is_reference()) {
                        return ocaml_assign(ctx, var->initial_value, std::move(value));
                    }
                    if (!ctx.config().ref_variables.contains(get_id(ref))) {
                        return unexpect_error("ebm2ocaml: an assignment to the variable {} that is not a ref", ctx.identifier(ref));
                    }
                    w.writeln(ctx.identifier(ref), " := ", value, ";");
                    return w;
                }
                if (auto field = ctx.template get_field<"field_decl">(ref); field && !is_nil(field->parent_struct)) {
                    w.writeln(field_of(ctx, "this", ref), " <- ", value, ";");
                    return w;
                }
                if (ctx.template get_field<"param_decl">(ref)) {
                    if (!ctx.config().ref_variables.contains(get_id(ref))) {
                        return unexpect_error("ebm2ocaml: an assignment to the parameter {} that is not a ref", ctx.identifier(ref));
                    }
                    w.writeln(ctx.identifier(ref), " := ", value, ";");
                    return w;
                }
                return unexpect_error("ebm2ocaml: an assignment to {}, which is not a variable or a field", ctx.identifier(ref));
            }
            case ebm::ExpressionKind::MEMBER_ACCESS: {
                MAYBE(base, expr.body.base());
                MAYBE(member, expr.body.member());
                MAYBE(member_expr, ctx.get(member));
                MAYBE(member_id, member_expr.body.id());
                auto field = ctx.template get_field<"field_decl">(from_weak(member_id));
                if (!field) {
                    return unexpect_error("ebm2ocaml: an assignment to a member that is not a field");
                }
                MAYBE(base_code, arm_or_value(ctx, base, from_weak(field->parent_struct)));
                w.writeln(field_of(ctx, base_code, from_weak(member_id)), " <- ", value, ";");
                return w;
            }
            case ebm::ExpressionKind::INDEX_ACCESS: {
                MAYBE(base, expr.body.base());
                MAYBE(index, expr.body.index());
                MAYBE(base_expr, ctx.get(base));
                MAYBE(base_code, ctx.visit(base));
                MAYBE(index_code, ctx.visit(index));
                if (is_bytes_type(ctx, base_expr.body.type)) {
                    w.writeln("Bgn.set_byte ", atom(base_code.to_string()), " ", atom(index_code.to_string()), " ", atom(value), ";");
                }
                else {
                    w.writeln("Bgn.set ", atom(base_code.to_string()), " ", atom(index_code.to_string()), " ", atom(value), ";");
                }
                return w;
            }
            default:
                return unexpect_error("ebm2ocaml: an assignment to an expression of kind {}", to_string(expr.body.kind));
        }
    }

    // An integer of one way of holding (Num) as another
    inline std::string convert_num(Num from, Num to, std::string v) {
        if (from == to) {
            return v;
        }
        if (from == Num::int_ && to == Num::int64) {
            return std::format("(Stdlib.Int64.of_int {})", v);
        }
        if (from == Num::int64 && to == Num::int_) {
            return std::format("(Stdlib.Int64.to_int {})", v);
        }
        return v;
    }

    // The value of an expression as a value of the type it is put in (an integer that the two
    // types hold in different ways)
    template <typename Ctx>
    expected<std::string> held_as(Ctx& ctx, ebm::ExpressionRef value, ebm::TypeRef to, std::string v) {
        MAYBE(from_num, num_of_expr(ctx, value));
        MAYBE(to_num, num_of(ctx, to));
        if ((from_num == Num::int_ || from_num == Num::int64) && (to_num == Num::int_ || to_num == Num::int64)) {
            return convert_num(from_num, to_num, std::move(v));
        }
        return v;
    }

}  // namespace CODEGEN_NAMESPACE
