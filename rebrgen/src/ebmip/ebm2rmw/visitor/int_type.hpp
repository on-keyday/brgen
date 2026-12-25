/*license*/
#pragma once
#include "../codegen.hpp"

namespace ebm2rmw {
    // Makes the top of the stack a value of the type, if it is an integer type of a
    // fixed width. Returns true if the type is signed.
    template <class Context>
    bool add_int_type(Context&& ctx, ebm::TypeRef type_ref) {
        auto type = ctx.get(type_ref);
        if (!type || (type->body.kind != ebm::TypeKind::INT && type->body.kind != ebm::TypeKind::UINT)) {
            return false;
        }
        const bool is_signed = type->body.kind == ebm::TypeKind::INT;
        auto& back = ctx.config().env.access_instructions().back();
        if (back.instr.op == ebm::OpCode::PUSH_IMM_INT) {
            return is_signed;  // a literal has its value already
        }
        auto size = type->body.size();
        if (size && size->value() < 64) {
            ctx.config().env.add_instruction({.op = ebm::OpCode::NOP}, back.str_repr, int_type_flag | (is_signed ? int_type_signed : 0) | size->value());
        }
        return is_signed;
    }

    // Extends the sign of the operand that was just pushed, if its type is signed.
    template <class Context>
    bool extend_sign(Context&& ctx, ebm::ExpressionRef operand) {
        auto expr = ctx.get(operand);
        if (!expr || ctx.get_kind(expr->body.type) != ebm::TypeKind::INT) {
            return false;
        }
        return add_int_type(ctx, expr->body.type);
    }
}  // namespace ebm2rmw
