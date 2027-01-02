/*license*/
#include "../converter.hpp"
#include "helper.hpp"
#include <core/ast/tool/ident.h>
#include <core/ast/traverse.h>
#include <functional>
#include <set>

// The order in which the parts of an expression are evaluated.
//
// The .bgn goes from left to right. C, C++, Go, Nim, OCaml and Ada leave the order of some operands
// open, and Rust refuses an expression that reads an object and calls a function that changes it. So an
// expression with a call that changes something, and with another part that the call could change, is
// taken apart: each such call, and each value to the left of one that it could change, goes into a
// variable in front of the statement. This is how a call that can fail is moved (failing_function.cpp).
namespace ebmgen {

    namespace {
        // the definition of the variable, the parameter or the field that the place is in
        std::shared_ptr<ast::Node> root_definition(std::shared_ptr<ast::Expr> place) {
            while (place) {
                place = strip_paren(place);
                if (auto index = ast::as<ast::Index>(place)) {
                    place = index->expr;
                }
                else if (auto member = ast::as<ast::MemberAccess>(place)) {
                    place = member->target;
                }
                else {
                    break;
                }
            }
            auto ident = ast::as<ast::Ident>(place);
            if (!ident) {
                return nullptr;
            }
            auto base = ast::tool::lookup_base(ast::cast_to<ast::Ident>(place));
            return base ? base->first->base.lock() : nullptr;
        }

        // Something that only the function itself can see: a variable, or a parameter, which is a copy
        bool is_local(ConverterContext& ctx, const std::shared_ptr<ast::Node>& definition) {
            return ast::as<ast::Binary>(definition) || ctx.state().is_function_parameter(definition.get());
        }

        bool is_method(const ast::Function* fn) {
            return fn && ast::as<ast::Format>(fn->belong.lock());
        }

        std::shared_ptr<ast::Expr> object_of_call(const std::shared_ptr<ast::Expr>& callee) {
            auto expr = strip_paren(callee);
            auto member = ast::as<ast::MemberAccess>(expr);
            return member ? member->target : nullptr;
        }
    }  // namespace

    void find_changing_functions(ConverterContext& ctx, const std::shared_ptr<ast::Node>& root) {
        struct Info {
            const ast::Function* fn;
            std::vector<const ast::Function*> calls;
        };
        std::vector<Info> functions;
        std::set<const ast::Node*> seen;
        std::function<void(const std::shared_ptr<ast::Node>&)> collect_parameters = [&](const std::shared_ptr<ast::Node>& node) {
            if (!node || !seen.insert(node.get()).second) {
                return;
            }
            if (auto fn = ast::as<ast::Function>(node)) {
                for (auto& parameter : fn->parameters) {
                    ctx.state().add_function_parameter(parameter.get());
                }
            }
            ast::traverse(node, collect_parameters);
        };
        collect_parameters(root);
        seen.clear();
        std::function<void(const std::shared_ptr<ast::Node>&)> collect = [&](const std::shared_ptr<ast::Node>& node) {
            if (!node || !seen.insert(node.get()).second) {
                return;
            }
            if (auto fn = ast::as<ast::Function>(node); fn && fn->body) {
                Info info{.fn = fn};
                std::set<const ast::Node*> visited;
                std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& n) {
                    if (!n || ast::as<ast::Type>(n) || !visited.insert(n.get()).second) {
                        return;
                    }
                    // `i in x` defines i
                    if (auto store = ast::as<ast::Binary>(n); store && is_reassignment(store->op) && store->op != ast::BinaryOp::in_assign && !is_local(ctx, root_definition(store->left))) {
                        ctx.state().set_changing_function(fn);
                    }
                    if (auto call = ast::as<ast::Call>(n)) {
                        auto object = object_of_call(call->callee);
                        if (auto callee = called_function(call->callee); callee && !(object && is_local(ctx, root_definition(object)))) {
                            info.calls.push_back(callee.get());
                        }
                    }
                    ast::traverse(n, walk);
                };
                walk(fn->body);
                functions.push_back(std::move(info));
            }
            ast::traverse(node, collect);
        };
        collect(root);
        for (bool changed = true; changed;) {
            changed = false;
            for (auto& f : functions) {
                if (!ctx.state().is_changing_function(f.fn) && std::ranges::any_of(f.calls, [&](auto callee) { return ctx.state().is_changing_function(callee); })) {
                    ctx.state().set_changing_function(f.fn);
                    changed = true;
                }
            }
        }
    }

    bool is_changing_call(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node) {
        auto call = ast::as<ast::Call>(node);
        auto fn = call ? called_function(call->callee) : nullptr;
        return fn && ctx.state().is_changing_function(fn.get());
    }

    bool has_changing_call(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node) {
        if (!ctx.state().has_changing_functions()) {
            return false;
        }
        std::set<const ast::Node*> visited;
        bool found = false;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& n) {
            if (found || !n || ast::as<ast::Type>(n) || !visited.insert(n.get()).second) {
                return;
            }
            if (is_changing_call(ctx, n)) {
                found = true;
                return;
            }
            ast::traverse(n, walk);
        };
        walk(node);
        return found;
    }

    // Whether a call that changes something can give another value to the expression. The result of such
    // a call in it is in a variable already.
    static bool can_be_changed(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& node) {
        std::set<const ast::Node*> visited;
        bool found = false;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& n) {
            if (found || !n || ast::as<ast::Type>(n) || is_changing_call(ctx, n) || !visited.insert(n.get()).second) {
                return;
            }
            if (auto call = ast::as<ast::Call>(n)) {
                // a function of a format reads its object
                if (auto fn = called_function(call->callee); is_method(fn.get())) {
                    found = true;
                    return;
                }
                for (auto& arg : call->arguments) {
                    walk(arg);
                }
                return;
            }
            if (auto member = ast::as<ast::MemberAccess>(n)) {
                walk(member->target);
                return;
            }
            if (ast::as<ast::Ident>(n)) {
                auto definition = root_definition(ast::cast_to<ast::Expr>(n));
                if (is_local(ctx, definition)) {
                    // a method can be called on a variable
                    auto type = ast::cast_to<ast::Expr>(n)->expr_type;
                    auto ident = ast::as<ast::IdentType>(type);
                    found = ident && ast::as<ast::StructType>(ident->base.lock());
                }
                else {
                    found = ast::as<ast::Field>(definition) != nullptr;
                }
                return;
            }
            ast::traverse(n, walk);
        };
        walk(node);
        return found;
    }

    bool needs_order(ConverterContext& ctx, const std::vector<std::shared_ptr<ast::Expr>>& operands, bool reads_object) {
        size_t changing = 0;
        bool changed = reads_object;
        for (auto& operand : operands) {
            changing += has_changing_call(ctx, operand);
        }
        if (changing == 0) {
            return false;
        }
        for (auto& operand : operands) {
            changed = changed || can_be_changed(ctx, operand);
        }
        return changing > 1 || changed;
    }

    expected<ebm::ExpressionRef> keep_before(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& node, ebm::ExpressionRef value, bool changing_after) {
        if (!changing_after || !ctx.state().is_in_order() || !ctx.state().can_hoist() || !can_be_changed(ctx, node)) {
            return value;
        }
        MAYBE(expr, ctx.repository().get_expression(value));
        if (expr.body.kind == ebm::ExpressionKind::RANGE) {
            return value;
        }
        return hoist_value(ctx, value);
    }

    expected<void> settle_place(ConverterContext& ctx, std::shared_ptr<ast::Expr> place, SettledIndices& settled) {
        if (!ctx.state().can_hoist()) {
            return {};
        }
        place = strip_paren(place);
        if (auto member = ast::as<ast::MemberAccess>(place)) {
            return settle_place(ctx, member->target, settled);
        }
        auto index = ast::as<ast::Index>(place);
        if (!index) {
            return {};
        }
        MAYBE_VOID(base, settle_place(ctx, index->expr, settled));
        if (ctx.state().get_settled_index(index->index.get()) || (!has_changing_call(ctx, index->index) && !can_be_changed(ctx, index->index))) {
            return {};
        }
        const auto _order = ctx.state().set_in_order(true);
        EBMA_CONVERT_EXPRESSION(value, index->index);
        MAYBE(kept, hoist_value(ctx, value));
        settled.add(index->index.get(), kept);
        return {};
    }

}  // namespace ebmgen
