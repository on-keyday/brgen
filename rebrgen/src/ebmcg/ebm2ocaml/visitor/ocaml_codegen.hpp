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
        auto decl = ctx.template get_field<"func_decl">(fn_ref);
        std::string name(ctx.identifier(fn_ref));
        if (decl) {
            if (is_setter_func(decl->kind)) {
                name = "set_" + name;
            }
            if (!is_nil(decl->parent_format)) {
                return format_value_name(ctx, from_weak(decl->parent_format)) + "__" + name;
            }
        }
        return name;
    }

    // The field `name` of a value of the format that declares it
    template <typename Ctx>
    std::string field_of(Ctx& ctx, std::string base, ebm::StatementRef field_ref) {
        auto decl = ctx.template get_field<"field_decl">(field_ref);
        std::string mod = decl ? type_module(ctx, from_weak(decl->parent_struct)) : std::string("?");
        return std::format("{}.{}.{}", base, mod, ctx.identifier(field_ref));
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
                MAYBE(base_code, ctx.visit(base));
                w.writeln(field_of(ctx, base_code.to_string(), from_weak(member_id)), " <- ", value, ";");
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

}  // namespace CODEGEN_NAMESPACE
