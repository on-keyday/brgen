/*license*/
#pragma once
#include <core/ast/ast.h>
#include <core/ast/traverse.h>
#include <core/ast/tool/eval.h>
#include <core/common/error.h>
#include <set>
#include <vector>

namespace brgen::middle {
    // The type to suggest for a function that returns a value of this type.
    // Empty if it is not known, or cannot be written after `->`.
    inline std::string suggest_return_type(const std::shared_ptr<ast::Type>& type) {
        if (auto i = ast::as<ast::IntType>(type)) {
            if (!i->bit_size) {
                return {};
            }
            // `x * 2` of a u5 has the type u5, but the value is hardly meant to be cut there
            auto bits = ast::aligned_bit(*i->bit_size);
            return bits == 0 ? std::string() : concat(i->is_signed ? "i" : "u", nums(bits));
        }
        if (auto e = ast::as<ast::EnumType>(type)) {
            auto base = e->base.lock();
            return base && base->ident ? base->ident->ident : std::string();
        }
        if (auto s = ast::as<ast::StructType>(type)) {
            auto format = ast::as<ast::Format>(s->base.lock());
            return format && format->ident ? format->ident->ident : std::string();
        }
        if (auto ident = ast::as<ast::IdentType>(type)) {
            return ident->ident ? ident->ident->ident : std::string();
        }
        if (ast::as<ast::BoolType>(type) || ast::as<ast::FloatType>(type)) {
            return ast::tool::type_to_string(type);
        }
        return {};
    }

    // A function without a return type (void after parsing) returns nothing, so
    // `return value` in it is an error. All of them are reported together.
    // This runs after analyze_type, which gives the types to suggest.
    inline result<void> check_return_type(const std::shared_ptr<ast::Node>& node) {
        LocationError errors;
        auto check_function = [&](const std::shared_ptr<ast::Function>& fn) {
            std::vector<std::shared_ptr<ast::Return>> returns;
            auto collect = [&](auto&& self, const std::shared_ptr<ast::Node>& n) -> void {
                if (ast::as<ast::Function>(n)) {
                    return;  // its own returns
                }
                if (auto ret = ast::as<ast::Return>(n); ret && ret->expr) {
                    returns.push_back(ast::cast_to<ast::Return>(n));
                }
                ast::traverse(n, [&](auto&& child) {
                    self(self, child);
                });
            };
            collect(collect, fn->body);
            if (returns.empty()) {
                return;
            }
            const auto& name = fn->ident->ident;
            if ((name == "encode" || name == "decode") && ast::as<ast::Format>(fn->belong.lock())) {
                errors = std::move(errors).error(returns[0]->loc, "fn ", name, "() of a format cannot return a value; write `return` without a value");
                return;
            }
            std::string type;
            for (size_t i = 0; i < returns.size(); i++) {
                auto one = suggest_return_type(returns[i]->expr->expr_type);
                if (one.empty() || (i != 0 && one != type)) {
                    type.clear();
                    break;
                }
                type = std::move(one);
            }
            const auto params = fn->parameters.empty() ? "()" : "(...)";
            const auto message = concat("fn ", name, " returns a value but has no return type; add a return type");
            if (type.empty()) {
                errors = std::move(errors).error(fn->ident->loc, message, " after `fn ", name, params, "` with `->`");
            }
            else {
                errors = std::move(errors).error(fn->ident->loc, message, " like `fn ", name, params, " -> ", type, ":`");
            }
            errors = std::move(errors).error(returns[0]->loc, "the value is returned here");
        };
        std::set<const ast::Node*> visited;  // a function can be reached from more than one place
        auto visit = [&](auto&& self, const std::shared_ptr<ast::Node>& n) -> void {
            if (!n || !visited.insert(n.get()).second) {
                return;
            }
            if (auto fn = ast::as<ast::Function>(n); fn && fn->body && (!fn->return_type || ast::as<ast::VoidType>(fn->return_type))) {
                check_function(ast::cast_to<ast::Function>(n));
            }
            ast::traverse(n, [&](auto&& child) {
                self(self, child);
            });
        };
        visit(visit, node);
        if (!errors.locations.empty()) {
            return unexpect(std::move(errors));
        }
        return {};
    }
}  // namespace brgen::middle
