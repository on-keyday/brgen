/*license*/
#pragma once
#include "../codegen.hpp"

namespace ebm2rmw {
    // Every value that is not a number is a place, so `a = b` would only be a second name of b
    const ebmcodegen::util::ValueCopies& value_copies(auto&& ctx) {
        auto& copies = ctx.config().value_copies;
        if (!copies) {
            copies = ebmcodegen::util::find_value_copies(
                ctx, ebmcodegen::util::ValueSharing{.bytes = true, .vector = true, .array = true, .format = true, .constant_parameters = true, .assign_in_place = true});
        }
        return *copies;
    }

    // After the code of the value of a statement: makes it a value of its own, if a change of one of the
    // two is seen in the other
    ebmgen::expected<void> own_value(auto&& ctx, ebm::StatementRef statement, ebm::ExpressionRef value) {
        MAYBE(stmt, ctx.get(statement));
        MAYBE(expr, ctx.get(value));
        auto& env = ctx.config().env;
        if (env.access_instructions().empty()) {
            return {};
        }
        const auto& back = env.access_instructions().back();
        if (value_copies(ctx).copies(get_id(stmt.id), get_id(expr.id))) {
            env.add_instruction({.op = ebm::OpCode::NOP}, std::string(back.str_repr), copy_value_flag, expr.body.type);
            return {};
        }
        switch (ctx.get_kind(expr.body.type).value_or(ebm::TypeKind::VOID)) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::USIZE:
            case ebm::TypeKind::BOOL:
            case ebm::TypeKind::ENUM:
            case ebm::TypeKind::FLOAT:
                // the number and not its place
                if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER || expr.body.kind == ebm::ExpressionKind::MEMBER_ACCESS ||
                    expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS || expr.body.kind == ebm::ExpressionKind::CONDITIONAL ||
                    expr.body.kind == ebm::ExpressionKind::TYPE_CAST) {
                    env.add_instruction({.op = ebm::OpCode::NOP}, std::string(back.str_repr), int_type_flag);
                }
                return {};
            default:
                return {};
        }
    }
}  // namespace ebm2rmw
