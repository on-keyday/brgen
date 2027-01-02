/*license*/
#pragma once
#include "value_copy.hpp"
#include <utility>

namespace ebmcodegen::util {

    // For a language that copies a value or moves it, and can refer to one that stays as it is
    struct ValueLifetimes {
        using Id = std::uint64_t;
        // (VARIABLE_DECL, ASSIGNMENT, APPEND or RETURN, its value): the value is a variable that is not used after it
        std::set<std::pair<Id, Id>> last_uses;
        // the variables that are only read, and whose value is in a place that stays the same as well:
        // they can be a reference to the place
        std::set<Id> references;
        // the variables and the parameters that are stored into, all of them or a part
        std::set<Id> stored;
        // the parameters that are only read, by a function that changes nothing outside of it: they can
        // be a reference to the argument
        std::set<Id> read_parameters;
    };

    template <class Ctx>
    struct ValueLifetimeAnalysis : ValueCopyAnalysis<Ctx> {
        using Base = ValueCopyAnalysis<Ctx>;
        using Id = Base::Id;
        using Node = Base::Node;
        using Place = Base::Place;
        using Base::changes_of;
        using Base::ctx;
        using Base::each;
        using Base::each_after;
        using Base::function_of;
        using Base::is_shared;
        using Base::is_store;
        using Base::place_of;
        using Base::statement_ref;
        using Base::tree_of;

        // the variables of the function that are stored into, in any way
        std::set<Id> stored_variables(Node& root) {
            std::set<Id> variables;
            auto add = [&](const std::optional<Place>& place) {
                if (place && !place->of_self && !place->path.empty()) {
                    variables.insert(place->path[0]);
                }
            };
            std::set<Id> seen;
            auto add_calls = [&](auto&& self, const char* name, const auto& value) -> void {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                    auto expr = is_nil(value) || !seen.insert(get_id(value)).second ? nullptr : ctx.get(value);
                    if (!expr) {
                        return;
                    }
                    if (auto call = expr->body.call_desc()) {
                        std::optional<Place> receiver;
                        Id id = 0;
                        if (function_of(call->callee, receiver, id) && changes_of(id).self) {
                            add(receiver);
                        }
                    }
                    expr->body.visit(self);
                }
                else if constexpr (std::is_same_v<T, ebm::StatementRef> || std::is_same_v<T, ebm::WeakStatementRef>) {
                    // a statement in it has its own node
                }
                else if constexpr (std::is_pointer_v<T>) {
                    if (value) {
                        self(self, name, *value);
                    }
                }
                else if constexpr (requires { value.begin(); value.end(); typename T::value_type; }) {
                    if constexpr (std::is_class_v<typename T::value_type>) {
                        for (auto& elem : value) {
                            self(self, name, elem);
                        }
                    }
                }
                else if constexpr (requires { value.visit(self); }) {
                    value.visit(self);
                }
            };
            each(root, [&](Node& node) {
                if (!node.stmt) {
                    return;
                }
                node.stmt->body.visit(add_calls);
                if (is_store(node)) {
                    add(place_of(*node.stmt->body.target()));
                }
                else if (auto read = node.stmt->body.read_data()) {
                    add(place_of(read->target));
                }
                else if (auto call = node.stmt->body.fallible_call(); call && !is_nil(call->target)) {
                    add(place_of(call->target));
                }
            });
            return variables;
        }

        void add_lifetimes(const ebm::FunctionDecl& func, ValueLifetimes& lifetimes) {
            auto root = tree_of(func);
            const auto stored = stored_variables(*root);
            lifetimes.stored.insert(stored.begin(), stored.end());
            // something that is changed can be, or be in, the argument
            bool reads_only = !func.attribute.is_mutable();
            for (auto& ref : func.params.container) {
                auto stmt = ctx.get(ref);
                auto param = stmt ? stmt->body.param_decl() : nullptr;
                reads_only = reads_only && param && !param->is_state_variable() && !param->is_runtime_state();
            }
            std::set<Id> read;
            for (auto& ref : func.params.container) {
                auto stmt = ctx.get(ref);
                auto param = stmt ? stmt->body.param_decl() : nullptr;
                if (reads_only && param && is_shared(param->param_type) && !stored.contains(get_id(stmt->id))) {
                    read.insert(get_id(stmt->id));
                }
            }
            struct Move {
                Node* node;
                Id value;
                Id name;
            };
            std::vector<Move> moves;
            std::map<Id, Id> referred;  // a reference -> the variable that it is a part of
            each(*root, [&](Node& node) {
                auto variable = node.stmt ? node.stmt->body.var_decl() : nullptr;
                const bool is_value = node.stmt && (is_store(node) || node.stmt->body.kind == ebm::StatementKind::RETURN);
                const auto value = variable && !variable->is_reference() ? variable->initial_value : is_value ? *node.stmt->body.value() : ebm::ExpressionRef{};
                auto expr = is_nil(value) ? nullptr : ctx.get(value);
                if (!expr || !is_shared(expr->body.type) || expr->body.kind == ebm::ExpressionKind::TYPE_CAST) {
                    return;
                }
                auto place = place_of(value);
                if (!place) {
                    return;
                }
                auto root = place->path.empty() ? nullptr : ctx.get(statement_ref(place->path[0]));
                auto param = root ? root->body.param_decl() : nullptr;
                // a state is one of the caller
                const bool is_variable = root && (root->body.var_decl() || (param && !param->is_state_variable() && !param->is_runtime_state()));
                const bool can_refer = variable && !stored.contains(get_id(node.ref));
                if (is_variable && place->path.size() == 1 && !place->of_self && !place->ends_in_element() && !(can_refer && read.contains(place->path[0]))) {
                    const auto name = place->path[0];
                    bool used = false;
                    each_after(node, name, [&](Node& n) { used = used || n.used.contains(name); });
                    if (is_store(node)) {
                        auto target = place_of(*node.stmt->body.target());
                        used = used || !target || (!target->of_self && !target->path.empty() && target->path[0] == name);
                    }
                    if (!used) {
                        read.erase(name);
                        moves.push_back({&node, get_id(expr->id), name});
                        return;
                    }
                }
                if (!can_refer) {
                    return;
                }
                if (place->of_self) {
                    if (func.attribute.is_mutable()) {
                        return;
                    }
                }
                else if (!is_variable || stored.contains(place->path[0])) {
                    return;
                }
                lifetimes.references.insert(get_id(node.ref));
                if (!place->of_self) {
                    referred.emplace(get_id(node.ref), place->path[0]);
                }
            });
            lifetimes.read_parameters.insert(read.begin(), read.end());
            for (auto& move : moves) {
                // the value stays where it is as long as something refers to it
                bool used = false;
                each_after(*move.node, move.name, [&](Node& n) {
                    for (auto name : n.used) {
                        for (auto found = referred.find(name); found != referred.end(); found = referred.find(found->second)) {
                            used = used || found->second == move.name;
                        }
                    }
                });
                if (!used) {
                    lifetimes.last_uses.emplace(get_id(move.node->ref), move.value);
                }
            }
        }

        ValueLifetimes run() {
            ValueLifetimes lifetimes;
            for (auto& stmt : ctx.module().module().statements) {
                if (auto func = stmt.body.func_decl()) {
                    add_lifetimes(*func, lifetimes);
                }
            }
            return lifetimes;
        }
    };

    ValueLifetimes find_value_lifetimes(auto&& ctx) {
        constexpr ValueSharing all{.bytes = true, .vector = true, .array = true, .format = true};
        // no ASSIGNMENT is known to free the old value of its target (assign_frees is not set)
        const std::set<ValueCopies::Id> freeing;
        return ValueLifetimeAnalysis<std::remove_reference_t<decltype(ctx)>>{{.ctx = ctx, .sharing = all, .freeing = freeing}}.run();
    }

    // Whether the expression is only names, fields that are stored as they are, and elements
    bool is_plain_place(auto&& ctx, ebm::ExpressionRef ref) {
        auto expr = ctx.get(ref);
        if (!expr) {
            return false;
        }
        switch (expr->body.kind) {
            case ebm::ExpressionKind::SELF:
                return true;
            case ebm::ExpressionKind::IDENTIFIER: {
                auto decl = ctx.get(from_weak(*expr->body.id()));
                auto variable = decl ? decl->body.var_decl() : nullptr;
                return decl && (decl->body.param_decl() || (variable && !variable->is_reference()));
            }
            case ebm::ExpressionKind::INDEX_ACCESS:
                return is_plain_place(ctx, *expr->body.base());
            case ebm::ExpressionKind::MEMBER_ACCESS: {
                auto member = ctx.get(*expr->body.member());
                auto id = member ? member->body.id() : nullptr;
                auto decl = id ? ctx.get(from_weak(*id)) : nullptr;
                auto field = decl ? decl->body.field_decl() : nullptr;
                auto parent = field ? ctx.get(from_weak(field->parent_struct)) : nullptr;
                auto fields = parent ? parent->body.struct_decl() : nullptr;
                // a field of a struct that is one of a union is reached through the union
                return fields && !fields->related_variant() && !field->composite_field() && is_plain_place(ctx, *expr->body.base());
            }
            default:
                return false;
        }
    }
}  // namespace ebmcodegen::util
