/*license*/
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "ebm/extended_binary_module.hpp"
#include "ebmgen/access.hpp"
#include "ebmgen/converter.hpp"
#include "transform.hpp"

namespace ebmgen {

    // Whether ref is self, or a field or an element that self holds
    static bool is_rooted_in_self(TransformContext& tctx, ebm::ExpressionRef ref) {
        for (;;) {
            auto expr = tctx.expression_repository().get(ref);
            if (!expr) {
                return false;
            }
            if (expr->body.kind == ebm::ExpressionKind::SELF) {
                return true;
            }
            if (expr->body.kind != ebm::ExpressionKind::MEMBER_ACCESS && expr->body.kind != ebm::ExpressionKind::INDEX_ACCESS) {
                return false;
            }
            ref = *expr->body.base();
        }
    }

    // is_mutable says so far whether the function itself stores into its object. A function that calls such
    // a one on its object, or on a part of it, changes the object as well: `encode` with the check `a == f()`,
    // where f stores into a field.
    expected<void> propagate_mutable(TransformContext& tctx) {
        std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> callers;  // function -> those that call it on self
        std::vector<std::uint64_t> changing;
        std::unordered_map<std::uint64_t, ebm::StatementRef> functions;
        for (auto& stmt : tctx.statement_repository().get_all()) {
            if (auto fn = stmt.body.func_decl()) {
                functions.emplace(get_id(stmt.id), stmt.id);
                if (fn->attribute.is_mutable()) {
                    changing.push_back(get_id(stmt.id));
                }
            }
        }
        for (auto& [id, function] : functions) {
            std::unordered_set<std::uint64_t> seen_statements, seen_expressions;
            std::function<void(ebm::StatementRef)> walk_statement;
            std::function<void(ebm::ExpressionRef)> walk_expression;
            auto walk = [&](auto& body) {
                body.visit([&](auto&& visitor, std::string_view name, auto&& value) -> void {
                    using T = std::decay_t<decltype(value)>;
                    if constexpr (std::is_same_v<T, ebm::WeakStatementRef>) {
                        // a declaration, not code of this function
                    }
                    else if constexpr (std::is_same_v<T, ebm::StatementRef>) {
                        walk_statement(value);
                    }
                    else if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                        walk_expression(value);
                    }
                    else {
                        VISITOR_RECURSE(visitor, name, value)
                        else VISITOR_RECURSE_ARRAY(visitor, name, value)
                    }
                });
            };
            walk_statement = [&](ebm::StatementRef ref) {
                if (is_nil(ref) || !seen_statements.insert(get_id(ref)).second) {
                    return;
                }
                auto stmt = tctx.statement_repository().get(ref);
                if (!stmt || (stmt->body.kind == ebm::StatementKind::FUNCTION_DECL && get_id(ref) != id)) {
                    return;
                }
                walk(stmt->body);
            };
            walk_expression = [&](ebm::ExpressionRef ref) {
                if (is_nil(ref) || !seen_expressions.insert(get_id(ref)).second) {
                    return;
                }
                auto expr = tctx.expression_repository().get(ref);
                if (!expr) {
                    return;
                }
                if (auto call = expr->body.call_desc()) {
                    auto callee = tctx.expression_repository().get(call->callee);
                    if (callee && callee->body.kind == ebm::ExpressionKind::MEMBER_ACCESS && is_rooted_in_self(tctx, *callee->body.base())) {
                        auto member = tctx.expression_repository().get(*callee->body.member());
                        if (auto called = member ? member->body.id() : nullptr) {
                            callers[get_id(from_weak(*called))].push_back(id);
                        }
                    }
                }
                walk(expr->body);
            };
            walk_statement(function);
        }
        while (!changing.empty()) {
            const auto called = changing.back();
            changing.pop_back();
            auto found = callers.find(called);
            if (found == callers.end()) {
                continue;
            }
            for (auto caller : found->second) {
                auto stmt = tctx.statement_repository().get(functions.at(caller));
                auto fn = stmt ? stmt->body.func_decl() : nullptr;
                if (!fn) {
                    return unexpect_error("a function has no declaration");
                }
                if (!fn->attribute.is_mutable()) {
                    fn->attribute.is_mutable(true);
                    changing.push_back(caller);
                }
            }
        }
        return {};
    }
}  // namespace ebmgen
