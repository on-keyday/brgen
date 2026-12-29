/*license*/
#pragma once
#include <ebm/extended_binary_module.hpp>
#include <optional>
#include <set>
#include <vector>

// Loops that fill an array with APPEND
namespace ebmcodegen::util {

    // `x` or `self.x`, also in a struct that is a field (`self.s.x`)
    struct ArrayPlace {
        ebm::StatementRef declaration;  // the variable or the field
        bool is_field;
    };

    std::optional<ArrayPlace> array_place(auto&& ctx, ebm::ExpressionRef ref) {
        auto declared = [&](ebm::ExpressionRef name) -> std::optional<ebm::StatementRef> {
            auto expr = ctx.get(name);
            if (!expr || expr->body.kind != ebm::ExpressionKind::IDENTIFIER) {
                return std::nullopt;
            }
            return from_weak(*expr->body.id());
        };
        auto expr = ctx.get(ref);
        if (!expr) {
            return std::nullopt;
        }
        const bool is_field = expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS;
        auto declaration = declared(is_field ? *expr->body.member() : ref);
        if (!declaration) {
            return std::nullopt;
        }
        while (expr && expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
            expr = ctx.get(*expr->body.base());
        }
        if (!expr || (is_field && expr->body.kind != ebm::ExpressionKind::SELF)) {
            return std::nullopt;  // a field of another object: the calls in the loop can use it by another name
        }
        return ArrayPlace{.declaration = *declaration, .is_field = is_field};
    }

    struct AppendInLoop {
        ebm::StatementRef statement;
        ebm::ExpressionRef target;
    };

    // The APPENDs that the statement does itself, not in a loop inside it
    void collect_appends(auto&& ctx, ebm::StatementRef ref, std::vector<AppendInLoop>& appends) {
        auto stmt = ctx.get(ref);
        if (!stmt) {
            return;
        }
        if (stmt->body.kind == ebm::StatementKind::APPEND) {
            appends.push_back({ref, *stmt->body.target()});
        }
        else if (auto block = stmt->body.block()) {
            for (auto& child : block->container) {
                collect_appends(ctx, child, appends);
            }
        }
        else if (auto branch = stmt->body.if_statement()) {
            collect_appends(ctx, branch->then_block, appends);
            collect_appends(ctx, branch->else_block, appends);
        }
        else if (auto store = stmt->body.field_store()) {
            collect_appends(ctx, store->lowered_statement.id, appends);
        }
    }

    // Whether a loop needs the array of `append` before the loop ends: something else in it uses the array,
    // or it returns from the function
    struct ArrayUse {
        ArrayPlace array;
        ebm::StatementRef append;
        bool in_called_function = false;
        std::set<std::uint64_t> seen_statements;
        std::set<std::uint64_t> seen_expressions;

        bool in_body(auto&& ctx, const auto& body) {
            bool found = false;
            auto walk = [&](auto&& self, const char*, const auto& value) -> void {
                using T = std::decay_t<decltype(value)>;
                if (found) {
                    return;
                }
                if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                    found = in_expression(ctx, value);
                }
                else if constexpr (std::is_same_v<T, ebm::StatementRef>) {
                    found = in_statement(ctx, value);
                }
                else if constexpr (std::is_same_v<T, ebm::WeakStatementRef>) {
                    // the declaration of a name, or the loop of a `break`: not a part of the loop
                }
                else if constexpr (std::is_pointer_v<T>) {
                    if (value) {
                        self(self, "", *value);
                    }
                }
                else if constexpr (requires { value.begin(); value.end(); typename T::value_type; }) {
                    if constexpr (std::is_class_v<typename T::value_type>) {
                        for (auto& elem : value) {
                            self(self, "", elem);
                        }
                    }
                }
                else if constexpr (requires { value.visit(self); }) {
                    value.visit(self);
                }
            };
            body.visit(walk);
            return found;
        }

        // `self.f(...)` can use the fields of self
        bool in_function(auto&& ctx, ebm::ExpressionRef callee) {
            auto place = array_place(ctx, callee);
            if (!place) {
                return false;
            }
            auto decl = ctx.get(place->declaration);
            auto func = decl ? decl->body.func_decl() : nullptr;
            if (!func) {
                return false;
            }
            const bool outer = in_called_function;
            in_called_function = true;
            const bool found = in_statement(ctx, func->body);
            in_called_function = outer;
            return found;
        }

        bool in_expression(auto&& ctx, ebm::ExpressionRef ref) {
            if (is_nil(ref) || !seen_expressions.insert(get_id(ref)).second) {
                return false;
            }
            auto expr = ctx.get(ref);
            if (!expr) {
                return false;
            }
            if (expr->body.kind == ebm::ExpressionKind::IDENTIFIER) {
                return get_id(*expr->body.id()) == get_id(array.declaration);
            }
            if (expr->body.kind == ebm::ExpressionKind::CALL && array.is_field && in_function(ctx, expr->body.call_desc()->callee)) {
                return true;
            }
            return in_body(ctx, expr->body);
        }

        bool in_statement(auto&& ctx, ebm::StatementRef ref) {
            if (is_nil(ref) || !seen_statements.insert(get_id(ref)).second) {
                return false;
            }
            auto stmt = ctx.get(ref);
            if (!stmt) {
                return false;
            }
            if (stmt->body.kind == ebm::StatementKind::RETURN && !in_called_function) {
                return true;
            }
            if (get_id(ref) == get_id(append)) {
                return in_expression(ctx, *stmt->body.value());
            }
            if (auto store = stmt->body.field_store(); store && !is_nil(store->lowered_statement.id)) {
                return in_statement(ctx, store->lowered_statement.id);  // the rest of it describes this statement
            }
            return in_body(ctx, stmt->body);
        }
    };

    // The array that the loop appends to, if it is one and the loop does not need it before it ends
    std::optional<ebm::ExpressionRef> array_filled_by(auto&& ctx, const ebm::LoopStatement& loop) {
        std::vector<AppendInLoop> appends;
        collect_appends(ctx, loop.body, appends);
        if (appends.size() != 1) {
            return std::nullopt;
        }
        auto array = array_place(ctx, appends[0].target);
        if (!array) {
            return std::nullopt;
        }
        ArrayUse use{.array = *array, .append = appends[0].statement};
        if (use.in_body(ctx, loop)) {
            return std::nullopt;
        }
        return appends[0].target;
    }

    // `x.length` of a loop with the condition `i < x.length`. Another limit can be a number from the input:
    // that many elements are not made before they are read.
    std::optional<ebm::ExpressionRef> array_size_limit(auto&& ctx, const ebm::LoopStatement& loop) {
        auto condition = loop.condition();
        auto expr = condition ? ctx.get(condition->cond) : nullptr;
        if (!expr || expr->body.kind != ebm::ExpressionKind::BINARY_OP || *expr->body.bop() != ebm::BinaryOp::less) {
            return std::nullopt;
        }
        auto limit = ctx.get(*expr->body.right());
        if (!limit || limit->body.kind != ebm::ExpressionKind::ARRAY_SIZE) {
            return std::nullopt;
        }
        return *expr->body.right();
    }
}  // namespace ebmcodegen::util
