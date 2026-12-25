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

    // Finds the paths of a function body that end without `return value`.
    // Only the form of the statements counts, as for a terminating statement of go: whether
    // the branches cover every value is not judged, so an `if` needs an `else` and a
    // `match` needs a `..`.
    struct MissingReturn {
        std::vector<LocationEntry> places;

        // Whether the end of the statement is never reached.
        static bool terminates(const std::shared_ptr<ast::Node>& n) {
            if (!n) {
                return false;
            }
            if (ast::as<ast::Return>(n) || ast::as<ast::ExplicitError>(n)) {
                return true;  // collect_bare_return finds a return without a value
            }
            if (auto block = ast::as<ast::IndentBlock>(n)) {
                for (auto& element : block->elements) {
                    if (terminates(element)) {
                        return true;
                    }
                }
                return false;
            }
            if (auto scoped = ast::as<ast::ScopedStatement>(n)) {
                return terminates(scoped->statement);
            }
            if (auto if_ = ast::as<ast::If>(n)) {
                return if_->els && terminates(if_->then) && terminates(if_->els);
            }
            if (auto match = ast::as<ast::Match>(n)) {
                bool has_default = false;
                for (auto& branch : match->branch) {
                    if (!terminates(branch->then)) {
                        return false;
                    }
                    has_default = has_default || ast::is_any_range(branch->cond);
                }
                return has_default;
            }
            if (auto loop = ast::as<ast::Loop>(n)) {
                auto init = ast::as<ast::Binary>(loop->init);
                if (loop->cond || (init && init->op == ast::BinaryOp::in_assign)) {  // `for cond` or `for x in range`
                    return false;
                }
                return !has_break(loop->body);
            }
            return false;
        }

        // Whether there is a break of the loop with this body. A break in a loop inside is of that loop.
        static bool has_break(const std::shared_ptr<ast::Node>& n) {
            if (ast::as<ast::Break>(n)) {
                return true;
            }
            if (ast::as<ast::Loop>(n) || ast::as<ast::Function>(n)) {
                return false;
            }
            bool found = false;
            ast::traverse(n, [&](auto&& child) {
                found = found || has_break(child);
            });
            return found;
        }

        void add(lexer::Loc loc, std::string&& msg) {
            places.push_back(LocationEntry{std::move(msg), loc});
        }

        // Adds the places where the end of the statement is reached.
        void collect(const std::shared_ptr<ast::Node>& n) {
            if (terminates(n)) {
                return;
            }
            if (auto block = ast::as<ast::IndentBlock>(n)) {
                std::shared_ptr<ast::Node> last;
                for (auto& element : block->elements) {
                    if (!ast::as<ast::Comment>(element) && !ast::as<ast::CommentGroup>(element)) {
                        last = element;
                    }
                }
                if (last) {
                    collect(last);
                }
                else {
                    add(block->loc, "no value is returned here");
                }
            }
            else if (auto scoped = ast::as<ast::ScopedStatement>(n)) {
                collect(scoped->statement);
            }
            else if (auto if_ = ast::as<ast::If>(n)) {
                collect(if_->then);
                if (if_->els) {
                    collect(if_->els);
                }
                else {
                    add(if_->loc, "no value is returned if this condition is false; add `else` or a `return` after it");
                }
            }
            else if (auto match = ast::as<ast::Match>(n)) {
                bool has_default = false;
                for (auto& branch : match->branch) {
                    collect(branch->then);
                    has_default = has_default || ast::is_any_range(branch->cond);
                }
                if (!has_default) {
                    add(match->loc, "no value is returned if no branch matches; add a `..` branch or a `return` after it");
                }
            }
            else if (ast::as<ast::Loop>(n)) {
                add(n->loc, "no value is returned when this loop ends; add a `return` after it");
            }
            else if (ast::as<ast::ImplicitYield>(n)) {
                add(n->loc, "this value is not returned; write `return` before it");
            }
            else {
                add(n->loc, "no value is returned after this");
            }
        }

        // `return` without a value
        void collect_bare_return(const std::shared_ptr<ast::Node>& n) {
            if (ast::as<ast::Function>(n)) {
                return;
            }
            if (auto ret = ast::as<ast::Return>(n); ret && !ret->expr) {
                add(ret->loc, "this `return` has no value");
            }
            ast::traverse(n, [&](auto&& child) {
                collect_bare_return(child);
            });
        }
    };

    // A function without a return type (void after parsing) returns nothing, so
    // `return value` in it is an error. A function with a return type has to return a
    // value on every path. All of them are reported together.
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
        auto check_paths = [&](const std::shared_ptr<ast::Function>& fn) {
            MissingReturn missing;
            missing.collect(fn->body);
            missing.collect_bare_return(fn->body);
            if (missing.places.empty()) {
                return;
            }
            const auto& name = fn->ident->ident;
            errors = std::move(errors).error(fn->ident->loc, "fn ", name, " has the return type ", ast::tool::type_to_string(fn->return_type), " but can end without a value; add `return` with a value or `error(...)`");
            errors.locations.insert(errors.locations.end(), missing.places.begin(), missing.places.end());
        };
        std::set<const ast::Node*> visited;  // a function can be reached from more than one place
        auto visit = [&](auto&& self, const std::shared_ptr<ast::Node>& n) -> void {
            if (!n || !visited.insert(n.get()).second) {
                return;
            }
            if (auto fn = ast::as<ast::Function>(n); fn && fn->body) {
                if (!fn->return_type || ast::as<ast::VoidType>(fn->return_type)) {
                    check_function(ast::cast_to<ast::Function>(n));
                }
                else {
                    check_paths(ast::cast_to<ast::Function>(n));
                }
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
