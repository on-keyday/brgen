/*license*/
#pragma once
#include <optional>
#include "../ast.h"
#include "ident.h"

namespace brgen::ast::tool {
    // The value of an expression made only of integer literals and of constants made of them.
    // A cast is not one: `u8(-2)` is the way to write the bits of -2 as an unsigned value.
    // The type of `-2` has only the width of 2, so its sign has to be found this way.
    inline std::optional<__int128> plain_constant(const std::shared_ptr<ast::Expr>& expr) {
        constexpr auto limit = __int128(1) << 64;
        auto in_range = [&](__int128 value) -> std::optional<__int128> {
            if (value <= -limit || value >= limit) {
                return std::nullopt;
            }
            return value;
        };
        if (auto lit = ast::as<ast::IntLiteral>(expr)) {
            if (auto value = lit->parse_as<std::uint64_t>()) {
                return __int128(*value);
            }
            return std::nullopt;
        }
        if (auto paren = ast::as<ast::Paren>(expr)) {
            return plain_constant(paren->expr);
        }
        if (auto identity = ast::as<ast::Identity>(expr)) {
            return plain_constant(identity->expr);
        }
        if (auto unary = ast::as<ast::Unary>(expr)) {
            auto value = unary->op == ast::UnaryOp::minus_sign ? plain_constant(unary->expr) : std::nullopt;
            if (!value) {
                return std::nullopt;
            }
            return -*value;
        }
        if (auto constant = imported_constant(expr)) {
            return plain_constant(constant);
        }
        if (auto ident = ast::as<ast::Ident>(expr)) {
            auto found = lookup_base(ast::cast_to<ast::Ident>(expr));
            auto def = found ? ast::as<ast::Binary>(found->first->base.lock()) : nullptr;
            if (!def || def->op != ast::BinaryOp::const_assign) {
                return std::nullopt;
            }
            return plain_constant(def->right);
        }
        if (auto binary = ast::as<ast::Binary>(expr)) {
            if (binary->op != ast::BinaryOp::add && binary->op != ast::BinaryOp::sub && binary->op != ast::BinaryOp::mul) {
                return std::nullopt;
            }
            auto left = plain_constant(binary->left);
            auto right = left ? plain_constant(binary->right) : std::nullopt;
            if (!right) {
                return std::nullopt;
            }
            __int128 result = 0;
            const bool overflow = binary->op == ast::BinaryOp::add   ? __builtin_add_overflow(*left, *right, &result)
                                  : binary->op == ast::BinaryOp::sub ? __builtin_sub_overflow(*left, *right, &result)
                                                                     : __builtin_mul_overflow(*left, *right, &result);
            return overflow ? std::nullopt : in_range(result);
        }
        return std::nullopt;
    }
}  // namespace brgen::ast::tool
