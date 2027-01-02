/*license*/
#include "../lexer/token.h"
#include <core/ast/traverse.h>
#include <helper/defer.h>
#include "replacer.h"
#include "../ast/tool/extract_config.h"
#include "../ast/tool/eval.h"
#include "size_eval.h"
#include <core/ast/tool/compare.h>
#include <core/ast/tool/constant.h>
#include <core/ast/tool/source_text.h>
#include <core/ast/tool/ident.h>
#include <algorithm>
#include <list>
#include <memory>
#include <set>
#include <unordered_set>

namespace brgen::middle {

    struct Typing {
        LocationError& warnings;

        std::shared_ptr<ast::Scope> current_global;

        std::unordered_set<ast::Ident*> recurse_detect;
        std::unordered_set<ast::Function*> typing_member_functions;

        std::shared_ptr<ast::Type> unwrap_ident_type(const std::shared_ptr<ast::Type>& typ) {
            if (auto ident = ast::as<ast::IdentType>(typ)) {
                return ident->base.lock();
            }
            return typ;
        }

        bool equal_type(const std::shared_ptr<ast::Type>& left, const std::shared_ptr<ast::Type>& right) {
            return ast::tool::equal_type(left, right);
        }

        bool comparable_type(std::shared_ptr<ast::Type>& left, std::shared_ptr<ast::Type>& right) {
            auto res = ast::tool::comparable_type(left, right);
            if (!res) {
                res.error().report();
            }
            return *res;
        }

        std::shared_ptr<ast::Type> common_type(std::shared_ptr<ast::Type>& a, std::shared_ptr<ast::Type>& b) {
            auto res = ast::tool::common_type(a, b);
            if (!res) {
                res.error().report();
            }
            return *res;
        }

        // OrCond_common_type is used for OrCond type inference
        // this function uses common_type first
        // and also infer common type between range and other types based on RangeType.base_type
        std::shared_ptr<ast::Type> OrCond_common_type(std::shared_ptr<ast::Type>& a, std::shared_ptr<ast::Type>& b) {
            auto res = ast::tool::OrCond_common_type(a, b);
            if (!res) {
                res.error().report();
            }
            return *res;
        }

       private:
        auto void_type(lexer::Loc loc) {
            return std::make_shared<ast::VoidType>(loc);
        }

        [[noreturn]] void report_not_equal_type(lexer::Loc loc, const std::shared_ptr<ast::Type>& lty, const std::shared_ptr<ast::Type>& rty) {
            auto l = ast::tool::type_to_string(lty);
            auto r = ast::tool::type_to_string(rty);
            error(loc, "type mismatch").error(lty->loc, "type not equal here ", l).error(rty->loc, "and here ", r).report();
        }

        [[noreturn]] void report_not_comparable_type(lexer::Loc loc, const std::shared_ptr<ast::Type>& lty, const std::shared_ptr<ast::Type>& rty) {
            auto l = ast::tool::type_to_string(lty);
            auto r = ast::tool::type_to_string(rty);
            error(loc, "type mismatch").error(lty->loc, "type not comparable here ", l).error(rty->loc, "and here ", r).report();
        }

        [[noreturn]] void report_not_have_common_type(lexer::Loc loc, const std::shared_ptr<ast::Type>& lty, const std::shared_ptr<ast::Type>& rty) {
            auto l = ast::tool::type_to_string(lty);
            auto r = ast::tool::type_to_string(rty);
            error(loc, "cannot determine common type").error(lty->loc, "type not have common type here ", l).error(rty->loc, "and here ", r).report();
        }

        [[noreturn]] void unsupported(auto&& expr) {
            if (auto ident = ast::as<ast::Ident>(expr)) {
                error(ident->loc, "identifier ", ident->ident, " is not defined").report();
            }
            error(expr->loc, "unsupported operation").report();
        }

        void warn_not_typed(auto&& expr) {
            warnings.warning(expr->loc, "expression is not typed yet");
        }

        void warn_type_not_found(auto&& expr, const std::shared_ptr<ast::Ident>& candidate) {
            if (candidate) {
                warnings.warning(expr->loc, "type is not found; did you mean ", candidate->ident, "?");
            }
            else {
                warnings.warning(expr->loc, "type is not found");
            }
        }

        void check_bool(ast::Expr* expr) {
            if (!expr->expr_type) {
                unsupported(expr);
            }
            if (expr->expr_type->node_type != ast::NodeType::bool_type) {
                error(expr->loc, "expect bool but not").report();
            }
        }

        // The smallest of i8, i16, i32 and i64 that has the value, if it is negative
        std::shared_ptr<ast::IntType> negative_constant_type(const std::shared_ptr<ast::Expr>& expr) {
            auto value = ast::tool::plain_constant(expr);
            if (!value || *value >= 0) {
                return nullptr;
            }
            for (size_t bit = 8; bit <= 64; bit *= 2) {
                if (*value >= -(__int128(1) << (bit - 1))) {
                    return std::make_shared<ast::IntType>(expr->loc, bit, ast::Endian::unspec, true);
                }
            }
            error(expr->loc, "a negative constant below the minimum of i64 is not supported").report();
        }

        std::shared_ptr<ast::Type> type_of_definition(const std::shared_ptr<ast::Expr>& value) {
            if (value->expr_type->node_type == ast::NodeType::int_literal_type || ast::as<ast::IntType>(value->expr_type)) {
                if (auto negative = negative_constant_type(value)) {
                    return negative;
                }
            }
            return int_literal_to_int_type(value->expr_type);
        }

        std::shared_ptr<ast::Type> int_literal_to_int_type(const std::shared_ptr<ast::Type>& base) {
            if (auto ty = ast::as<ast::IntLiteralType>(base)) {
                auto aligned = ty->get_aligned_bit();
                return std::make_shared<ast::IntType>(ty->loc, aligned, ast::Endian::unspec, false);
            }
            return base;
        }

        // int_type_fitting convert IntLiteralType to IntType to assign or compare
        void int_type_fitting(std::shared_ptr<ast::Type>& left, std::shared_ptr<ast::Type>& right) {
            auto fitting = [&](auto& a, auto& b) {
                auto ity = ast::as<ast::IntType>(a);
                auto lty = ast::as<ast::IntLiteralType>(b);
                auto bit_size = lty->bit_size;
                if (ity->bit_size < *bit_size) {
                    error(lty->loc, "bit size ", nums(*bit_size), " is too large")
                        .error(ity->loc, "for this")
                        .report();
                }
                b = a;  // fitting
            };
            if (left->node_type == ast::NodeType::int_type &&
                right->node_type == ast::NodeType::int_literal_type) {
                fitting(left, right);
            }
            else if (left->node_type == ast::NodeType::int_literal_type &&
                     right->node_type == ast::NodeType::int_type) {
                fitting(right, left);
            }
            else if (left->node_type == ast::NodeType::int_literal_type &&
                     right->node_type == ast::NodeType::int_literal_type) {
                left = int_literal_to_int_type(left);
                right = int_literal_to_int_type(right);
                auto li = ast::as<ast::IntType>(left);
                auto ri = ast::as<ast::IntType>(right);
                if (li->bit_size > ri->bit_size) {
                    right = left;
                }
                else {
                    left = right;
                }
            }
        }

        // whether expr is made only of integer literals, or ranges and comma conditions of them,
        // and every literal fits in target
        bool is_literal_fit_in(const ast::IntType* target, const std::shared_ptr<ast::Expr>& expr) {
            if (auto lit = ast::as<ast::IntLiteral>(expr)) {
                auto bit_size = ast::IntLiteralType(ast::cast_to<ast::IntLiteral>(expr)).bit_size;
                return bit_size && *bit_size <= *target->bit_size;
            }
            if (auto unary = ast::as<ast::Unary>(expr); unary && unary->op == ast::UnaryOp::minus_sign) {
                // For an unsigned target, check_negative_constant reports it with the value
                auto value = ast::tool::plain_constant(expr);
                return value && *value < 0 && *target->bit_size <= 64 && *value >= -(__int128(1) << (*target->bit_size - 1));
            }
            if (auto paren = ast::as<ast::Paren>(expr)) {
                return is_literal_fit_in(target, paren->expr);
            }
            if (auto identity = ast::as<ast::Identity>(expr)) {
                return is_literal_fit_in(target, identity->expr);
            }
            if (auto range = ast::as<ast::Range>(expr)) {
                return (!range->start || is_literal_fit_in(target, range->start)) &&
                       (!range->end || is_literal_fit_in(target, range->end));
            }
            if (auto or_cond = ast::as<ast::OrCond>(expr)) {
                for (auto& cond : or_cond->conds) {
                    if (!is_literal_fit_in(target, cond)) {
                        return false;
                    }
                }
                return true;
            }
            return false;
        }

        void set_literal_type(const std::shared_ptr<ast::Type>& target, const std::shared_ptr<ast::Expr>& expr) {
            if (auto paren = ast::as<ast::Paren>(expr)) {
                set_literal_type(target, paren->expr);
                paren->expr_type = paren->expr->expr_type;
            }
            else if (auto identity = ast::as<ast::Identity>(expr)) {
                set_literal_type(target, identity->expr);
                identity->expr_type = identity->expr->expr_type;
            }
            else if (auto range = ast::as<ast::Range>(expr)) {
                if (range->start) {
                    set_literal_type(target, range->start);
                }
                if (range->end) {
                    set_literal_type(target, range->end);
                }
                auto range_type = ast::as<ast::RangeType>(range->expr_type);
                if (range_type && range_type->base_type) {
                    range_type->base_type = target;
                }
            }
            else if (auto or_cond = ast::as<ast::OrCond>(expr)) {
                for (auto& cond : or_cond->conds) {
                    set_literal_type(target, cond);
                }
                if (!ast::as<ast::RangeType>(or_cond->expr_type)) {
                    or_cond->expr_type = target;
                }
            }
            else {
                expr->expr_type = target;
            }
        }

        // the ends of a range of literals (like 1..3) are typed without knowing what the range is compared with,
        // so they have the smallest aligned type (u8 here).
        // literal_range_fitting gives them the type of the other side, as int_type_fitting does for a single literal
        void literal_range_fitting(const std::shared_ptr<ast::Type>& target, const std::shared_ptr<ast::Expr>& expr) {
            auto int_ty = ast::as<ast::IntType>(target);
            if (!int_ty || !int_ty->bit_size || !expr->expr_type) {
                return;
            }
            auto current = expr->expr_type;
            if (auto range_type = ast::as<ast::RangeType>(current)) {
                current = range_type->base_type;
            }
            else {
                auto inner = expr;
                while (true) {
                    if (auto paren = ast::as<ast::Paren>(inner)) {
                        inner = paren->expr;
                    }
                    else if (auto identity = ast::as<ast::Identity>(inner)) {
                        inner = identity->expr;
                    }
                    else {
                        break;
                    }
                }
                if (!ast::as<ast::OrCond>(inner)) {
                    return;
                }
            }
            if (!ast::as<ast::IntType>(current) || equal_type(target, current)) {
                return;  // nothing to change
            }
            if (is_literal_fit_in(int_ty, expr)) {
                set_literal_type(target, expr);
            }
        }

        void check_and_set_vector_append(const std::shared_ptr<ast::Binary>& b) {
            if (b->op != ast::BinaryOp::assign) {
                return;
            }
            auto left = ast::as<ast::Index>(b->left);
            if (!left) {
                return;
            }
            auto member_access = ast::as<ast::MemberAccess>(left->index);
            if (!member_access) {
                return;
            }
            if (member_access->member->usage != ast::IdentUsage::reference_builtin_fn ||
                member_access->member->ident != "length") {
                return;
            }
            auto recursive_detect = [&](auto&& f, ast::Node* l, ast::Node* r) -> void {
                if (auto l_ident = ast::as<ast::Ident>(l)) {
                    if (auto r_ident = ast::as<ast::Ident>(r)) {
                        if (l_ident->base.lock() == r_ident->base.lock()) {
                            b->op = ast::BinaryOp::append_assign;  // vector.append
                            return;
                        }
                    }
                }
                else if (auto l_index = ast::as<ast::Index>(l)) {
                    if (auto r_index = ast::as<ast::Index>(r)) {
                        f(f, l_index->index.get(), r_index->index.get());
                        return;
                    }
                }
                else if (auto member_access_l = ast::as<ast::MemberAccess>(l)) {
                    if (auto member_access_r = ast::as<ast::MemberAccess>(r)) {
                        if (member_access_l->base.lock() == member_access_r->base.lock()) {
                            f(f, member_access_l->target.get(), member_access_r->target.get());
                            return;
                        }
                        return;
                    }
                }
            };
            recursive_detect(recursive_detect, member_access->target.get(), left->expr.get());
        }

        void typing_assign(const std::shared_ptr<ast::Binary>& b) {
            auto right = b->right;
            auto check_right_typed = [&] {
                if (!right->expr_type) {
                    warn_not_typed(right);
                    return false;
                }
                return true;
            };

            auto handle_member_or_index_access = [&](const auto& access_node) {
                assert(b->op != ast::BinaryOp::define_assign &&
                       b->op != ast::BinaryOp::const_assign);
                if (!access_node->expr_type) {
                    warn_not_typed(access_node);
                    return false;
                }
                if (!check_right_typed()) {
                    return false;
                }
                int_type_fitting(access_node->expr_type, right->expr_type);
                if (!equal_type(access_node->expr_type, right->expr_type)) {
                    report_not_equal_type(access_node->loc, access_node->expr_type, right->expr_type);
                }
                check_and_set_vector_append(b);
                return true;
            };

            if (auto m = ast::as<ast::MemberAccess>(b->left)) {
                handle_member_or_index_access(m);
                return;
            }
            if (auto idx = ast::as<ast::Index>(b->left)) {
                handle_member_or_index_access(idx);
                return;
            }
            b->expr_type = void_type(b->loc);
            std::string ident;
            ast::Ident* left_ident = nullptr;
            ast::Ident* base_ident = nullptr;
            if (auto i_ = ast::as<ast::Ident>(b->left)) {
                left_ident = i_;
                ident = i_->ident;
                if (auto base = ast::as<ast::Ident>(i_->base.lock())) {
                    base_ident = base;
                }
            }
            else if (auto sp = ast::as<ast::SpecialLiteral>(b->left)) {
                ident = to_string(sp->kind);
            }
            else {
                unsupported(b->left);
            }
            auto report_assign_error = [&] {
                auto r = error(b->loc, "cannot assign to ", ident);
                if (base_ident) {
                    (void)r.error(base_ident->loc, "ident ", ident, " is defined here");
                }
                (void)r.error(b->left->loc, "left type is ", ast::tool::type_to_string(b->left->expr_type));
                (void)r.error(b->left->loc, "right type is ", ast::tool::type_to_string(b->right->expr_type));
                r.report();
            };
            if (!check_right_typed()) {
                return;
            }
            if (b->op == ast::BinaryOp::define_assign) {
                assert(left_ident);
                assert(left_ident->usage == ast::IdentUsage::define_variable);
                assert(left_ident->base.lock() == b);
                left_ident->expr_type = type_of_definition(right);
                left_ident->constant_level = ast::ConstantLevel::variable;
            }
            else if (b->op == ast::BinaryOp::const_assign) {
                assert(left_ident);
                assert(left_ident->usage == ast::IdentUsage::define_const);
                assert(left_ident->base.lock() == b);
                left_ident->expr_type = type_of_definition(right);
                if (b->right->constant_level == ast::ConstantLevel::constant) {
                    left_ident->constant_level = ast::ConstantLevel::constant;
                }
                else {
                    left_ident->constant_level = ast::ConstantLevel::immutable_variable;
                }
            }
            else if (b->op == ast::BinaryOp::in_assign) {
                assert(left_ident);
                assert(left_ident->usage == ast::IdentUsage::define_variable);
                assert(left_ident->base.lock() == b);
                auto new_type = int_literal_to_int_type(right->expr_type);
                // `for x in 10`, x is int type inferred from 10
                if (auto p = ast::as<ast::IntType>(new_type)) {
                    left_ident->expr_type = std::move(new_type);
                    left_ident->usage = ast::IdentUsage::define_const;
                    left_ident->constant_level = ast::ConstantLevel::immutable_variable;
                }
                // `for x in "hello"`, x is u8 type
                else if (auto str = ast::as<ast::StrLiteralType>(new_type)) {
                    auto u8 = std::make_shared<ast::IntType>(str->loc, 8, ast::Endian::unspec, false);
                    left_ident->expr_type = std::move(u8);
                    left_ident->usage = ast::IdentUsage::define_const;
                    left_ident->constant_level = ast::ConstantLevel::immutable_variable;
                }
                // `for x in 1..10`, x is base_type of range
                else if (auto r = ast::as<ast::RangeType>(new_type)) {
                    left_ident->expr_type = r->base_type;
                    left_ident->usage = ast::IdentUsage::define_const;
                    left_ident->constant_level = ast::ConstantLevel::immutable_variable;
                }
                // `for x in array`, x is element type of array
                else if (auto arr = ast::as<ast::ArrayType>(new_type)) {
                    left_ident->expr_type = arr->element_type;
                    if (right->constant_level == ast::ConstantLevel::constant ||
                        right->constant_level == ast::ConstantLevel::immutable_variable) {
                        left_ident->usage = ast::IdentUsage::define_const;
                        left_ident->constant_level = ast::ConstantLevel::immutable_variable;
                    }
                    else {
                        left_ident->usage = ast::IdentUsage::define_variable;
                        left_ident->constant_level = ast::ConstantLevel::variable;
                    }
                }
                else {
                    error(b->loc, "cannot use ", ast::node_type_to_string(new_type->node_type), " in `for in` syntax; integer, string, range, and array are allowed").report();
                }
            }
            else {  // other assignments like =, +=, -=, *=, /=, %=, &=, |=, ^=, <<=, >>=
                if (left_ident && left_ident->usage == ast::IdentUsage::unknown) {
                    error(left_ident->loc, "identifier ", left_ident->ident, " is not defined before; use := to define identifier").report();
                }
                else {
                    if (!left_ident) {
                        warn_not_typed(b->left);
                        return;  // not typed yet
                    }
                    assert(base_ident);
                    if (base_ident->usage == ast::IdentUsage::define_variable) {
                        int_type_fitting(base_ident->expr_type, right->expr_type);
                        if (!equal_type(base_ident->expr_type, right->expr_type)) {
                            report_assign_error();
                        }
                    }
                    else if (base_ident->usage == ast::IdentUsage::define_const) {
                        report_assign_error();
                    }
                }
            }
        }

        std::shared_ptr<ast::Type> extract_then_type(const std::shared_ptr<ast::IndentBlock>& block) {
            auto last_element = block->elements.back();
            if (auto then_expr = ast::as<ast::Expr>(last_element)) {
                return then_expr->expr_type;
            }
            return nullptr;
        }

        std::shared_ptr<ast::Type> extract_else_type(const std::shared_ptr<ast::Node>& els) {
            if (!els) {
                return nullptr;
            }

            if (auto expr = ast::as<ast::Expr>(els)) {
                return expr->expr_type;
            }

            if (auto block = ast::as<ast::IndentBlock>(els)) {
                auto expr = ast::as<ast::Expr>(block->elements.back());
                if (expr) {
                    return expr->expr_type;
                }
            }

            return nullptr;
        }

        void typing_if(ast::If* if_) {
            typing_expr(if_->cond);
            if (if_->cond->expr_type) {
                check_bool(if_->cond.get());
            }
            typing_object(if_->then);
            if (if_->els) {
                typing_object(if_->els);
            }

            auto then_ = extract_then_type(if_->then);
            auto els_ = extract_else_type(if_->els);

            if (!then_ || !els_ ||
                (int_type_fitting(then_, els_), !equal_type(then_, els_))) {
                if_->expr_type = void_type(if_->loc);
                return;
            }

            if_->expr_type = then_;

            auto& then_ref = if_->then->elements.back();

            then_ref = std::make_shared<ast::ImplicitYield>(ast::cast_to<ast::Expr>(then_ref));
            if (auto block = ast::as<ast::IndentBlock>(if_->els)) {
                auto& else_ref = block->elements.back();
                else_ref = std::make_shared<ast::ImplicitYield>(ast::cast_to<ast::Expr>(else_ref));
            }
            // TODO(on-keyday): analyze branch to decide actual constant level
            if_->constant_level = ast::ConstantLevel::variable;
        }

        template <class T>
        struct UnfilledRange {
            T start;
            T end;
        };

        template <class T>
        void check_filler(T min_value, T max_value, ast::Match* m) {
            std::list<UnfilledRange<T>> unfilled;
            unfilled.push_back({min_value, max_value});
            ast::tool::Evaluator eval;
            bool filled = false;
            T l_val = 0;
            T r_val = 0;
            auto update_fill = [&](auto l_val, auto r_val, bool inclusive) {
                for (auto it = unfilled.begin(); it != unfilled.end();) {
                    auto& u = *it;
                    bool cond = false;
                    if (inclusive) {
                        cond = l_val >= u.start && r_val <= u.end;
                    }
                    else {
                        cond = l_val >= u.start && r_val < u.end;
                    }
                    if (cond) {
                        if (l_val > u.start) {
                            unfilled.insert(it, {u.start, l_val - 1});
                        }
                        if (r_val < u.end) {
                            unfilled.insert(it, {r_val + 1, u.end});
                        }
                        it = unfilled.erase(it);
                        continue;
                    }
                    it++;
                }
            };
            auto range_eval = [&](ast::Range* range) {
                auto l = eval.template eval_as<ast::tool::EResultType::integer>(range->start);
                if (range->start && !l) {
                    return false;  // not constant, cannot check exhaustiveness
                }
                auto r = eval.template eval_as<ast::tool::EResultType::integer>(range->end);
                if (range->end && !r) {
                    return false;  // not constant, cannot check exhaustiveness
                }
                if (!l) {
                    l->emplace<ast::tool::EResultType::integer>(min_value);
                }
                if (!r) {
                    r->emplace<ast::tool::EResultType::integer>(max_value);
                }
                l_val = T(l->get<ast::tool::EResultType::integer>());
                r_val = T(r->get<ast::tool::EResultType::integer>());
                if (range->op == ast::BinaryOp::range_inclusive
                        ? l_val > r_val
                        : l_val >= r_val) {
                    error(range->loc, "range start is greater than end").report();
                    return false;
                }
                update_fill(l_val, r_val, range->op == ast::BinaryOp::range_inclusive);
                return true;
            };
            auto single_expr_eval = [&](auto&& expr) {
                auto l = eval.template eval_as<ast::tool::EResultType::integer>(expr);
                if (!l) {
                    return false;  // not constant, cannot check exhaustiveness
                }
                l_val = T(l->template get<ast::tool::EResultType::integer>());
                r_val = l_val;
                update_fill(l_val, r_val, true);
                return true;
            };
            for (auto& b : m->branch) {
                if (filled) {
                    warnings.warning(b->loc, "maybe unreachable code");
                    continue;
                }
                if (auto or_cond = ast::as<ast::OrCond>(b->cond->expr)) {
                    for (auto& cond : or_cond->conds) {
                        if (auto range = ast::as<ast::Range>(cond)) {
                            if (!range_eval(range)) {
                                return;
                            }
                        }
                        else {
                            if (!single_expr_eval(cond)) {
                                return;
                            }
                        }
                    }
                }
                else if (auto range = ast::as<ast::Range>(b->cond->expr)) {
                    if (!range_eval(range)) {
                        return;
                    }
                }
                else {
                    if (!single_expr_eval(b->cond->expr)) {
                        return;
                    }
                }
                if (unfilled.empty()) {
                    m->struct_union_type->exhaustive = true;
                    filled = true;
                }
            }
        }

        void check_exhaustiveness(ast::Match* m) {
            auto typ = m->cond->expr_type;
            auto enum_ = ast::as<ast::EnumType>(typ);
            auto int_ = ast::as<ast::IntType>(typ);
            if (enum_) {
                auto base = enum_->base.lock()->base_type;
                int_ = ast::as<ast::IntType>(base);
            }
            if (!int_ && !enum_) {
                return;
            }
            if (int_) {
                if (int_->bit_size > 64) {
                    return;  // TODO(on-keyday): currently we don't support large int
                }
                auto max_value_base = ~(~std::uint64_t(0) << *int_->bit_size);
                if (int_->is_signed) {
                    max_value_base = max_value_base >> 1;
                    std::int64_t max_value = max_value_base;
                    std::int64_t min_value = -max_value - 1;
                    check_filler(min_value, max_value, m);
                }
                else {
                    std::uint64_t max_value = max_value_base;
                    std::uint64_t min_value = 0;
                    check_filler(min_value, max_value, m);
                }
            }
        }

        // match has 2 pattern
        // 1. match expr:
        //       cond1 => stmt1
        //       cond2 => stmt2
        // then type of expr and cond should match
        // if stmt is expr statement then type of match is type of stmt
        // otherwise type of match is void
        // 2. match:
        //       cond1 => stmt1
        //       cond2 => stmt2
        // then type of cond should be bool
        // if stmt is expr statement then type of match is type of stmt
        // otherwise type of match is void
        void typing_match(ast::Match* m) {
            if (m->cond) {
                typing_expr(m->cond);
            }
            std::shared_ptr<ast::Type> candidate;
            std::shared_ptr<ast::Expr> any_match;
            bool trial_match = false;
            auto report_any_match = [&](auto& c) {
                error(c->loc, "any match (`..`) must be unique and be end of in match branch")
                    .error(any_match->loc, "any match (`..`) is already defined here")
                    .report();
            };
            for (auto& c : m->branch) {
                // TODO(on-keyday): check exhaustiveness for range, mainly for enum and int
                if (any_match && !trial_match) {
                    if (m->cond) {
                        report_any_match(c);
                    }
                    trial_match = true;
                }
                typing_expr(c->cond);

                // check match branch condition type
                if (c->cond->expr_type) {
                    if (m->cond) {
                        if (m->cond->expr_type) {
                            int_type_fitting(m->cond->expr_type, c->cond->expr_type);
                            literal_range_fitting(m->cond->expr_type, c->cond);
                            if (!comparable_type(m->cond->expr_type, c->cond->expr_type)) {
                                report_not_comparable_type(m->cond->loc, m->cond->expr_type, c->cond->expr_type);
                            }
                        }
                    }
                    else {
                        if (!ast::is_any_range(c->cond)) {
                            check_bool(c->cond.get());
                        }
                    }
                }
                typing_object(c->then);
                if (auto sc = ast::as<ast::ScopedStatement>(c->then)) {
                    if (auto exp = ast::as<ast::Expr>(sc->statement)) {
                        if (!candidate) {
                            candidate = exp->expr_type;
                        }
                        else {
                            if (candidate->node_type != ast::NodeType::void_type) {
                                int_type_fitting(candidate, exp->expr_type);
                                if (!equal_type(candidate, exp->expr_type)) {
                                    candidate = void_type(m->loc);
                                }
                            }
                        }
                    }
                    else {
                        if (!candidate || candidate->node_type != ast::NodeType::void_type) {
                            candidate = void_type(m->loc);
                        }
                    }
                }
                else if (auto block = ast::as<ast::IndentBlock>(c->then)) {
                    if (auto exp = ast::as<ast::Expr>(block->elements.back())) {
                        if (!candidate) {
                            candidate = exp->expr_type;
                        }
                        else {
                            if (candidate->node_type != ast::NodeType::void_type) {
                                int_type_fitting(candidate, exp->expr_type);
                                if (!equal_type(candidate, exp->expr_type)) {
                                    candidate = void_type(m->loc);
                                }
                            }
                        }
                    }
                    else {
                        if (!candidate || candidate->node_type != ast::NodeType::void_type) {
                            candidate = void_type(m->loc);
                        }
                    }
                }
                if (ast::is_any_range(c->cond)) {
                    any_match = c->cond;
                }
                else if (trial_match) {
                    report_any_match(c);
                }
            }
            m->trial_match = trial_match;
            m->struct_union_type->exhaustive = any_match != nullptr;
            // if no any match, but maybe exhaustive, then we need to check exhaustiveness
            if (m->cond && !m->struct_union_type->exhaustive) {
                check_exhaustiveness(m);
            }
            m->expr_type = candidate ? candidate : void_type(m->loc);
            // TODO(on-keyday): analyze match branch to decide actual constant level
            m->constant_level = ast::ConstantLevel::variable;

            if (candidate && !ast::as<ast::VoidType>(candidate)) {  // replace with ImplicitYield
                for (auto& c : m->branch) {
                    auto& then_ref = c->then;
                    if (auto sc = ast::as<ast::ScopedStatement>(then_ref)) {
                        sc->statement = std::make_shared<ast::ImplicitYield>(ast::cast_to<ast::Expr>(sc->statement));
                    }
                }
            }
        }

        auto decide_constant_level(ast::ConstantLevel a, ast::ConstantLevel b) {
            return middle::decide_constant_level(a, b);
        }

        void typing_binary(const std::shared_ptr<ast::Binary>& b) {
            auto op = b->op;
            auto& lty = b->left->expr_type;
            auto& rty = b->right->expr_type;
            if (!lty || !rty) {
                warn_not_typed(b);
                return;  // not typed yet
            }
            if (op == ast::BinaryOp::equal || op == ast::BinaryOp::not_equal ||
                op == ast::BinaryOp::less || op == ast::BinaryOp::less_or_eq ||
                op == ast::BinaryOp::grater || op == ast::BinaryOp::grater_or_eq) {
                const auto left_value = ast::tool::plain_constant(b->left);
                const auto right_value = ast::tool::plain_constant(b->right);
                if (left_value && right_value && (*left_value < 0 || *right_value < 0)) {
                    // The unsigned type of a constant like `n ::= 20` is only the width that its value
                    // needs, so two constants are compared by their values, not converted to each other.
                    b->constant_level = ast::ConstantLevel::constant;
                    b->expr_type = std::make_shared<ast::BoolType>(b->loc);
                    return;
                }
            }
            int_type_fitting(lty, rty);
            if (op == ast::BinaryOp::equal || op == ast::BinaryOp::not_equal) {
                literal_range_fitting(lty, b->right);
                literal_range_fitting(rty, b->left);
            }
            b->constant_level = decide_constant_level(b->left->constant_level, b->right->constant_level);
            auto cmp_lty = unwrap_ident_type(lty);
            auto cmp_rty = unwrap_ident_type(rty);
            if (!cmp_lty || !cmp_rty) {
                warn_type_not_found(b, nullptr);
                return;
            }
            auto report_binary_error = [&] {
                error(b->loc, "binary op ", ast::to_string(b->op), " is not valid")
                    .error(b->left->loc, "left type is ", ast::node_type_to_string(cmp_lty->node_type))
                    .error(b->right->loc, "right type is ", ast::node_type_to_string(cmp_rty->node_type))
                    .report();
            };
            switch (op) {
                case ast::BinaryOp::left_logical_shift:
                case ast::BinaryOp::right_logical_shift:
                case ast::BinaryOp::add:
                case ast::BinaryOp::sub:
                case ast::BinaryOp::mul:
                case ast::BinaryOp::div:
                case ast::BinaryOp::mod: {
                    auto typ = common_type(cmp_lty, cmp_rty);
                    if (typ) {
                        b->expr_type = std::move(typ);
                        return;
                    }
                    report_binary_error();
                }
                case ast::BinaryOp::bit_and:
                case ast::BinaryOp::bit_or:
                case ast::BinaryOp::bit_xor: {
                    if (lty->node_type == ast::NodeType::int_type &&
                        rty->node_type == ast::NodeType::int_type) {
                        if (!equal_type(rty, lty)) {
                            report_not_equal_type(b->loc, rty, lty);
                        }
                        b->expr_type = lty;
                        return;
                    }
                    report_binary_error();
                }
                case ast::BinaryOp::equal:
                case ast::BinaryOp::not_equal:
                case ast::BinaryOp::less:
                case ast::BinaryOp::less_or_eq:
                case ast::BinaryOp::grater:
                case ast::BinaryOp::grater_or_eq: {
                    if (!comparable_type(lty, rty)) {
                        report_not_comparable_type(b->loc, lty, rty);
                    }
                    b->expr_type = std::make_shared<ast::BoolType>(b->loc);
                    return;
                }
                case ast::BinaryOp::logical_and:
                case ast::BinaryOp::logical_or: {
                    if (lty->node_type == ast::NodeType::bool_type &&
                        rty->node_type == ast::NodeType::bool_type) {
                        b->expr_type = std::make_shared<ast::BoolType>(b->loc);
                        return;
                    }
                    report_binary_error();
                }
                case ast::BinaryOp::comma: {
                    b->expr_type = rty;
                    return;
                }
                default: {
                    report_binary_error();
                }
            }
        }

        void typing_binary_expr(const std::shared_ptr<ast::Binary>& bin) {
            auto op = bin->op;
            typing_expr(
                bin->left,
                op == ast::BinaryOp::define_assign || op == ast::BinaryOp::const_assign ||
                    op == ast::BinaryOp::in_assign /*`for x in range*/);
            typing_expr(bin->right);
            switch (op) {
                case ast::BinaryOp::assign:
                case ast::BinaryOp::define_assign:
                case ast::BinaryOp::const_assign:
                case ast::BinaryOp::in_assign:
                case ast::BinaryOp::append_assign:
                case ast::BinaryOp::add_assign:
                case ast::BinaryOp::sub_assign:
                case ast::BinaryOp::mul_assign:
                case ast::BinaryOp::div_assign:
                case ast::BinaryOp::mod_assign:
                case ast::BinaryOp::left_logical_shift_assign:
                case ast::BinaryOp::right_logical_shift_assign:
                case ast::BinaryOp::left_arithmetic_shift_assign:
                case ast::BinaryOp::right_arithmetic_shift_assign:
                case ast::BinaryOp::bit_and_assign:
                case ast::BinaryOp::bit_or_assign:
                case ast::BinaryOp::bit_xor_assign:
                    typing_assign(bin);
                    break;
                default:
                    typing_binary(bin);
            }
        }

        void typing_unary(ast::Unary* unary) {
            typing_expr(unary->expr);
            switch (unary->op) {
                case ast::UnaryOp::minus_sign:
                case ast::UnaryOp::not_: {
                    unary->expr_type = unary->expr->expr_type;
                    unary->constant_level = unary->expr->constant_level;
                    break;
                }
                default: {
                    unsupported(unary);
                }
            }
        }

        void typing_paren(ast::Paren* paren) {
            typing_expr(paren->expr);
            paren->expr_type = paren->expr->expr_type;
            paren->constant_level = paren->expr->constant_level;
        }

        bool is_reference_or_unknown(ast::IdentUsage usage) {
            return usage == ast::IdentUsage::unknown ||
                   usage == ast::IdentUsage::reference ||
                   usage == ast::IdentUsage::reference_type ||
                   usage == ast::IdentUsage::maybe_type ||
                   usage == ast::IdentUsage::reference_member ||
                   usage == ast::IdentUsage::reference_member_type ||
                   usage == ast::IdentUsage::reference_builtin_fn;
        }

        int get_damerau_levenshtein(const std::string& s1, const std::string& s2, size_t min_dist) {
            size_t n = s1.length();
            size_t m = s2.length();
            if (n > m) {
                return get_damerau_levenshtein(s2, s1, min_dist);
            }

            if (m - n > min_dist) {
                return min_dist + 1;  // これ以上の距離の候補は無視する
            }

            // a lower bound of the distance without the table: an insertion, a deletion or a
            // substitution changes by one at most the characters that one has more than the other
            // (on each side), a transposition changes none
            {
                int counts[256] = {};
                for (unsigned char c : s1) counts[c]++;
                for (unsigned char c : s2) counts[c]--;
                int more = 0, less = 0;
                for (int c : counts) {
                    if (c > 0) more += c;
                    else less -= c;
                }
                if (static_cast<size_t>(std::max(more, less)) >= min_dist) {
                    return min_dist + 1;  // これ以上の距離の候補は無視する
                }
            }

            // 3 行の DP 表 (転置で 2 つ前の行を見る)。行を使い回すので割り当ては呼び出しごとに無い。
            // the caller takes a distance only if it is below min_dist: when two rows in a row are all
            // min_dist or more, so are the rows after them (each value comes from the two rows above or
            // from the left with + 1), and the distance is min_dist or more
            thread_local std::vector<int> rows;
            rows.assign(3 * (m + 1), 0);
            int* prev2 = rows.data();
            int* prev = prev2 + (m + 1);
            int* cur = prev + (m + 1);
            for (size_t j = 0; j <= m; ++j) prev[j] = j;
            int prev_min = 0;
            const int limit = static_cast<int>(min_dist);

            for (size_t i = 1; i <= n; ++i) {
                cur[0] = i;
                int row_min = cur[0];
                for (size_t j = 1; j <= m; ++j) {
                    int cost = (s1[i - 1] == s2[j - 1]) ? 0 : 1;

                    // 基本の3操作（挿入、削除、置換）
                    cur[j] = std::min({
                        prev[j] + 1,          // 削除
                        cur[j - 1] + 1,       // 挿入
                        prev[j - 1] + cost    // 置換
                    });

                    // 隣接文字の入れ替え（転置）のチェック
                    if (i > 1 && j > 1 &&
                        s1[i - 1] == s2[j - 2] && s1[i - 2] == s2[j - 1]) {
                        cur[j] = std::min(cur[j], prev2[j - 2] + cost);
                    }
                    row_min = std::min(row_min, cur[j]);
                }
                if (row_min >= limit && prev_min >= limit) {
                    return min_dist + 1;  // これ以上の距離の候補は無視する
                }
                prev_min = row_min;
                int* old = prev2;
                prev2 = prev;
                prev = cur;
                cur = old;
            }
            return prev[m];
        }

        std::optional<std::shared_ptr<ast::Ident>> find_matching_ident(ast::Ident* ident, std::shared_ptr<ast::Ident>* levenshtein_candidate = nullptr) {
            if (auto found = recurse_detect.find(ident); found != recurse_detect.end()) {
                return std::nullopt;  // 再帰的な参照は無視する
            }
            bool global_search = false;
            size_t min_dist = 3;  // これ以上の距離の候補は無視する
            auto search = [&](std::shared_ptr<ast::Ident>& def, bool may_forward) {
                if (ident == def.get() || is_reference_or_unknown(def->usage)) return false;
                if (ident->ident == def->ident) {
                    return true;
                }
                if (!levenshtein_candidate) {
                    return false;
                }
                size_t dist = get_damerau_levenshtein(ident->ident, def->ident, min_dist);
                if (dist < min_dist) {
                    min_dist = dist;
                    *levenshtein_candidate = def;
                }
                return false;
            };
            auto found = ident->scope->lookup_backward(search, ident);
            if (found) {
                return found;
            }
            global_search = true;
            return current_global->lookup_forward(search);
        }

        std::shared_ptr<ast::UnionType> lookup_union(const std::shared_ptr<ast::Type>& typ) {
            if (ast::as<ast::UnionType>(typ)) {
                return ast::cast_to<ast::UnionType>(typ);
            }
            return nullptr;
        }

        std::shared_ptr<ast::StructType> lookup_struct(const std::shared_ptr<ast::Type>& typ,
                                                       std::shared_ptr<ast::GenericType>* via_generic = nullptr) {
            auto t = typ;
            if (auto ident = ast::as<ast::IdentType>(t)) {
                auto b = ident->base.lock();
                if (!b) {
                    typing_ident_type(ident, true);
                    b = ident->base.lock();
                }
                t = b;
            }
            if (auto gt = ast::as<ast::GenericType>(t)) {
                if (via_generic) {
                    *via_generic = ast::cast_to<ast::GenericType>(t);
                }
                if (gt->base_type) {
                    auto b = gt->base_type->base.lock();
                    if (b) t = b;
                }
            }
            if (ast::as<ast::StructType>(t)) {
                return ast::cast_to<ast::StructType>(t);
            }
            return nullptr;
        }

        // Compound types are shallow-cloned so the raw generic's AST stays
        // untouched; callers typically use this at use sites, not in storage.
        std::shared_ptr<ast::Type> substitute_type_via_param_map(
            const std::shared_ptr<ast::Type>& ty,
            ast::Format* fmt,
            const std::vector<std::shared_ptr<ast::Type>>& args) {
            if (!ty) return ty;
            if (auto it = ast::as<ast::IdentType>(ty); it && it->ident) {
                auto def_raw = ast::as<ast::Ident>(it->ident->base.lock());
                if (def_raw) {
                    for (size_t i = 0; i < fmt->type_parameters.size(); ++i) {
                        auto& tp = fmt->type_parameters[i];
                        if (tp && tp->ident.get() == def_raw) {
                            return args[i];
                        }
                    }
                }
                return ty;
            }
            if (auto arr = ast::as<ast::ArrayType>(ty)) {
                auto new_elem = substitute_type_via_param_map(arr->element_type, fmt, args);
                if (new_elem.get() == arr->element_type.get()) return ty;
                auto new_arr = std::make_shared<ast::ArrayType>(
                    arr->loc, std::shared_ptr<ast::Expr>(arr->length), arr->end_loc,
                    std::shared_ptr<ast::Type>(new_elem));
                new_arr->length_value = arr->length_value;
                new_arr->bit_alignment = arr->bit_alignment;
                new_arr->non_dynamic_allocation = arr->non_dynamic_allocation;
                return new_arr;
            }
            if (auto gt = ast::as<ast::GenericType>(ty)) {
                std::vector<std::shared_ptr<ast::Type>> new_args;
                new_args.reserve(gt->type_arguments.size());
                bool changed = false;
                for (auto& a : gt->type_arguments) {
                    auto na = substitute_type_via_param_map(a, fmt, args);
                    if (na.get() != a.get()) {
                        changed = true;
                    }
                    new_args.push_back(std::move(na));
                }
                if (!changed) {
                    return ty;
                }
                auto new_gt = std::make_shared<ast::GenericType>(gt->loc);
                // Fresh IdentType: monomorphize keys its rebind table on IdentType*,
                // and the raw template's base_type is the same pointer stored in Format::depends.
                if (gt->base_type) {
                    auto& src = gt->base_type;
                    auto new_base = std::make_shared<ast::IdentType>(
                        src->loc, src->ident, std::shared_ptr<ast::Type>{});
                    new_base->base = src->base;
                    new_base->import_ref = src->import_ref;
                    new_base->bit_size = src->bit_size;
                    new_base->bit_alignment = src->bit_alignment;
                    new_base->non_dynamic_allocation = src->non_dynamic_allocation;
                    new_gt->base_type = std::move(new_base);
                }
                new_gt->type_arguments = std::move(new_args);
                new_gt->bit_alignment = gt->bit_alignment;
                new_gt->bit_size = gt->bit_size;
                new_gt->non_dynamic_allocation = gt->non_dynamic_allocation;
                return new_gt;
            }
            return ty;
        }

        std::shared_ptr<ast::Type> substitute_type_params_via_generic(
            const std::shared_ptr<ast::Type>& ty,
            const std::shared_ptr<ast::GenericType>& gt) {
            if (!ty || !gt || !gt->base_type) return ty;
            auto struct_base = gt->base_type->base.lock();
            auto st = ast::as<ast::StructType>(struct_base);
            if (!st) return ty;
            auto fmt = ast::as<ast::Format>(st->base.lock());
            if (!fmt) return ty;
            if (fmt->type_parameters.size() != gt->type_arguments.size()) return ty;
            return substitute_type_via_param_map(ty, fmt, gt->type_arguments);
        }

        std::shared_ptr<ast::EnumType> lookup_enum(const std::shared_ptr<ast::Type>& typ) {
            auto t = typ;
            if (auto ident = ast::as<ast::IdentType>(t)) {
                auto b = ident->base.lock();
                if (!b) {
                    typing_ident_type(ident, true);
                    b = ident->base.lock();
                }
                t = b;
            }
            if (ast::as<ast::EnumType>(t)) {
                return ast::cast_to<ast::EnumType>(t);
            }
            return nullptr;
        }

        void typing_cond(ast::Cond* cond) {
            typing_expr(cond->cond);
            typing_expr(cond->then);
            typing_expr(cond->els);
            if (cond->cond->expr_type) {
                check_bool(cond->cond.get());
            }
            // even if cond->cond is not typed, we still need to type then and else
            if (!cond->then->expr_type || !cond->els->expr_type) {
                warn_not_typed(cond);
                return;  // not typed yet
            }
            auto lty = cond->then->expr_type;
            auto rty = cond->els->expr_type;
            auto ty = common_type(lty, rty);
            if (!ty) {
                report_not_have_common_type(cond->loc, lty, rty);
            }
            cond->expr_type = ty;
            cond->constant_level = decide_constant_level(cond->cond->constant_level, decide_constant_level(cond->then->constant_level, cond->els->constant_level));
        }

        void call_to_cast(ast::Call* call, NodeReplacer base_node, ast::TypeLiteral* typ_lit) {
            // replace with cast node
            auto s = ast::as<ast::IdentType>(typ_lit->type_literal);
            assert(s);
            std::shared_ptr<ast::Node> base;
            lexer::Loc def_loc;
            if (s->import_ref) {
                auto def = s->import_ref->base.lock();
                base = def->base.lock();
                def_loc = def->loc;
            }
            else {
                auto def = s->ident->base.lock();
                assert(def);
                assert(def->node_type == ast::NodeType::ident);
                base = ast::as<ast::Ident>(def)->base.lock();
                def_loc = def->loc;
            }
            if (ast::as<ast::Enum>(base) || ast::as<ast::Format>(base)) {
                call->expr_type = typ_lit->type_literal;
            }
            else {
                error(call->callee->loc, "expect enum or format type but not")
                    .error(def_loc, "type is ", ast::node_type_to_string(base->node_type))
                    .report();
            }
            if (call->arguments.size() > 1) {
                error(call->loc, "expect 0 or 1 argument but got ", nums(call->arguments.size())).report();
            }
            auto copy = call->expr_type;
            assert(copy);
            auto cast = std::make_shared<ast::Cast>(ast::cast_to<ast::Call>(base_node.to_node()), std::move(copy),
                                                    call->arguments);
            base_node.replace(std::move(cast));
            for (auto& arg : call->arguments) {
                typing_expr(arg);
            }
        }

        // the value of a plain_constant, which is less than 65 bits long
        static std::string constant_text(__int128 value) {
            const bool negative = value < 0;
            return (negative ? "-" : "") + nums(std::uint64_t(negative ? -value : value));
        }

        // f32.from_bits(x) and x.to_bits(): the width of both types is the same
        void typing_bit_cast(ast::BitCast* cast) {
            typing_expr(cast->target);
            cast->constant_level = cast->target->constant_level;
            if (!cast->target->expr_type) {
                warn_not_typed(cast);
                return;
            }
            auto to = ast::as<ast::FloatType>(cast->expr_type);
            if (!to) {
                return;  // to_bits: the type was made from the one of the target
            }
            const auto bits = *to->bit_size;
            const auto name = brgen::concat("f", nums(bits), ".from_bits()");
            if (bits != 16 && bits != 32 && bits != 64) {
                error(cast->loc, name, " is not supported; use f16, f32 or f64").report();
            }
            // the type of a constant is only as wide as its value
            if (auto value = ast::tool::plain_constant(cast->target)) {
                if (*value < 0 || *value >> bits != 0) {
                    error(cast->target->loc, name, " takes a value of ", nums(bits), " bits, and ", constant_text(*value), " does not fit").report();
                }
                std::shared_ptr<ast::Type> type = std::make_shared<ast::IntType>(cast->loc, bits, ast::Endian::unspec, false);
                int_type_fitting(cast->target->expr_type, type);
                return;
            }
            const auto expected = brgen::concat("an unsigned integer of ", nums(bits), " bits");
            auto from = ast::as<ast::IntType>(cast->target->expr_type);
            if (!from) {
                error(cast->target->loc, name, " takes ", expected, " but got ", ast::as<ast::FloatType>(cast->target->expr_type) ? "float type" : ast::node_type_to_string(cast->target->expr_type->node_type))
                    .report();
            }
            if (from->is_signed || from->bit_size != bits) {
                error(cast->target->loc, name, " takes ", expected, " but got ", from->is_signed ? "i" : "u", nums(*from->bit_size),
                      "; write f", nums(bits), ".from_bits(u", nums(bits), "(", ast::tool::source_text(cast->target), "))")
                    .report();
            }
        }

        // replaces f32.from_bits(x) and x.to_bits() of a float x
        bool replace_bit_cast(ast::Call* call, NodeReplacer base_node) {
            auto selector = ast::as<ast::MemberAccess>(call->callee);
            if (!selector) {
                return false;
            }
            std::shared_ptr<ast::Expr> target;
            std::shared_ptr<ast::Type> type;
            const auto& name = selector->member->ident;
            if (auto lit = ast::as<ast::TypeLiteral>(selector->target); lit && name == "from_bits") {
                auto to = ast::as<ast::FloatType>(lit->type_literal);
                if (!to) {
                    return false;
                }
                if (to->endian != ast::Endian::unspec) {
                    error(lit->loc, "the bits of a value have no byte order; write f", nums(*to->bit_size), ".from_bits(", call->arguments.size() == 1 ? ast::tool::source_text(call->arguments[0]) : "...", ")").report();
                }
                if (call->arguments.size() != 1) {
                    error(call->loc, "from_bits expects 1 argument but got ", nums(call->arguments.size())).report();
                }
                target = call->arguments[0];
                type = lit->type_literal;
            }
            else if (!lit && name == "to_bits") {
                typing_expr(selector->target);
                auto from = ast::as<ast::FloatType>(selector->target->expr_type);
                if (!from) {
                    return false;  // a function of a format, or an error
                }
                if (call->arguments.size() != 0) {
                    error(call->loc, "to_bits expects no argument but got ", nums(call->arguments.size())).report();
                }
                target = selector->target;
                type = std::make_shared<ast::IntType>(call->loc, *from->bit_size, ast::Endian::unspec, false);
            }
            else {
                return false;
            }
            selector->member->usage = ast::IdentUsage::reference_builtin_fn;
            auto cast = std::make_shared<ast::BitCast>(std::move(target), ast::cast_to<ast::Call>(base_node.to_node()));
            cast->expr_type = std::move(type);
            auto cast_ptr = cast.get();
            base_node.replace(std::move(cast));
            typing_bit_cast(cast_ptr);
            return true;
        }

        void typing_call(ast::Call* call, NodeReplacer base_node) {
            if (replace_bit_cast(call, base_node)) {
                return;
            }
            typing_expr(call->callee);
            if (auto typ_lit = ast::as<ast::TypeLiteral>(call->callee)) {
                call_to_cast(call, base_node, typ_lit);
                return;
            }
            if (!call->callee->expr_type) {
                warn_not_typed(call);
                // anyway, we need to type arguments
                for (auto& arg : call->arguments) {
                    typing_expr(arg);
                }
                return;  // not typed yet
            }
            auto type = ast::as<ast::FunctionType>(call->callee->expr_type);
            if (!type) {
                error(call->callee->loc, "expect function type but not").report();
            }
            if (call->arguments.size() != type->parameters.size()) {
                error(call->loc, "expect ", nums(type->parameters.size()), " arguments but got ", nums(call->arguments.size()))
                    .error(type->loc, "function is defined here")
                    .report();
            }
            for (size_t i = 0; i < call->arguments.size(); i++) {
                typing_expr(call->arguments[i]);
                if (!call->arguments[i]->expr_type) {
                    warn_not_typed(call);
                    continue;  // not typed yet
                }
                int_type_fitting(call->arguments[i]->expr_type, type->parameters[i]);
                typing_object(type->parameters[i]);
                if (!equal_type(call->arguments[i]->expr_type, type->parameters[i])) {
                    report_not_equal_type(call->arguments[i]->loc, call->arguments[i]->expr_type, type->parameters[i]);
                }
            }
            call->expr_type = type->return_type;
            // TODO(on-keyday): in the future, we may need to analyze function body to decide actual constant level
            call->constant_level = ast::ConstantLevel::variable;
        }

        void typing_enum_member_access(ast::MemberAccess* selector, ast::TypeLiteral* tylit) {
            auto ty = ast::as<ast::IdentType>(tylit->type_literal);
            if (!ty) {
                error(selector->target->loc, "expect enum type but not")
                    .error(tylit->type_literal->loc, "type is ", ast::node_type_to_string(tylit->type_literal->node_type))
                    .report();
            }
            if (auto def = ast::as<ast::EnumType>(ty->base.lock())) {
                auto enum_ = def->base.lock();
                assert(enum_);
                selector->expr_type = enum_->enum_type;
                selector->member->expr_type = enum_->enum_type;
                auto member = enum_->lookup(selector->member->ident);
                if (!member) {
                    auto r = error(selector->member->loc, "member of enum ", ty->ident->ident, ".", selector->member->ident, " is not defined");
                    r.error(tylit->loc, "enum ", enum_->ident->ident, " is defined here").report();
                }
                selector->base = member->ident;
                return;
            }
            else {
                error(selector->target->loc, "expect enum type but not")
                    .error(tylit->type_literal->loc, "type is ", ast::node_type_to_string(tylit->type_literal->node_type))
                    .report();
            }
        }

        void typing_index(ast::Index* idx) {
            typing_expr(idx->expr);
            typing_expr(idx->index);
            if (!idx->expr->expr_type || !idx->index->expr_type) {
                warn_not_typed(idx);
                return;
            }
            auto arr_ty = ast::as<ast::ArrayType>(idx->expr->expr_type);
            // a field in an `if` (`if Mask == 1: MaskingKey :[4]u8`) is indexed through the type
            // its present candidates share, as a member access is. Whether it is there is the
            // author's responsibility.
            if (auto union_ = ast::as<ast::UnionType>(idx->expr->expr_type); !arr_ty && union_) {
                typing_union_type(union_);
                arr_ty = ast::as<ast::ArrayType>(union_->common_type);
            }
            if (!arr_ty) {
                error(idx->expr->loc, "expect array type but not")
                    .error(idx->expr->expr_type->loc, "type is ", ast::node_type_to_string(idx->expr->expr_type->node_type))
                    .report();
            }
            idx->expr_type = arr_ty->element_type;
            idx->constant_level = decide_constant_level(idx->expr->constant_level, idx->index->constant_level);
        }

        void typing_array_length(ast::MemberAccess* selector, ast::ConstantLevel level) {
            selector->member->usage = ast::IdentUsage::reference_builtin_fn;
            selector->expr_type = std::make_shared<ast::IntType>(selector->loc, 64, ast::Endian::unspec, false);
            selector->constant_level = level;
        }

        void typing_builtin_member_access(ast::MemberAccess* selector) {
            if (auto arr = ast::as<ast::ArrayType>(selector->target->expr_type)) {
                if (selector->member->ident == "length") {
                    typing_array_length(selector, arr->length_value ? ast::ConstantLevel::constant : ast::ConstantLevel::immutable_variable);
                    return;  // length is a builtin function of array
                }
                error(selector->member->loc, "member ", selector->member->ident, " is not usable for array; use `.length` instead")
                    .error(selector->target->loc, "type is ", ast::node_type_to_string(selector->target->expr_type->node_type))
                    .report();
            }
            else if (auto ident = ast::as<ast::IdentType>(selector->target->expr_type)) {
                if (auto enum_ = ast::as<ast::EnumType>(ident->base.lock())) {
                    if (selector->member->ident == "is_defined") {
                        selector->member->usage = ast::IdentUsage::reference_builtin_fn;
                        selector->expr_type = std::make_shared<ast::BoolType>(selector->loc);
                        selector->constant_level = selector->target->constant_level;
                        return;  // is_defined is a builtin function of enum
                    }
                }
                error(selector->member->loc, "member ", selector->member->ident, " is not usable for enum; use `.is_defined` instead")
                    .error(selector->target->loc, "type is ", ast::node_type_to_string(selector->target->expr_type->node_type))
                    .report();
            }
            error(selector->target->loc, "expect struct type but not")
                .error(selector->target->expr_type->loc, "type is ", ast::node_type_to_string(selector->target->expr_type->node_type))
                .report();
        }

        void typing_member_access(ast::MemberAccess* selector) {
            typing_expr(selector->target);
            if (auto tylit = ast::as<ast::TypeLiteral>(selector->target)) {
                typing_enum_member_access(selector, tylit);
                return;
            }
            if (!selector->target->expr_type) {
                warn_not_typed(selector);
                return;
            }
            std::shared_ptr<ast::Member> stmt;
            std::shared_ptr<ast::GenericType> via_generic;
            auto target_type = selector->target->expr_type;
            if (auto union_ = lookup_union(target_type)) {
                // Member access through a union type, e.g. a conditionally-present
                // field (`if cond: size :Varint` accessed as `x.size.value`) or a
                // value produced by a conditional/ternary branch. Resolve the
                // member via the union's common type -- the type shared by all
                // present candidates. Whether the member is actually available at
                // runtime is the format author's responsibility (typically guarded
                // with `available(...)`); the union's conditions stay recoverable
                // from the target's expr_type for downstream passes.
                typing_union_type(union_.get());
                auto common = union_->common_type;
                if (ast::as<ast::ArrayType>(common) && selector->member->ident == "length") {
                    // not a constant, even of a fixed length: the field may not be there
                    typing_array_length(selector, ast::ConstantLevel::immutable_variable);
                    return;
                }
                if (!common || !lookup_struct(common)) {
                    error(selector->target->loc,
                          "member access through union type is only supported when its present candidates share a common struct type")
                        .report();
                }
                target_type = common;
            }
            if (auto type = lookup_struct(target_type, &via_generic)) {
                stmt = type->lookup(selector->member->ident);
                if (!stmt) {
                    warnings.warning(selector->member->loc, "member ", selector->member->ident, " is not defined");
                    if (auto f = ast::as<ast::Member>(type->base.lock())) {
                        warnings.warning(f->ident->loc, "type ", f->ident->ident, " is defined here");
                    }
                    return;
                }
                else if (auto fn = ast::as<ast::Function>(stmt); fn && !typing_member_functions.insert(fn).second) {
                    // The body of this function is being typed, and it reaches the function again.
                    // The declared type is enough here.
                    typing_object(fn->func_type);
                }
                else {
                    const auto done = futils::helper::defer([&] { typing_member_functions.erase(fn); });
                    typing_object(stmt);
                }
            }
            else {
                typing_builtin_member_access(selector);
                return;
            }
            if (auto field = ast::as<ast::Field>(stmt)) {
                auto ft = field->field_type;
                if (via_generic) {
                    ft = substitute_type_params_via_generic(ft, via_generic);
                }
                selector->expr_type = ft;
                selector->member->expr_type = ft;
                selector->base = stmt->ident;
            }
            else if (auto fn = ast::as<ast::Function>(stmt)) {
                selector->expr_type = fn->func_type;
                selector->member->expr_type = fn->func_type;
                selector->base = stmt->ident;
            }
            else if (auto fmt = ast::as<ast::Format>(stmt)) {
                selector->base = fmt->ident;
                selector->member->usage = ast::IdentUsage::reference_member_type;
            }
            else if (auto state_ = ast::as<ast::State>(stmt)) {
                selector->base = state_->ident;
                selector->member->usage = ast::IdentUsage::reference_member_type;
            }
            else if (auto enum_ = ast::as<ast::Enum>(stmt)) {
                selector->base = enum_->ident;
                selector->member->usage = ast::IdentUsage::reference_member_type;
            }
            else {
                error(selector->member->loc, "member ", selector->member->ident, " is not a field, function, format, state or enum")
                    .error(stmt->ident->loc, "member ", selector->member->ident, " is defined here")
                    .report();
            }
        }

        void typing_range(const std::shared_ptr<ast::Range>& r) {
            if (r->start) {
                typing_expr(r->start);
            }
            if (r->end) {
                typing_expr(r->end);
            }
            if (r->start && r->end) {
                if (!r->start->expr_type || !r->end->expr_type) {
                    warn_not_typed(r);
                    return;
                }
                int_type_fitting(r->start->expr_type, r->end->expr_type);
                if (!equal_type(r->start->expr_type, r->end->expr_type)) {
                    report_not_equal_type(r->loc, r->start->expr_type, r->end->expr_type);
                }
            }
            auto range_type = std::make_shared<ast::RangeType>(r->loc);
            if (r->start) {
                range_type->base_type = r->start->expr_type;
            }
            else if (r->end) {
                range_type->base_type = r->end->expr_type;
            }
            range_type->range = r;
            r->expr_type = range_type;
            r->constant_level = decide_constant_level(r->start ? r->start->constant_level : ast::ConstantLevel::constant,
                                                      r->end ? r->end->constant_level : ast::ConstantLevel::constant);
        }

        std::shared_ptr<ast::IdentType> get_final_ident_type(const std::shared_ptr<ast::Type>& typ) {
            if (auto ident = ast::as<ast::IdentType>(typ)) {
                return ast::cast_to<ast::IdentType>(typ);
            }
            if (auto arr = ast::as<ast::ArrayType>(typ)) {
                return get_final_ident_type(arr->element_type);
            }
            return nullptr;
        }

        void register_state_variable(const std::shared_ptr<ast::Ident>& ident) {
            auto maybe_field = ast::as<ast::Ident>(ident->base.lock())->base.lock();
            auto field = ast::as<ast::Field>(maybe_field);
            assert(field);
            auto ident_typ = get_final_ident_type(field->field_type);
            if (!ident_typ) {
                return;  // not a state variable
            }
            typing_ident_type(ident_typ.get(), true);
            auto l = ast::as<ast::StructType>(ident_typ->base.lock());
            if (!l) {
                return;  // not a state variable
            }
            auto st = ast::as<ast::State>(l->base.lock());
            if (!st) {
                return;  // not a state variable
            }
            auto s = ident->scope;
            while (s) {
                auto o = s->owner.lock();
                if (auto fmt = ast::as<ast::Format>(o)) {
                    auto field = ast::cast_to<ast::Field>(maybe_field);
                    field->is_state_variable = true;
                    fmt->state_variables.push_back(std::move(field));
                    return;
                }
                s = s->prev.lock();
            }
        }

        void typing_ident(const std::shared_ptr<ast::Ident>& ident, bool on_define, std::shared_ptr<ast::Ident>* levenshtein_candidate = nullptr) {
            if (ident->base.lock()) {
                assert(ident->usage != ast::IdentUsage::unknown);
                return;  // skip
            }
            if (auto found = find_matching_ident(ident.get(), levenshtein_candidate)) {
                auto& base = (*found);
                if (auto def = ast::as<ast::Binary>(base->base.lock());
                    def && !def->expr_type) {
                    recurse_detect.insert(ident.get());
                    auto guard = futils::helper::defer([&] { recurse_detect.erase(ident.get()); });
                    auto bin = ast::cast_to<ast::Binary>(base->base.lock());
                    typing_expr(bin->right);
                    typing_assign(bin);
                }
                ident->expr_type = base->expr_type;
                assert([&] {auto l=base->base.lock();return l&&l->node_type != ast::NodeType::ident; }());
                ident->base = base;
                ident->constant_level = base->constant_level;
                if (base->usage == ast::IdentUsage::define_enum ||
                    base->usage == ast::IdentUsage::define_format ||
                    base->usage == ast::IdentUsage::define_state ||
                    base->usage == ast::IdentUsage::define_type_parameter) {
                    assert(ident->expr_type == nullptr);
                    ident->usage = ast::IdentUsage::reference_type;
                }
                else {
                    ident->usage = ast::IdentUsage::reference;
                    if (base->usage == ast::IdentUsage::define_field) {
                        register_state_variable(ident);
                    }
                }
            }
            else {
                if (ident->usage == ast::IdentUsage::maybe_type) {
                }
                else if (!on_define) {
                    warn_not_typed(ident);
                }
            }
        }

        void typing_io_operation(ast::IOOperation* io) {
            switch (io->method) {
                case ast::IOMethod::unspec:
                    break;
                case ast::IOMethod::input_offset:
                case ast::IOMethod::input_remain:
                case ast::IOMethod::input_scope_length:
                case ast::IOMethod::input_bit_offset:
                    io->expr_type = std::make_shared<ast::IntType>(io->loc, 64, ast::Endian::unspec, false);
                    io->constant_level = ast::ConstantLevel::immutable_variable;
                    break;
                case ast::IOMethod::output_put:
                case ast::IOMethod::input_backward: {
                    io->expr_type = void_type(io->loc);
                    io->constant_level = ast::ConstantLevel::variable;
                    auto c = ast::as<ast::Call>(io->base);
                    assert(c);
                    for (auto& arg : c->arguments) {
                        typing_expr(arg, false);
                        io->arguments.push_back(arg);
                    }
                    break;
                }
                case ast::IOMethod::input_get:
                case ast::IOMethod::input_peek: {
                    io->constant_level = ast::ConstantLevel::variable;
                    auto c = ast::as<ast::Call>(io->base);
                    assert(c);
                    if (c->arguments.size() > 2) {
                        error(io->loc, "expect 0, 1 or 2 arguments but got ", nums(c->arguments.size())).report();
                    }
                    for (auto& arg : c->arguments) {
                        typing_expr(arg, false);
                    }
                    if (c->arguments.size() >= 1) {
                        auto typ = ast::as<ast::TypeLiteral>(c->arguments[0]);
                        if (!typ) {
                            error(c->arguments[0]->loc, "expect type literal but not")
                                .error(c->arguments[0]->loc, "type is ", ast::node_type_to_string(c->arguments[0]->node_type))
                                .report();
                        }
                        io->expr_type = typ->type_literal;
                    }
                    if (c->arguments.size() >= 2) {
                        io->arguments.push_back(c->arguments[1]);
                        // TODO(on-keyday): check integer type?
                    }
                    if (io->expr_type == nullptr) {
                        io->expr_type = std::make_shared<ast::IntType>(io->loc, 8, ast::Endian::unspec, false);
                    }
                    break;
                }
                case ast::IOMethod::config_endian_big:
                case ast::IOMethod::config_endian_little:
                case ast::IOMethod::config_endian_native:
                case ast::IOMethod::config_bit_order_lsb:
                case ast::IOMethod::config_bit_order_msb: {
                    io->expr_type = std::make_shared<ast::IntType>(io->loc, 8, ast::Endian::unspec, false);
                    io->constant_level = ast::ConstantLevel::constant;
                    break;
                }
                case ast::IOMethod::input_subrange: {
                    io->constant_level = ast::ConstantLevel::variable;
                    auto c = ast::as<ast::Call>(io->base);
                    assert(c);
                    if (c->arguments.size() != 1 && c->arguments.size() != 2) {
                        error(io->loc, "expect 1 or 2 arguments but got ", nums(c->arguments.size())).report();
                    }
                    for (auto& arg : c->arguments) {
                        typing_expr(arg, true);
                        io->arguments.push_back(arg);
                    }
                    auto u8_ty = std::make_shared<ast::IntType>(io->loc, 8, ast::Endian::unspec, false);
                    auto arr_ty = std::make_shared<ast::ArrayType>(io->loc, nullptr, io->loc, std::move(u8_ty));
                    io->expr_type = std::move(arr_ty);
                    break;
                }
            }
        }

        void typing_specify_order(ast::SpecifyOrder* b) {
            typing_expr(b->order, false);
            b->base->expr_type = void_type(b->loc);
            b->expr_type = b->base->expr_type;
            b->constant_level = b->order->constant_level;
            ast::tool::Evaluator eval;
            eval.ident_mode = ast::tool::EvalIdentMode::resolve_ident;
            if (auto val = eval.eval(b->order)) {
                // case 1 or 2
                if (val->type() == ast::tool::EResultType::integer) {
                    b->order_value = val->get<ast::tool::EResultType::integer>();
                }
                else if (val->type() == ast::tool::EResultType::boolean) {
                    b->order_value = val->get<ast::tool::EResultType::boolean>() ? 1 : 0;
                }
                else {
                    error(b->order->loc, "expect integer or boolean but got ", ast::tool::eval_result_type_str[int(val->type())]).report();
                }
            }
            b->constant_level = b->order_value ? ast::ConstantLevel::constant : ast::ConstantLevel::immutable_variable;
        }

        void ident_to_type_literal(NodeReplacer base_node, ast::Ident* ident) {
            auto expr = base_node.to_node();
            auto typ = std::make_shared<ast::IdentType>(ident->loc, ast::cast_to<ast::Ident>(expr));
            unwrap_reference_type_from_ident(typ.get());
            auto typ_lit = std::make_shared<ast::TypeLiteral>(ident->loc, std::move(typ), ident->loc);
            typ_lit->expr_type = std::make_shared<ast::MetaType>(ident->loc);
            base_node.replace(std::move(typ_lit));
        }

        void member_access_to_type_literal(NodeReplacer base_node, ast::MemberAccess* selector) {
            auto expr = base_node.to_node();
            auto member = selector->member;
            auto typ = std::make_shared<ast::IdentType>(selector->loc, std::move(member));
            typ->import_ref = ast::cast_to<ast::MemberAccess>(expr);
            unwrap_reference_type_from_ident(typ.get());
            auto typ_lit = std::make_shared<ast::TypeLiteral>(selector->loc, std::move(typ), selector->loc);
            typ_lit->expr_type = std::make_shared<ast::MetaType>(selector->loc);
            base_node.replace(std::move(typ_lit));
        }

        bool try_typing_literal(const std::shared_ptr<ast::Expr>& expr) {
            if (auto lit = ast::as<ast::IntLiteral>(expr)) {
                lit->expr_type = std::make_shared<ast::IntLiteralType>(ast::cast_to<ast::IntLiteral>(expr));
                lit->constant_level = ast::ConstantLevel::constant;
                return true;
            }

            if (auto lit = ast::as<ast::BoolLiteral>(expr)) {
                lit->expr_type = std::make_shared<ast::BoolType>(lit->loc);
                lit->constant_level = ast::ConstantLevel::constant;
                return true;
            }
            if (auto lit = ast::as<ast::StrLiteral>(expr)) {
                lit->expr_type = std::make_shared<ast::StrLiteralType>(ast::cast_to<ast::StrLiteral>(expr));
                lit->constant_level = ast::ConstantLevel::constant;
                return true;
            }

            if (ast::as<ast::SpecialLiteral>(expr)) {
                // typing already done
                return true;
            }

            if (auto typ = ast::as<ast::TypeLiteral>(expr)) {
                typing_object(typ->type_literal);
                expr->expr_type = std::make_shared<ast::MetaType>(typ->loc);
                expr->constant_level = ast::ConstantLevel::constant;
                return true;
            }

            if (auto ch = ast::as<ast::CharLiteral>(expr)) {
                auto bit = ast::aligned_bit(futils::binary::log2i(ch->code));
                expr->expr_type = std::make_shared<ast::IntType>(ch->loc, bit, ast::Endian::unspec, false);
                expr->constant_level = ast::ConstantLevel::constant;
                return true;
            }

            if (auto regex = ast::as<ast::RegexLiteral>(expr)) {
                expr->expr_type = std::make_shared<ast::RegexLiteralType>(ast::cast_to<ast::RegexLiteral>(expr));
                expr->constant_level = ast::ConstantLevel::constant;
                return true;
            }

            return false;
        }

        bool try_typing_and_maybe_replace_ident(NodeReplacer base_node, std::shared_ptr<ast::Expr>& expr, bool on_define) {
            if (auto ident = ast::as<ast::Ident>(expr)) {
                typing_ident(ast::cast_to<ast::Ident>(expr), on_define);
                if (base_node.place() == ast::NodeType::ident) {
                    return true;  // skip
                }
                if (ident->usage == ast::IdentUsage::reference_type) {
                    ident_to_type_literal(base_node, ident);
                }
                return true;
            }
            return false;
        }

        void typing_or_cond(ast::OrCond* or_cond) {
            std::shared_ptr<ast::Type> ty;
            ast::ConstantLevel level = ast::ConstantLevel::constant;
            for (auto& expr : or_cond->conds) {
                typing_expr(expr);
                if (!ty) {
                    ty = expr->expr_type;
                    level = expr->constant_level;
                }
                else {
                    auto tmp = OrCond_common_type(ty, expr->expr_type);
                    if (!tmp) {
                        report_not_have_common_type(or_cond->loc, ty, expr->expr_type);
                    }
                    ty = std::move(tmp);
                    level = decide_constant_level(level, expr->constant_level);
                }
            }
            or_cond->expr_type = std::move(ty);
            or_cond->constant_level = level;
        }

        // `lib.X`, where `X ::= ...` is at the top level of the file that lib is an import of
        std::shared_ptr<ast::Ident> find_imported_constant(ast::MemberAccess* selector) {
            typing_expr(selector->target);
            auto type = ast::as<ast::StructType>(selector->target->expr_type);
            auto import_ = type ? ast::as<ast::Import>(type->base.lock()) : nullptr;
            if (!import_) {
                return nullptr;
            }
            for (auto& element : import_->import_desc->elements) {
                auto def = ast::as<ast::Binary>(element);
                auto name = def && def->op == ast::BinaryOp::const_assign ? ast::as<ast::Ident>(def->left) : nullptr;
                if (name && name->ident == selector->member->ident) {
                    typing_expr(element);
                    return ast::cast_to<ast::Ident>(def->left);
                }
            }
            return nullptr;
        }

        void typing_and_maybe_replace_member_access(ast::MemberAccess* selector, NodeReplacer base_node) {
            if (auto constant = find_imported_constant(selector)) {
                // the member is the same as `X` in the file that defines it
                auto& member = selector->member;
                member->base = constant;
                member->usage = ast::IdentUsage::reference;
                member->expr_type = constant->expr_type;
                member->constant_level = constant->constant_level;
                selector->base = constant;
                selector->expr_type = constant->expr_type;
                selector->constant_level = constant->constant_level;
                return;
            }
            typing_member_access(selector);
            if (base_node.place() == ast::NodeType::member_access) {
                return;  // skip
            }
            if (selector->member->usage == ast::IdentUsage::reference_member_type) {
                member_access_to_type_literal(base_node, selector);
            }
        }

        void typing_expr(NodeReplacer base_node, bool on_define = false) {
            auto expr = ast::cast_to<ast::Expr>(base_node.to_node());
            // treat cast as a special case
            // Cast has already been typed in the previous pass
            // but inner expression may not be typed
            if (auto c = ast::as<ast::Cast>(expr)) {
                assert(c->expr_type);
                auto level = ast::ConstantLevel::constant;
                for (auto& args : c->arguments) {
                    typing_expr(args);
                    level = decide_constant_level(level, args->constant_level);
                }
                c->constant_level = level;
            }
            if (auto c = ast::as<ast::BitCast>(expr)) {
                typing_bit_cast(c);
            }
            if (auto a = ast::as<ast::Available>(expr)) {
                typing_expr(a->target, false);
                for (size_t i = 1; i < a->base->arguments.size(); i++) {
                    typing_expr(a->base->arguments[i], false);
                }
                a->constant_level = ast::ConstantLevel::variable;
                if (a->base->arguments.size() > 1) {
                    if (auto type_lit = ast::as<ast::TypeLiteral>(a->base->arguments[1])) {
                        typing_object(type_lit->type_literal);
                        a->expected_type = type_lit->type_literal;
                    }
                    else {
                        error(a->base->arguments[1]->loc, "expect type literal but not")
                            .error(a->base->arguments[1]->loc, "type is ", ast::node_type_to_string(a->base->arguments[1]->node_type))
                            .report();
                    }
                }
            }
            if (auto s = ast::as<ast::SizeOf>(expr)) {
                typing_expr(s->target, false);
                if (!evaluate_sizeof_node(s)) {
                    s->constant_level = ast::ConstantLevel::variable;
                }
            }
            if (auto b = ast::as<ast::SpecifyOrder>(expr)) {
                typing_specify_order(b);
            }
            if (auto b = ast::as<ast::ExplicitError>(expr)) {
                typing_expr(b->base->raw_arguments, false);
                b->expr_type = void_type(b->loc);
                b->constant_level = ast::ConstantLevel::variable;
            }
            if (expr->expr_type) {
                return;  // already typed
            }
            if (try_typing_literal(expr)) {
                typing_object(expr->expr_type);
                return;
            }
            else if (auto s = ast::as<ast::IOOperation>(expr)) {
                typing_io_operation(s);
            }
            else if (try_typing_and_maybe_replace_ident(base_node, expr, on_define)) {
                typing_object(expr->expr_type);
                return;
            }
            else if (auto bin = ast::as<ast::Binary>(expr)) {
                typing_binary_expr(ast::cast_to<ast::Binary>(expr));
            }
            else if (auto if_ = ast::as<ast::If>(expr)) {
                typing_if(if_);
            }
            else if (auto match = ast::as<ast::Match>(expr)) {
                typing_match(match);
            }
            else if (auto cond = ast::as<ast::Cond>(expr)) {
                typing_cond(cond);
            }
            else if (auto paren = ast::as<ast::Paren>(expr)) {
                typing_paren(paren);
            }
            else if (auto unary = ast::as<ast::Unary>(expr)) {
                typing_unary(unary);
            }
            else if (auto call = ast::as<ast::Call>(expr)) {
                typing_call(call, base_node);
            }
            else if (auto selector = ast::as<ast::MemberAccess>(expr)) {
                typing_and_maybe_replace_member_access(selector, base_node);
            }
            else if (auto idx = ast::as<ast::Index>(expr)) {
                typing_index(idx);
            }
            else if (ast::as<ast::Range>(expr)) {
                typing_range(ast::cast_to<ast::Range>(expr));
            }
            else if (auto i = ast::as<ast::Import>(expr)) {
                expr->expr_type = i->import_desc->struct_type;
                typing_object(i->import_desc);
                expr->constant_level = ast::ConstantLevel::immutable_variable;
            }
            else if (auto identity = ast::as<ast::Identity>(expr)) {
                typing_expr(identity->expr);
                identity->expr_type = identity->expr->expr_type;
                identity->constant_level = identity->expr->constant_level;
            }
            else if (auto or_cond = ast::as<ast::OrCond>(expr)) {
                typing_or_cond(or_cond);
            }
            else {
                unsupported(expr);
            }
            typing_object(expr->expr_type);
        }

        void unwrap_reference_type_from_ident(ast::IdentType* s) {
            auto map_base_type = [&](ast::Ident* ident) {
                auto member = ast::as<ast::Member>(ident->base.lock());
                if (auto enum_ = ast::as<ast::Enum>(member)) {
                    s->base = enum_->enum_type;
                }
                else if (auto struct_ = ast::as<ast::Format>(member)) {
                    s->base = struct_->body->struct_type;
                }
                else if (auto state_ = ast::as<ast::State>(member)) {
                    s->base = state_->body->struct_type;
                }
                // TypeParameter: leave s->base unset; phase 1b has no substitution yet
            };
            if (s->ident->usage == ast::IdentUsage::reference_type) {
                auto ident = ast::as<ast::Ident>(s->ident->base.lock());
                assert(ident);
                map_base_type(ident);
            }
            if (s->ident->usage == ast::IdentUsage::reference_member_type) {
                assert(s->import_ref);
                auto ident = s->import_ref->base.lock();
                assert(ident);
                map_base_type(ident.get());
            }
        }

        void typing_ident_type(ast::IdentType* s, bool disable_warning = false) {
            // If the object is an identifier, perform identifier typing
            std::shared_ptr<ast::Ident> candidate;
            if (s->import_ref) {
                typing_member_access(s->import_ref.get());
            }
            else {
                typing_ident(s->ident, disable_warning, &candidate);
            }
            if (s->ident->usage == ast::IdentUsage::maybe_type) {
                warn_type_not_found(s->ident, candidate);
            }
            if (s->ident->usage != ast::IdentUsage::unknown &&
                s->ident->usage != ast::IdentUsage::reference_type &&
                s->ident->usage != ast::IdentUsage::reference_member_type &&
                s->ident->usage != ast::IdentUsage::maybe_type) {
                auto r = error(s->ident->loc, "expect type name but not");
                if (auto b = s->ident->base.lock()) {
                    if (auto member = ast::as<ast::MemberAccess>(b)) {
                        b = member->base.lock();
                    }
                    if (b) {
                        (void)r.error(b->loc, "identifier ", s->ident->ident, " is defined here");
                    }
                }
                r.report();
            }

            unwrap_reference_type_from_ident(s);

            return;
        }

        // A value of a field (`k :u8(value)`) that got no type. resolve_io_operation does not look
        // into the arguments of a field, so input.offset and the like are among them.
        [[noreturn]] void report_untyped_field_value(const std::shared_ptr<ast::Expr>& arg) {
            std::string builtin;
            lexer::Loc loc = arg->loc;
            auto find = [&](auto&& find, const std::shared_ptr<ast::Node>& node) -> void {
                if (!node || !builtin.empty()) {
                    return;
                }
                if (ast::as<ast::MemberAccess>(node)) {
                    builtin = ast::tool::extract_name(node);
                    if (!builtin.empty()) {
                        loc = node->loc;
                        return;
                    }
                }
                ast::traverse(node, [&](auto&& child) {
                    find(find, child);
                });
            };
            find(find, arg);
            if (builtin == "input.offset" || builtin == "input.bit_offset") {
                error(loc, builtin, " cannot be used in a value of a field: decode compares the value after the field and encode before it, so the positions differ; compare it in a statement after the field, like `field == ", builtin, "`").report();
            }
            if (builtin.starts_with("config.")) {
                error(loc, builtin, " cannot be used in a value of a field").report();
            }
            if (!builtin.empty()) {
                error(loc, builtin, " cannot be used in a value of a field; compare it in a statement after the field").report();
            }
            error(loc, "the type of this value of a field is not decided").report();
        }

        void typing_field(ast::Field* field) {
            typing_object(field->field_type);

            if (!field->arguments ||
                field->arguments->collected_arguments.empty() ||
                !field->arguments->arguments.empty() ||
                field->arguments->alignment ||
                field->arguments->sub_byte_length) {
                return;
            }
            auto& args = field->arguments;
            // this function runs each time the traversal reaches the field
            args->assigns.clear();
            args->metadata.clear();
            // input.subrange(length_in_bytes,[offset_in_bytes_of_full_input = input.offset])
            auto set_subrange = [&](ast::tool::ConfigDesc& sub, lexer::Loc loc) {
                if (sub.arguments.size() == 1) {
                    // subrange(length) become subrange(length,input.offset)
                    typing_expr(sub.arguments[0]);
                    args->sub_byte_length = std::move(sub.arguments[0]);
                }
                else if (sub.arguments.size() == 2) {
                    // subrange(offset,length) become subrange(input.offset+offset,input.offset+offset+length)
                    typing_expr(sub.arguments[0]);
                    typing_expr(sub.arguments[1]);
                    args->sub_byte_length = std::move(sub.arguments[0]);
                    args->sub_byte_begin = std::move(sub.arguments[1]);
                }
                else {
                    error(loc, "expect 1 or 2 arguments but got ", nums(sub.arguments.size())).report();
                }
            };
            for (auto a : args->collected_arguments) {
                auto arg = a.lock();
                auto conf = ast::tool::extract_config(arg, ast::tool::ExtractMode::assign);
                if (!conf) {
                    typing_expr(arg);
                    if (auto b = ast::as<ast::Binary>(arg); b && ast::is_assign_op(b->op)) {
                        args->assigns.push_back(ast::cast_to<ast::Binary>(std::move(arg)));
                    }
                    else {
                        args->arguments.push_back(std::move(arg));
                    }
                    continue;
                }
                if (conf->name == "input.align") {
                    typing_expr(conf->arguments[0]);
                    args->alignment = std::move(conf->arguments[0]);
                    ast::tool::marking_builtin(ast::as<ast::Binary>(arg)->left);
                    ast::tool::Evaluator eval;
                    eval.ident_mode = ast::tool::EvalIdentMode::resolve_ident;
                    if (auto val = eval.eval(args->alignment)) {
                        if (val->type() == ast::tool::EResultType::integer) {
                            args->alignment_value = val->get<ast::tool::EResultType::integer>();
                        }
                        else {
                            error(conf->arguments[0]->loc, "expect integer but got ", ast::tool::eval_result_type_str[int(val->type())]).report();
                        }
                    }
                    continue;
                }
                if (conf->name == "input.peek") {
                    typing_expr(conf->arguments[0]);
                    args->peek = std::move(conf->arguments[0]);
                    ast::tool::Evaluator eval;
                    eval.ident_mode = ast::tool::EvalIdentMode::resolve_ident;
                    if (auto val = eval.eval(args->peek)) {
                        if (val->type() == ast::tool::EResultType::integer) {
                            args->peek_value = val->get<ast::tool::EResultType::integer>();
                        }
                        else if (val->type() == ast::tool::EResultType::boolean) {
                            args->peek_value = val->get<ast::tool::EResultType::boolean>() ? 1 : 0;
                        }
                        else {
                            error(conf->arguments[0]->loc, "expect integer or boolean but got ", ast::tool::eval_result_type_str[int(val->type())]).report();
                        }
                    }
                    ast::tool::marking_builtin(ast::as<ast::Binary>(arg)->left);
                    continue;
                }
                if (conf->name == "config.type") {
                    typing_expr(conf->arguments[0]);
                    if (!ast::as<ast::TypeLiteral>(conf->arguments[0])) {
                        error(conf->arguments[0]->loc, "expect type literal but not").error(conf->arguments[0]->loc, "type is ", ast::node_type_to_string(conf->arguments[0]->node_type)).report();
                    }
                    args->type_map = ast::cast_to<ast::TypeLiteral>(conf->arguments[0]);
                    ast::tool::marking_builtin(ast::as<ast::Binary>(arg)->left);
                    continue;
                }
                if (conf->name == "input") {
                    // input = input.map(f[, g]) or input = input.subrange(...).map(f[, g]) (ADR 0068).
                    // The functions are kept as the metadata "input.map" (check_map_function).
                    auto map_call = ast::as<ast::Call>(conf->arguments[0]);
                    auto map_callee = map_call ? ast::as<ast::MemberAccess>(map_call->callee) : nullptr;
                    if (map_callee && map_callee->member->ident == "map") {
                        auto special = ast::as<ast::SpecialLiteral>(map_callee->target);
                        auto before = ast::tool::extract_config(map_callee->target, ast::tool::ExtractMode::call);
                        if (special && special->kind == ast::SpecialLiteralKind::input_) {
                            ast::tool::marking_builtin(map_call->callee);
                        }
                        else if (before && before->name == "input.subrange") {
                            ast::tool::marking_builtin(ast::as<ast::Call>(map_callee->target)->callee);
                            map_callee->member->usage = ast::IdentUsage::reference_builtin_fn;
                            set_subrange(*before, map_callee->target->loc);
                        }
                        else if (before && before->name.starts_with("input.")) {
                            error(map_callee->member->loc, "input.map is not supported after ", before->name, "; it is written as input.map(...) or input.subrange(...).map(...)").report();
                        }
                        else {
                            error(map_callee->member->loc, "input.map is not supported here; it is written as input.map(...) or input.subrange(...).map(...)").report();
                        }
                        if (map_call->arguments.size() != 1 && map_call->arguments.size() != 2) {
                            error(map_call->loc, "input.map takes the function of decode and, for encode, the function of encode, but got ", nums(map_call->arguments.size()), " arguments").report();
                        }
                        auto m = std::make_shared<ast::Metadata>(ast::cast_to<ast::Expr>(arg), "input.map");
                        m->values = map_call->arguments;
                        for (auto& v : m->values) {
                            typing_expr(v);
                            check_map_function(field, v);
                        }
                        args->metadata.push_back(std::move(m));
                        continue;
                    }
                    // input.map(...).subrange(...): what is left after the subrange is not decided (ADR 0068)
                    if (map_callee) {
                        auto inner = ast::tool::extract_config(map_callee->target, ast::tool::ExtractMode::call);
                        if (inner && inner->name == "input.map") {
                            error(map_callee->member->loc, "input.map(...).", map_callee->member->ident, "(...) is not supported yet; the subrange is written before the map: input.subrange(...).map(...)").report();
                        }
                    }
                    // input = expr
                    if (auto source = ast::tool::extract_input_source(arg)) {
                        typing_expr(source);
                        args->sub_byte_expr = std::move(source);
                        continue;
                    }
                    auto conf2 = ast::tool::extract_config(conf->arguments[0], ast::tool::ExtractMode::call);
                    // input.subrange(length_in_bytes,[offset_in_bytes_of_full_input = input.offset])
                    if (conf2->name == "input.subrange") {
                        ast::tool::marking_builtin(ast::as<ast::Call>(conf->arguments[0])->callee);
                        set_subrange(*conf2, conf->arguments[0]->loc);
                        continue;
                    }
                    if (conf2->name.starts_with("input.")) {
                        auto callee = ast::as<ast::MemberAccess>(ast::as<ast::Call>(conf->arguments[0])->callee);
                        error(callee ? callee->member->loc : conf->arguments[0]->loc, "unknown ", conf2->name, " in the argument of a field; a field takes input = input.subrange(...) and input = input.map(...)").report();
                    }
                }
                // input.skip is warned and ignored by the generators
                if (conf->name.starts_with("input.") && conf->name != "input.skip") {
                    auto left = ast::as<ast::MemberAccess>(ast::as<ast::Binary>(arg)->left);
                    auto order = conf->name.starts_with("input.endian") || conf->name.starts_with("input.bit_order")
                                     ? " (the byte order of a field is written as a statement `input.endian = ...` before the field, or in the type such as ub16 and ul16)"
                                     : "";
                    error(left ? left->member->loc : arg->loc, "unknown ", conf->name, " in the argument of a field; a field takes input.align, input.peek and input = ...", order).report();
                }
                auto m = std::make_shared<ast::Metadata>(ast::cast_to<ast::Expr>(arg), std::move(conf->name));
                ast::tool::marking_builtin(ast::as<ast::Binary>(arg)->left);
                m->values = conf->arguments;
                for (auto& v : conf->arguments) {
                    typing_expr(v);
                }
                args->metadata.push_back(std::move(m));
            }

            // analyze fixed mapping type
            if (args->arguments.size() != 0) {
                if (args->arguments.size() != 1) {
                    args->argument_mapping = ast::FieldArgumentMapping::some_candidate;
                }
                auto array_ty = ast::as<ast::ArrayType>(field->field_type);
                for (auto& arg : args->arguments) {
                    auto& typ = arg->expr_type;
                    if (!typ) {
                        report_untyped_field_value(arg);
                    }
                    int_type_fitting(field->field_type, typ);
                    literal_range_fitting(field->field_type, arg);
                    if (array_ty) {
                        literal_range_fitting(array_ty->element_type, arg);
                    }
                    if (comparable_type(field->field_type, typ)) {
                        args->argument_mapping = ast::FieldArgumentMapping(size_t(args->argument_mapping) | size_t(ast::FieldArgumentMapping::direct));
                    }
                    else if (array_ty && (int_type_fitting(array_ty->element_type, typ), comparable_type(array_ty->element_type, typ))) {
                        args->argument_mapping = ast::FieldArgumentMapping(size_t(args->argument_mapping) | size_t(ast::FieldArgumentMapping::repeat));
                    }
                    else if (auto meta = ast::as<ast::TypeLiteral>(arg); meta) {
                        if (args->type_map) {
                            error(meta->loc, "cannot specify type mapping twice").error(args->type_map->loc, "type mapping is specified here").report();
                        }
                        args->type_map = ast::cast_to<ast::TypeLiteral>(arg);
                    }
                    else {
                        auto field_ty = ast::tool::type_to_string(field->field_type);
                        auto arg_ty = ast::tool::type_to_string(typ);
                        if (array_ty) {
                            auto element_ty = ast::tool::type_to_string(array_ty->element_type);
                            error(arg->loc, "cannot decide fixed value argument; expect ", field_ty, " or ", element_ty, " but got ", arg_ty).report();
                        }
                        else {
                            error(arg->loc, "cannot decide fixed value argument; expect ", field_ty, " but got ", arg_ty).report();
                        }
                    }
                }
            }
        }

        void typing_array_type(ast::ArrayType* arr_type) {
            // array like [..]u8 is variable length array, so mark it as variable
            if (ast::is_any_range(arr_type->length)) {
                arr_type->length->constant_level = ast::ConstantLevel::variable;
            }
            evaluate_array_length(arr_type);
            // TODO(on-keyday): future, separate phase of typing to disable warning effectively
            if (arr_type->length && arr_type->length->expr_type) {
                for (auto it = warnings.locations.begin(); it != warnings.locations.end();) {
                    if (arr_type->loc.pos.begin <= it->loc.pos.begin && it->loc.pos.end <= arr_type->end_loc.pos.end) {
                        it = warnings.locations.erase(it);
                    }
                    else {
                        ++it;
                    }
                }
            }
        }

        static bool is_unsigned_int(const std::shared_ptr<ast::Type>& type, size_t bits) {
            auto i = ast::as<ast::IntType>(type);
            return i && !i->is_signed && i->bit_size && *i->bit_size == bits;
        }

        // input = input.map(f, g) (ADR 0068, A): f and g are fn(b :u8, i :u64) -> u8 written before
        // the field. They use only the fields read before it and have no error() (ADR 0057 is not
        // done yet). A format (B) and a function given by the caller (C) are not made yet.
        void check_map_function(ast::Field* field, const std::shared_ptr<ast::Expr>& given) {
            auto array = ast::as<ast::ArrayType>(field->field_type);
            if (!array || !is_unsigned_int(array->element_type, 8)) {
                error(field->field_type->loc, "input.map is for [n]u8 and [..]u8; other types are not supported yet").report();
            }
            if (ast::as<ast::TypeLiteral>(given)) {
                error(given->loc, "input.map of a format is not supported yet; input.map takes a fn(b :u8, i :u64) -> u8").report();
            }
            auto ident = ast::as<ast::Ident>(given) ? ast::cast_to<ast::Ident>(given) : nullptr;
            if (!ident) {
                error(given->loc, "input.map of a value given by the caller is not supported yet; input.map takes the name of a fn(b :u8, i :u64) -> u8").report();
            }
            auto base = ast::tool::lookup_base(ident);
            auto definition = base ? base->first->base.lock() : nullptr;
            if (!definition) {
                error(given->loc, ident->ident, " is not defined before the field; the fn of input.map is written before the field").report();
            }
            auto fn = ast::cast_to<ast::Function>(definition);
            if (!fn) {
                error(given->loc, ident->ident, " given to input.map is not a fn; input.map takes a fn(b :u8, i :u64) -> u8").report();
            }
            if (fn->parameters.size() != 2 || !is_unsigned_int(fn->parameters[0]->field_type, 8) ||
                !is_unsigned_int(fn->parameters[1]->field_type, 64) || !is_unsigned_int(fn->return_type, 8)) {
                error(given->loc, "fn ", ident->ident, " given to input.map is not fn(b :u8, i :u64) -> u8").error(fn->loc, "fn ", ident->ident, " is defined here").report();
            }
            // the fields of the format from this one on
            std::set<const ast::Field*> not_read;
            std::set<std::string_view> not_read_names;
            auto own_struct = field->belong_struct.lock();
            if (own_struct) {
                bool after = false;
                for (auto& f : own_struct->fields) {
                    auto fd = ast::as<ast::Field>(f);
                    after = after || fd == field;
                    if (after && fd) {
                        not_read.insert(fd);
                        if (fd->ident) {
                            not_read_names.insert(fd->ident->ident);
                        }
                    }
                }
            }
            std::set<const ast::Function*> visited{fn.get()};
            std::function<void(const std::shared_ptr<ast::Node>&, const ast::Function&)> walk = [&](const std::shared_ptr<ast::Node>& node, const ast::Function& in) {
                if (!node) {
                    return;
                }
                if (ast::as<ast::ExplicitError>(node)) {
                    error(node->loc, "fn ", in.ident->ident, " given to input.map has error(...); a fn of input.map that can fail is not supported yet").error(field->loc, "the field is here").report();
                }
                if (auto id = ast::as<ast::Ident>(node)) {
                    auto b = ast::tool::lookup_base(ast::cast_to<ast::Ident>(node));
                    auto def = b ? b->first->base.lock() : nullptr;
                    auto f = ast::as<ast::Field>(def);
                    // a field after the fn is not seen from it, and stays without a definition
                    if ((f && not_read.contains(f)) || (!def && not_read_names.contains(id->ident))) {
                        error(node->loc, "fn ", in.ident->ident, " given to input.map uses ", id->ident, ", which is not read before the field; this is not supported yet").error(field->loc, "the field is here").report();
                    }
                    if (auto callee = ast::as<ast::Function>(def); callee && visited.insert(callee).second) {
                        walk(callee->body, *callee);
                    }
                    return;
                }
                ast::traverse(node, [&](auto&& child) { walk(child, in); });
            };
            walk(fn->body, *fn);
        }

        void typing_union_type(ast::UnionType* u) {
            if (u->common_type) {
                return;
            }
            bool is_strict = false;  // none
            for (auto& c : u->candidates) {
                auto f = c->field.lock();
                if (!f) {
                    continue;
                }
                typing_object(f->field_type);
                if (!u->common_type) {
                    if (auto is_union = ast::as<ast::UnionType>(f->field_type)) {
                        u->common_type = is_union->common_type;
                        is_strict = is_union->is_strict_common_type;
                    }
                    else {
                        u->common_type = f->field_type;
                        is_strict = true;
                    }
                }
                else {
                    auto original_common_type = u->common_type;
                    u->common_type = common_type(u->common_type, f->field_type);
                    if (!u->common_type) {
                        is_strict = false;
                        break;
                    }
                    is_strict = is_strict && (original_common_type == u->common_type);
                }
            }
            u->is_strict_common_type = is_strict;
        }

        void typing_metadata(ast::Metadata* m) {
            for (auto& v : m->values) {
                typing_expr(v);
            }
        }

        void typing_object(NodeReplacer ty) {
            // Define a lambda function for recursive traversal and typing
            auto recursive_typing = [&](auto&& f, NodeReplacer ty) -> void {
                auto do_traverse = [&] {
                    // Traverse the object's sub components and apply the recursive function
                    ast::traverse(ty.to_node(), [&](auto& sub_ty) -> void {
                        f(f, sub_ty);
                    });
                };
                auto node = ty.to_node();
                if (auto p = ast::as<ast::Program>(node)) {
                    auto tmp = current_global;
                    current_global = p->global_scope;
                    const auto d = futils::helper::defer([&] {
                        current_global = std::move(tmp);
                    });
                    do_traverse();
                    for (auto& elem : p->elements) {
                        if (auto s = ast::as<ast::SpecifyOrder>(elem); s && s->order_type == ast::OrderType::byte) {
                            if (auto l = p->endian.lock()) {
                                // TODO(on-keyday): global endianness changes multiple times are now allowed on ebm
                                //                  but json2cpp2 does not allow it.
                                //                  for usability, we allow changing global endianness multiple times on ebm
                                warnings
                                    .warning(s->loc, "byte order is specified but endian is already specified. some generator may not support changing global endianness multiple times. in the future, this warnings will be disabled but currently, emit for old generator consideration")
                                    .warning(l->loc, "previous endian is specified here");
                            }
                            p->endian = ast::cast_to<ast::SpecifyOrder>(elem);
                        }
                    }
                    return;
                }
                if (auto s = ast::as<ast::StructType>(node)) {
                    // NOTE(on-keyday): for imported type, we have to typing it prior to use
                    if (auto l = s->base.lock(); l) {
                        if (auto imp = ast::as<ast::Import>(l); imp && !imp->expr_type) {
                            typing_expr(l);
                        }
                    }
                }
                if (auto expr = ast::as<ast::Expr>(node)) {
                    // If the object is an expression, perform expression typing
                    typing_expr(ty);
                    return;
                }
                if (auto s = ast::as<ast::IdentType>(node)) {
                    // If the object is an identifier, perform identifier typing
                    typing_ident_type(s);
                    return;
                }
                if (auto u = ast::as<ast::UnionType>(node)) {
                    typing_union_type(u);
                    return;
                }
                if (auto field = ast::as<ast::Field>(node)) {
                    typing_field(field);
                    return;
                }
                if (auto m = ast::as<ast::Metadata>(node)) {
                    typing_metadata(m);
                    return;
                }
                do_traverse();
                if (auto fmt = ast::as<ast::Format>(node)) {
                    auto& d = fmt->depends;
                    d.erase(std::remove_if(d.begin(), d.end(), [](const std::weak_ptr<ast::IdentType>& w) {
                                auto it = w.lock();
                                if (!it || !it->ident) return false;
                                auto base_ident = ast::as<ast::Ident>(it->ident->base.lock());
                                return base_ident && base_ident->usage == ast::IdentUsage::define_type_parameter;
                            }),
                            d.end());
                }
                if (auto arr_type = ast::as<ast::ArrayType>(node)) {
                    typing_array_type(arr_type);
                }
                if (auto indent_block = ast::as<ast::IndentBlock>(node)) {
                    for (auto& meta : indent_block->metadata) {
                        if (auto m = meta.lock(); m && m->name == "config.type") {
                            if (m->values.size() && ast::as<ast::TypeLiteral>(m->values[0])) {
                                indent_block->struct_type->type_map = ast::cast_to<ast::TypeLiteral>(m->values[0]);
                            }
                        }
                    }
                }
            };
            recursive_typing(recursive_typing, ty);
        }

       public:
        inline result<void> typing(NodeReplacer ty) {
            try {
                typing_object(ty);
            } catch (LocationError& e) {
                warnings.unique();
                return unexpect(e);
            }
            warnings.unique();
            return {};
        }
    };

    result<void> analyze_type(std::shared_ptr<ast::Program>& node, LocationError* warnings) {
        brgen::LocationError ignore;
        if (!warnings) {
            warnings = &ignore;
        }
        return Typing{*warnings}.typing(node);
    }

}  // namespace brgen::middle
