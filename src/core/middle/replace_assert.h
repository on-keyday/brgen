/*license*/
#pragma once
#include <core/ast/traverse.h>
#include <core/common/error.h>
#include <optional>
#include <string>

namespace brgen::middle {

    inline bool is_io_related(ast::Expr* a) {
        bool ret = false;
        ast::traverse(a, [&](auto&& f) {
            if (ret) {
                return;
            }
            if (auto t = ast::as<ast::Type>(f)) {
                return;  // continue
            }
            if (ast::as<ast::IOOperation>(f)) {
                ret = true;
                return;  // break
            }
            if (auto expr = ast::as<ast::Expr>(f)) {
                ret = is_io_related(expr);
                return;
            }
        });
        return ret;
    }

    // The source text of a simple expression, for a hint in a message. nullopt if it is not simple.
    inline std::optional<std::string> spell_simple(const std::shared_ptr<ast::Expr>& e) {
        if (auto i = ast::as<ast::Ident>(e)) {
            return i->ident;
        }
        if (auto i = ast::as<ast::IntLiteral>(e)) {
            return i->value;
        }
        if (auto m = ast::as<ast::MemberAccess>(e)) {
            auto target = spell_simple(m->target);
            if (!target || !m->member) {
                return std::nullopt;
            }
            return *target + "." + m->member->ident;
        }
        if (auto u = ast::as<ast::Unary>(e); u && u->op == ast::UnaryOp::not_) {
            auto target = spell_simple(u->expr);
            if (!target) {
                return std::nullopt;
            }
            return "!" + *target;
        }
        if (auto a = ast::as<ast::Available>(e); a && a->base && a->base->arguments.size() == 1) {
            auto target = spell_simple(a->target);
            if (!target) {
                return std::nullopt;
            }
            return "available(" + *target + ")";
        }
        if (auto c = ast::as<ast::Call>(e)) {
            auto text = spell_simple(c->callee);
            if (!text) {
                return std::nullopt;
            }
            *text += "(";
            for (size_t i = 0; i < c->arguments.size(); i++) {
                auto arg = spell_simple(c->arguments[i]);
                if (!arg) {
                    return std::nullopt;
                }
                *text += (i ? ", " : "") + *arg;
            }
            return *text + ")";
        }
        return std::nullopt;
    }

    inline bool is_bool_value(const std::shared_ptr<ast::Expr>& e) {
        auto type = e ? e->expr_type : nullptr;
        if (auto i = ast::as<ast::IdentType>(type)) {
            type = i->base.lock();
        }
        return ast::as<ast::BoolType>(type) != nullptr;
    }

    // Warns if node is an expression whose value nobody uses.
    // Only a comparison, `&&` and `||` are checks (see replace_assert); a boolean in another form
    // looks like one, so the message says how to write it.
    inline void warn_if_unused(const std::shared_ptr<ast::Node>& node, LocationError& err_or_warn) {
        auto bin = ast::as<ast::Binary>(node);
        if (bin && ast::is_assign_op(bin->op)) {
            return;
        }
        auto call = ast::as<ast::Call>(node);
        if (!(bin || ast::as<ast::Literal>(node) || ast::as<ast::Unary>(node) || ast::as<ast::Ident>(node) ||
              ast::as<ast::Index>(node) || ast::as<ast::MemberAccess>(node) || ast::as<ast::Paren>(node) ||
              ast::as<ast::Available>(node) || ast::as<ast::Cast>(node) || call)) {
            return;
        }
        auto expr = std::static_pointer_cast<ast::Expr>(node);
        bool is_bool = is_bool_value(expr);
        if (call && !is_bool) {
            return;  // called for what it does
        }
        if (!is_bool || ast::as<ast::Literal>(node)) {
            err_or_warn.warning(node->loc, "unused expression");
            return;
        }
        auto inner = expr;
        while (auto p = ast::as<ast::Paren>(inner)) {
            inner = p->expr;
        }
        if (auto b = ast::as<ast::Binary>(inner); b && ast::is_boolean_op(b->op)) {
            err_or_warn.warning(node->loc, "unused expression; remove the parentheses to check it");
            return;
        }
        if (auto text = spell_simple(inner)) {
            err_or_warn.warning(node->loc, "unused expression; write \"", *text, " == true\" to check it");
            return;
        }
        err_or_warn.warning(node->loc, "unused expression; compare it with true to check it");
    }

    // An `if` or `match` whose branches have a value, written where nobody uses the value.
    inline void warn_unused_branches(const std::shared_ptr<ast::Node>& node, LocationError& err_or_warn) {
        auto branch = [&](const std::shared_ptr<ast::Node>& last) {
            if (auto y = ast::as<ast::ImplicitYield>(last)) {
                warn_if_unused(y->expr, err_or_warn);
                warn_unused_branches(y->expr, err_or_warn);
            }
        };
        if (auto m = ast::as<ast::Match>(node)) {
            for (auto& b : m->branch) {
                if (auto s = ast::as<ast::ScopedStatement>(b->then)) {
                    branch(s->statement);
                }
                else if (auto block = ast::as<ast::IndentBlock>(b->then); block && !block->elements.empty()) {
                    branch(block->elements.back());
                }
            }
            return;
        }
        auto if_ = ast::as<ast::If>(node);
        if (!if_) {
            return;
        }
        if (if_->then && !if_->then->elements.empty()) {
            branch(if_->then->elements.back());
        }
        if (auto block = ast::as<ast::IndentBlock>(if_->els); block && !block->elements.empty()) {
            branch(block->elements.back());
        }
        else {
            warn_unused_branches(if_->els, err_or_warn);
        }
    }

    inline void collect_unused_warnings(const std::shared_ptr<ast::Node>& node, LocationError& err_or_warn) {
        if (!node) {
            return;
        }
        auto one_element = [&](auto it) {
            collect_unused_warnings(*it, err_or_warn);
            warn_if_unused(*it, err_or_warn);
            warn_unused_branches(*it, err_or_warn);
        };
        auto each_element = [&](ast::node_list& list) {
            for (auto it = list.begin(); it != list.end(); it++) {
                one_element(it);
            }
        };
        if (auto a = ast::as<ast::Program>(node)) {
            each_element(a->elements);
            return;
        }
        if (auto b = ast::as<ast::IndentBlock>(node)) {
            each_element(b->elements);
            return;
        }
        if (auto s = ast::as<ast::ScopedStatement>(node)) {
            auto base_match = ast::as<ast::MatchBranch>(s->struct_type->base.lock())->belong.lock();
            if (!ast::as<ast::VoidType>(base_match->expr_type)) {
                // at here, match branch is expression that is used as match return value
                return;
            }
            one_element(&s->statement);
            return;
        }
        if (auto t = ast::as<ast::StructType>(node)) {  // for inlined format
            for (auto& lock : t->fields) {
                collect_unused_warnings(lock, err_or_warn);
            }
        }
        ast::traverse(node, [&](auto&& f) {
            collect_unused_warnings(f, err_or_warn);
        });
    }

    inline void replace_assert(const std::shared_ptr<ast::Node>& node) {
        if (!node) {
            return;
        }
        auto one_element = [&](auto it) {
            replace_assert(*it);
            if (auto bin = ast::as<ast::Binary>(*it); bin && ast::is_boolean_op(bin->op)) {
                auto a = std::make_shared<ast::Assert>(std::static_pointer_cast<ast::Binary>(*it));
                a->is_io_related = is_io_related(a->cond.get());
                *it = std::move(a);
            }
        };
        auto each_element = [&](ast::node_list& list) {
            for (auto it = list.begin(); it != list.end(); it++) {
                one_element(it);
            }
        };
        if (auto a = ast::as<ast::Program>(node)) {
            each_element(a->elements);
            return;
        }
        if (auto b = ast::as<ast::IndentBlock>(node)) {
            each_element(b->elements);
            for (auto& lock : b->struct_type->fields) {  // for nested decl
                replace_assert(lock);
            }
            return;
        }
        if (auto s = ast::as<ast::ScopedStatement>(node)) {
            auto base_match = ast::as<ast::MatchBranch>(s->struct_type->base.lock())->belong.lock();
            one_element(&s->statement);
            for (auto& lock : s->struct_type->fields) {  // for nested decl
                replace_assert(lock);
            }
            return;
        }
        ast::traverse(node, [&](auto&& f) {
            replace_assert(f);
        });
    }
}  // namespace brgen::middle
