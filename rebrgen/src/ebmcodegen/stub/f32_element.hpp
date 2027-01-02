/*license*/
#pragma once
#include <ebm/extended_binary_module.hpp>
#include <ebmgen/access.hpp>

// For the languages whose value of a float in an expression is an f64: a way through an f64 makes a
// signalling NaN quiet, so an f32 that is only read and written stays an f32.
namespace ebmcodegen::util {
    // A variable of an f32 with the default value, which ebmgen makes for an element that is read
    template <typename Ctx>
    bool is_f32_element(Ctx& ctx, const ebm::VariableDecl& var) {
        auto type = ctx.get(var.var_type);
        return type && type->body.kind == ebm::TypeKind::FLOAT && type->body.size() && type->body.size()->value() == 32 &&
               ctx.is(ebm::ExpressionKind::DEFAULT_VALUE, var.initial_value) && !var.is_reference();
    }

    template <typename Ctx>
    bool is_f32_element(Ctx& ctx, const ebm::ExpressionRef& ref) {
        auto expr = ctx.get(ref);
        if (!expr || expr->body.kind != ebm::ExpressionKind::IDENTIFIER || !expr->body.id()) {
            return false;
        }
        auto var = ctx.template get_field<"var_decl">(ebm::from_weak(*expr->body.id()));
        return var && is_f32_element(ctx, *var);
    }
}  // namespace ebmcodegen::util
