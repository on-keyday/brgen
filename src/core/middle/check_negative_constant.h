/*license*/
#pragma once
#include <core/ast/ast.h>
#include <core/ast/traverse.h>
#include <core/ast/tool/constant.h>
#include <core/common/error.h>
#include <set>

namespace brgen::middle {
    // An unsigned value is never negative. So a negative constant that is compared with one,
    // or stored in one, is a mistake: it is an error, and not converted to 2^n - x.
    // `u8(-2)` is the way to write that. src/core/nast has the same rule (bind/value_check).
    // This runs after analyze_type.
    struct NegativeConstantCheck {
        LocationError errors;

       private:
        static std::shared_ptr<ast::Expr> strip(std::shared_ptr<ast::Expr> expr) {
            for (;;) {
                if (auto paren = ast::as<ast::Paren>(expr)) {
                    expr = paren->expr;
                }
                else if (auto identity = ast::as<ast::Identity>(expr)) {
                    expr = identity->expr;
                }
                else {
                    return expr;
                }
            }
        }

        // the width of an unsigned integer, or std::nullopt
        static std::optional<size_t> unsigned_width(std::shared_ptr<ast::Type> type) {
            while (type) {
                if (auto ident = ast::as<ast::IdentType>(type)) {
                    type = ident->base.lock();
                }
                else if (auto union_type = ast::as<ast::UnionType>(type)) {
                    type = union_type->common_type;
                }
                else {
                    break;
                }
            }
            auto int_type = ast::as<ast::IntType>(type);
            if (!int_type || int_type->is_signed || !int_type->bit_size) {
                return std::nullopt;
            }
            return *int_type->bit_size;
        }

        static std::string text(const std::shared_ptr<ast::Expr>& expr) {
            if (auto ident = ast::as<ast::Ident>(expr)) {
                return ident->ident;
            }
            if (auto access = ast::as<ast::MemberAccess>(expr)) {
                return text(access->target) + "." + access->member->ident;
            }
            if (auto index = ast::as<ast::Index>(expr)) {
                return text(index->expr) + "[...]";
            }
            return "this value";
        }

        // `; write u8(-2) to store 254`
        static std::string advice(__int128 value, size_t width, const char* purpose) {
            const auto cast = concat("; write u", nums(width), "(-", nums(std::uint64_t(-value)), ")");
            if (width == 0 || width > 64) {
                return cast;
            }
            const auto bits = std::uint64_t(value) & (~std::uint64_t(0) >> (64 - width));
            return concat(cast, " to ", purpose, " ", nums(bits));
        }

        static std::optional<__int128> negative_value(const std::shared_ptr<ast::Expr>& expr) {
            auto value = ast::tool::plain_constant(expr);
            return value && *value < 0 ? value : std::nullopt;
        }

        void add(const std::shared_ptr<ast::Expr>& expr, std::string&& message) {
            errors = std::move(errors).error(expr->loc, std::move(message));
        }

        void check_store(const std::shared_ptr<ast::Type>& type, std::shared_ptr<ast::Expr> value, const std::string& target) {
            const auto width = unsigned_width(type);
            if (!width || !value) {
                return;
            }
            value = strip(value);
            if (auto cond = ast::as<ast::Cond>(value)) {
                check_store(type, cond->then, target);
                check_store(type, cond->els, target);
                return;
            }
            if (auto negative = negative_value(value)) {
                add(value, concat("the negative value -", nums(std::uint64_t(-*negative)), " cannot be stored in ", target, " (u", nums(*width), ")",
                                  advice(*negative, *width, "store")));
            }
        }

        void check_compare(const std::shared_ptr<ast::Type>& type, std::shared_ptr<ast::Expr> expected) {
            const auto width = unsigned_width(type);
            if (!width || !expected) {
                return;
            }
            expected = strip(expected);
            if (auto range = ast::as<ast::Range>(expected)) {
                check_compare(type, range->start);
                check_compare(type, range->end);
                return;
            }
            if (auto or_cond = ast::as<ast::OrCond>(expected)) {
                for (auto& cond : or_cond->conds) {
                    check_compare(type, cond);
                }
                return;
            }
            if (auto negative = negative_value(expected)) {
                add(expected, concat("an unsigned value (u", nums(*width), ") cannot be compared with the negative value -", nums(std::uint64_t(-*negative)),
                                     advice(*negative, *width, "compare with")));
            }
        }

        void check_binary(ast::Binary* binary) {
            switch (binary->op) {
                case ast::BinaryOp::equal:
                case ast::BinaryOp::not_equal:
                case ast::BinaryOp::less:
                case ast::BinaryOp::less_or_eq:
                case ast::BinaryOp::grater:
                case ast::BinaryOp::grater_or_eq:
                    // two constants are compared by their values
                    if (!ast::tool::plain_constant(binary->left)) {
                        check_compare(binary->left->expr_type, binary->right);
                    }
                    if (!ast::tool::plain_constant(binary->right)) {
                        check_compare(binary->right->expr_type, binary->left);
                    }
                    break;
                case ast::BinaryOp::assign:
                    check_store(binary->left->expr_type, binary->right, text(binary->left));
                    break;
                default:
                    break;
            }
        }

        void check_call(ast::Call* call) {
            auto callee = strip(call->callee);
            std::shared_ptr<ast::Ident> name;
            if (ast::as<ast::Ident>(callee)) {
                name = ast::cast_to<ast::Ident>(callee);
            }
            else if (auto access = ast::as<ast::MemberAccess>(callee)) {
                name = access->member;
            }
            auto base = ast::tool::lookup_base(name);
            auto fn = base ? ast::as<ast::Function>(base->first->base.lock()) : nullptr;
            if (!fn) {
                return;
            }
            for (size_t i = 0; i < fn->parameters.size() && i < call->arguments.size(); i++) {
                auto& param = fn->parameters[i];
                check_store(param->field_type, call->arguments[i],
                            concat("argument ", param->ident ? param->ident->ident : nums(i + 1), " of fn ", fn->ident->ident));
            }
        }

        void check_field(ast::Field* field) {
            if (!field->arguments) {
                return;
            }
            auto type = field->field_type;
            while (auto array = ast::as<ast::ArrayType>(type)) {
                type = array->element_type;
            }
            for (auto& arg : field->arguments->arguments) {
                check_compare(type, arg);
            }
        }

        std::set<const ast::Node*> visited;  // a node can be reached from more than one place

       public:
        void visit(const std::shared_ptr<ast::Node>& n) {
            if (!n || !visited.insert(n.get()).second) {
                return;
            }
            if (auto binary = ast::as<ast::Binary>(n)) {
                check_binary(binary);
            }
            else if (auto call = ast::as<ast::Call>(n)) {
                check_call(call);
            }
            else if (auto field = ast::as<ast::Field>(n)) {
                check_field(field);
            }
            else if (auto match = ast::as<ast::Match>(n); match && match->cond) {
                for (auto& branch : match->branch) {
                    check_compare(match->cond->expr_type, branch->cond);
                }
            }
            else if (auto ret = ast::as<ast::Return>(n); ret && ret->expr) {
                if (auto fn = ret->related_function.lock()) {
                    check_store(fn->return_type, ret->expr, concat("the return value of fn ", fn->ident->ident));
                }
            }
            ast::traverse(n, [&](auto&& child) {
                visit(child);
            });
        }
    };

    inline result<void> check_negative_constant(const std::shared_ptr<ast::Node>& node) {
        NegativeConstantCheck check;
        check.visit(node);
        if (!check.errors.locations.empty()) {
            return unexpect(std::move(check.errors));
        }
        return {};
    }
}  // namespace brgen::middle
