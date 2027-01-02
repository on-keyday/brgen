/*license*/
#pragma once
#include <ebm/extended_binary_module.hpp>
#include <ebmgen/common.hpp>
#include <optional>
#include <vector>

namespace ebmcodegen::util {
    // `x == a or x == b or ...`: each term compares one expression (the same in all of them: EBM
    // keeps one expression for equal ones) with a constant (an enum member or a literal).
    // The condition that a getter of a union gives for "the value is one of the other arms" is
    // one, with a term for each arm: a language whose compiler is slow with a deep `or` (ebm2elixir:
    // 116 terms took minutes and gigabytes to compile) writes it as one test of membership.
    struct EqualityChain {
        ebm::ExpressionRef subject;
        std::vector<ebm::ExpressionRef> values;  // in the order of the terms
    };

    inline bool is_constant_operand(const ebm::Expression& expr) {
        switch (expr.body.kind) {
            case ebm::ExpressionKind::ENUM_MEMBER:
            case ebm::ExpressionKind::LITERAL_INT:
            case ebm::ExpressionKind::LITERAL_INT64:
            case ebm::ExpressionKind::LITERAL_BOOL:
            case ebm::ExpressionKind::LITERAL_CHAR:
                return true;
            default:
                return false;
        }
    }

    // The chain of ref, if it is a logical_or of at least min_terms terms of that form
    template <typename Ctx>
    std::optional<EqualityChain> equality_chain(Ctx& ctx, const ebm::ExpressionRef& ref, size_t min_terms = 3) {
        std::vector<ebm::ExpressionRef> terms;
        // the terms from left to right: `(a or b) or c` and `a or (b or c)` alike
        auto collect = [&](auto&& self, const ebm::ExpressionRef& r) -> bool {
            auto expr = ctx.get(r);
            if (!expr) {
                return false;
            }
            if (expr->body.kind == ebm::ExpressionKind::BINARY_OP && expr->body.bop() && *expr->body.bop() == ebm::BinaryOp::logical_or) {
                return self(self, *expr->body.left()) && self(self, *expr->body.right());
            }
            terms.push_back(r);
            return true;
        };
        if (!collect(collect, ref) || terms.size() < min_terms) {
            return std::nullopt;
        }
        // each term: subject == constant or constant == subject
        std::vector<std::pair<ebm::ExpressionRef, ebm::ExpressionRef>> sides;  // (the other side, the constant)
        for (auto& t : terms) {
            auto expr = ctx.get(t);
            if (!expr || expr->body.kind != ebm::ExpressionKind::BINARY_OP || !expr->body.bop() || *expr->body.bop() != ebm::BinaryOp::equal) {
                return std::nullopt;
            }
            auto left = ctx.get(*expr->body.left());
            auto right = ctx.get(*expr->body.right());
            if (!left || !right) {
                return std::nullopt;
            }
            const bool lc = is_constant_operand(*left), rc = is_constant_operand(*right);
            if (lc == rc) {
                return std::nullopt;
            }
            sides.emplace_back(lc ? *expr->body.right() : *expr->body.left(), lc ? *expr->body.left() : *expr->body.right());
        }
        EqualityChain chain{.subject = sides.front().first};
        for (auto& [subject, value] : sides) {
            if (get_id(subject) != get_id(chain.subject)) {
                return std::nullopt;
            }
            chain.values.push_back(value);
        }
        return chain;
    }
}  // namespace ebmcodegen::util
