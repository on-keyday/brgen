#include "../converter.hpp"
#include "../guard_message.hpp"
#include <core/ast/tool/extract_config.h>
#include <ranges>
#include <core/ast/tool/constant.h>
#include <core/ast/tool/eval.h>
#include <core/ast/tool/ident.h>
#include <core/ast/tool/source_text.h>
#include "core/ast/node/ast_enum.h"
#include "core/ast/node/base.h"
#include "core/ast/node/literal.h"
#include "core/ast/node/statement.h"
#include "core/ast/node/type.h"
#include "ebm/extended_binary_module.hpp"
#include "ebmgen/common.hpp"
#include "ebmgen/converter.hpp"
#include "float.hpp"
#include "helper.hpp"
#include <fnet/util/base64.h>
#include <core/ast/traverse.h>
#include <functional>
#include <memory>
#include <type_traits>

namespace ebmgen {
    bool is_reassignment(ast::BinaryOp op) {
        return op == ast::BinaryOp::assign ||
               (op != ast::BinaryOp::define_assign && op != ast::BinaryOp::const_assign && op != ast::BinaryOp::comma &&
                ast::BinaryOp::define_assign <= op && op <= ast::BinaryOp::append_assign);
    }

    namespace {
        // Whether `define` is a variable local to a format (as opposed to a
        // program-level constant, which every function can refer to).
        bool is_format_local(const std::shared_ptr<ast::Binary>& define) {
            auto left = ast::as<ast::Ident>(define->left);
            if (!left || !left->scope) {
                return false;
            }
            for (auto scope = left->scope; scope; scope = scope->prev.lock()) {
                if (ast::as<ast::Format>(scope->owner.lock())) {
                    return true;
                }
            }
            return false;
        }

        // Whether the variable defined by `define` (`name := ...`) is assigned again
        // anywhere in the format (or, failing to find it, the program) it lives in.
        bool is_assigned_after_definition(const std::shared_ptr<ast::Binary>& define) {
            auto left = ast::as<ast::Ident>(define->left);
            if (!left || !left->scope) {
                return true;  // cannot tell; treat as assigned
            }
            std::shared_ptr<ast::Node> root;
            for (auto scope = left->scope; scope; scope = scope->prev.lock()) {
                auto owner = scope->owner.lock();
                if (!owner) {
                    continue;
                }
                root = owner;
                if (ast::as<ast::Format>(owner)) {
                    break;
                }
            }
            if (!root) {
                return true;
            }
            bool found = false;
            std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& node) {
                if (!node || found) {
                    return;
                }
                if (auto bin = ast::as<ast::Binary>(node); bin && bin != define.get() && is_reassignment(bin->op)) {
                    if (ast::as<ast::Ident>(bin->left)) {
                        auto base = ast::tool::lookup_base(ast::cast_to<ast::Ident>(bin->left));
                        if (base && base->first->base.lock() == define) {
                            found = true;
                            return;
                        }
                    }
                }
                ast::traverse(node, walk);
            };
            walk(root);
            return found;
        }

        // A property getter/setter runs outside encode/decode, so a local variable
        // read by a union field's condition can only be replaced by its initializer
        // when that initializer reads nothing but fields and constants.
        // Returns the reason it cannot, or nullopt.
        std::optional<std::string> local_not_replaceable(const std::shared_ptr<ast::Binary>& define, std::vector<const ast::Binary*>& visiting);

        std::optional<std::string> initializer_not_replaceable(const std::shared_ptr<ast::Expr>& expr, std::vector<const ast::Binary*>& visiting) {
            if (!expr) {
                return std::nullopt;
            }
            if (ast::as<ast::IntLiteral>(expr) || ast::as<ast::BoolLiteral>(expr) || ast::as<ast::CharLiteral>(expr) || ast::as<ast::StrLiteral>(expr) || ast::as<ast::TypeLiteral>(expr)) {
                return std::nullopt;
            }
            if (auto ident = ast::as<ast::Ident>(expr)) {
                auto base = ast::tool::lookup_base(ast::cast_to<ast::Ident>(expr));
                if (!base) {
                    return std::format("{} is not resolved", ident->ident);
                }
                auto base_node = base->first->base.lock();
                if (auto field = ast::as<ast::Field>(base_node)) {
                    if (field->is_state_variable) {
                        return std::format("it reads state variable {}", ident->ident);
                    }
                    return std::nullopt;
                }
                if (ast::as<ast::EnumMember>(base_node) || ast::as<ast::Enum>(base_node)) {
                    return std::nullopt;
                }
                if (ast::as<ast::Binary>(base_node)) {
                    if (auto reason = local_not_replaceable(ast::cast_to<ast::Binary>(base_node), visiting)) {
                        return std::format("it reads variable {}, and {}", ident->ident, *reason);
                    }
                    return std::nullopt;
                }
                return std::format("it reads {}, which is not a field or a constant", ident->ident);
            }
            if (auto access = ast::as<ast::MemberAccess>(expr)) {
                return initializer_not_replaceable(access->target, visiting);
            }
            if (auto bin = ast::as<ast::Binary>(expr)) {
                if (is_reassignment(bin->op) || bin->op == ast::BinaryOp::define_assign || bin->op == ast::BinaryOp::const_assign) {
                    return "it contains an assignment";
                }
                if (auto r = initializer_not_replaceable(bin->left, visiting)) {
                    return r;
                }
                return initializer_not_replaceable(bin->right, visiting);
            }
            if (auto un = ast::as<ast::Unary>(expr)) {
                return initializer_not_replaceable(un->expr, visiting);
            }
            if (auto paren = ast::as<ast::Paren>(expr)) {
                return initializer_not_replaceable(paren->expr, visiting);
            }
            if (auto identity = ast::as<ast::Identity>(expr)) {
                return initializer_not_replaceable(identity->expr, visiting);
            }
            if (auto cond = ast::as<ast::Cond>(expr)) {
                for (auto& e : {cond->cond, cond->then, cond->els}) {
                    if (auto r = initializer_not_replaceable(e, visiting)) {
                        return r;
                    }
                }
                return std::nullopt;
            }
            if (auto index = ast::as<ast::Index>(expr)) {
                if (auto r = initializer_not_replaceable(index->expr, visiting)) {
                    return r;
                }
                return initializer_not_replaceable(index->index, visiting);
            }
            if (auto cast = ast::as<ast::Cast>(expr)) {
                for (auto& arg : cast->arguments) {
                    if (auto r = initializer_not_replaceable(arg, visiting)) {
                        return r;
                    }
                }
                return std::nullopt;
            }
            if (auto cast = ast::as<ast::BitCast>(expr)) {
                return initializer_not_replaceable(cast->target, visiting);
            }
            if (auto avail = ast::as<ast::Available>(expr)) {
                return initializer_not_replaceable(avail->target, visiting);
            }
            if (ast::as<ast::IOOperation>(expr)) {
                return "it uses input/output, which exists only while encoding/decoding";
            }
            if (ast::as<ast::Call>(expr)) {
                return "it calls a function";
            }
            return std::format("it contains {}, which is not supported there", ast::node_type_to_string(expr->node_type));
        }

        std::optional<std::string> local_not_replaceable(const std::shared_ptr<ast::Binary>& define, std::vector<const ast::Binary*>& visiting) {
            if (std::find(visiting.begin(), visiting.end(), define.get()) != visiting.end()) {
                return "its definition refers to itself";
            }
            if (define->op == ast::BinaryOp::define_assign && is_assigned_after_definition(define)) {
                return "it is assigned again after its definition";
            }
            visiting.push_back(define.get());
            auto reason = initializer_not_replaceable(define->right, visiting);
            visiting.pop_back();
            return reason;
        }
    }  // namespace

    expected<ebm::BinaryOp> convert_assignment_binary_op(ast::BinaryOp op) {
        switch (op) {
            case ast::BinaryOp::add_assign:
                return ebm::BinaryOp::add;
            case ast::BinaryOp::sub_assign:
                return ebm::BinaryOp::sub;
            case ast::BinaryOp::mul_assign:
                return ebm::BinaryOp::mul;
            case ast::BinaryOp::div_assign:
                return ebm::BinaryOp::div;
            case ast::BinaryOp::mod_assign:
                return ebm::BinaryOp::mod;
            case ast::BinaryOp::bit_and_assign:
                return ebm::BinaryOp::bit_and;
            case ast::BinaryOp::bit_or_assign:
                return ebm::BinaryOp::bit_or;
            case ast::BinaryOp::bit_xor_assign:
                return ebm::BinaryOp::bit_xor;
            case ast::BinaryOp::left_logical_shift_assign:
                return ebm::BinaryOp::left_shift;
            case ast::BinaryOp::right_logical_shift_assign:
                return ebm::BinaryOp::right_shift;
            default:
                return unexpect_error("Unsupported binary operator: {}", to_string(op));
        }
    }

    expected<ebm::BinaryOp> convert_binary_op(ast::BinaryOp op) {
        switch (op) {
            case ast::BinaryOp::add:
                return ebm::BinaryOp::add;
            case ast::BinaryOp::sub:
                return ebm::BinaryOp::sub;
            case ast::BinaryOp::mul:
                return ebm::BinaryOp::mul;
            case ast::BinaryOp::div:
                return ebm::BinaryOp::div;
            case ast::BinaryOp::mod:
                return ebm::BinaryOp::mod;
            case ast::BinaryOp::equal:
                return ebm::BinaryOp::equal;
            case ast::BinaryOp::not_equal:
                return ebm::BinaryOp::not_equal;
            case ast::BinaryOp::less:
                return ebm::BinaryOp::less;
            case ast::BinaryOp::less_or_eq:
                return ebm::BinaryOp::less_or_eq;
            case ast::BinaryOp::grater:  // typo but keep for backward compatibility
                return ebm::BinaryOp::greater;
            case ast::BinaryOp::grater_or_eq:
                return ebm::BinaryOp::greater_or_eq;
            case ast::BinaryOp::logical_and:
                return ebm::BinaryOp::logical_and;
            case ast::BinaryOp::logical_or:
                return ebm::BinaryOp::logical_or;
            case ast::BinaryOp::left_logical_shift:
                return ebm::BinaryOp::left_shift;
            case ast::BinaryOp::right_logical_shift:
                return ebm::BinaryOp::right_shift;
            case ast::BinaryOp::bit_and:
                return ebm::BinaryOp::bit_and;
            case ast::BinaryOp::bit_or:
                return ebm::BinaryOp::bit_or;
            case ast::BinaryOp::bit_xor:
                return ebm::BinaryOp::bit_xor;
            default:
                return convert_assignment_binary_op(op);
        }
    }

    expected<ebm::BinaryOpKind> decide_binary_op_kind(ebm::BinaryOp op) {
        switch (op) {
            case ebm::BinaryOp::add:
            case ebm::BinaryOp::sub:
            case ebm::BinaryOp::mul:
            case ebm::BinaryOp::div:
            case ebm::BinaryOp::mod:
                return ebm::BinaryOpKind::ARITHMETIC;
            case ebm::BinaryOp::equal:
            case ebm::BinaryOp::not_equal:
            case ebm::BinaryOp::less:
            case ebm::BinaryOp::less_or_eq:
            case ebm::BinaryOp::greater:
            case ebm::BinaryOp::greater_or_eq:
                return ebm::BinaryOpKind::COMPARISON;
            case ebm::BinaryOp::logical_and:
            case ebm::BinaryOp::logical_or:
                return ebm::BinaryOpKind::LOGICAL;
            case ebm::BinaryOp::left_shift:
            case ebm::BinaryOp::right_shift:
            case ebm::BinaryOp::bit_and:
            case ebm::BinaryOp::bit_or:
            case ebm::BinaryOp::bit_xor:
                return ebm::BinaryOpKind::BITWISE;
            default:
                return unexpect_error("Unsupported binary operator");
        }
    }

    expected<ebm::UnaryOp> convert_unary_op(ast::UnaryOp op, const std::shared_ptr<ast::Type>& type) {
        switch (op) {
            case ast::UnaryOp::not_:
                if (ast::as<ast::BoolType>(type)) {
                    return ebm::UnaryOp::logical_not;
                }
                return ebm::UnaryOp::bit_not;
            case ast::UnaryOp::minus_sign:
                return ebm::UnaryOp::minus_sign;
            default:
                return unexpect_error("Unsupported unary operator");
        }
    }

    // A member of a union that is a number in all arms, as a value of the type that all of them fit
    // in. A cast to a narrower type is then one between two integers, which cuts the upper bits.
    expected<std::pair<ebm::ExpressionRef, ebm::TypeRef>> cast_to_common_type(ConverterContext& ctx, ebm::ExpressionRef expr, ebm::TypeRef type) {
        MAYBE(type_body, ctx.repository().get_type(type));
        auto desc = type_body.body.variant_desc();
        if (!desc || is_nil(desc->common_type)) {
            return std::pair{expr, type};
        }
        const auto common = desc->common_type;
        EBM_CAST(casted, common, type, expr);
        return std::pair{casted, common};
    }

    expected<ebm::CastType> TypeConverter::get_cast_type(ebm::TypeRef dest_ref, ebm::TypeRef src_ref) {
        auto dest = ctx.repository().get_type(dest_ref);
        auto src = ctx.repository().get_type(src_ref);

        if (!dest || !src) {
            return unexpect_error("Invalid type reference for cast");
        }

        if (dest->body.kind == ebm::TypeKind::INT || dest->body.kind == ebm::TypeKind::UINT) {
            if (src->body.kind == ebm::TypeKind::ENUM) {
                return ebm::CastType::ENUM_TO_INT;
            }
            if (src->body.kind == ebm::TypeKind::FLOAT) {
                return ebm::CastType::FLOAT_TO_INT;
            }
            if (src->body.kind == ebm::TypeKind::BOOL) {
                return ebm::CastType::BOOL_TO_INT;
            }
            if (src->body.kind == ebm::TypeKind::USIZE) {
                return ebm::CastType::USIZE_TO_INT;
            }
            // Handle int/uint size and signedness conversions
            if ((src->body.kind == ebm::TypeKind::INT || src->body.kind == ebm::TypeKind::UINT) && dest->body.size() && src->body.size()) {
                auto dest_size = dest->body.size()->value();
                auto src_size = src->body.size()->value();
                if (dest_size < src_size) {
                    return ebm::CastType::LARGE_INT_TO_SMALL_INT;
                }
                if (dest_size > src_size) {
                    return ebm::CastType::SMALL_INT_TO_LARGE_INT;
                }
                // Check signedness conversion
                if (dest->body.kind == ebm::TypeKind::UINT && src->body.kind == ebm::TypeKind::INT) {
                    return ebm::CastType::SIGNED_TO_UNSIGNED;
                }
                if (dest->body.kind == ebm::TypeKind::INT && src->body.kind == ebm::TypeKind::UINT) {
                    return ebm::CastType::UNSIGNED_TO_SIGNED;
                }
            }
        }
        else if (dest->body.kind == ebm::TypeKind::ENUM) {
            if (src->body.kind == ebm::TypeKind::INT || src->body.kind == ebm::TypeKind::UINT) {
                return ebm::CastType::INT_TO_ENUM;
            }
        }
        else if (dest->body.kind == ebm::TypeKind::FLOAT) {
            if (src->body.kind == ebm::TypeKind::INT || src->body.kind == ebm::TypeKind::UINT || src->body.kind == ebm::TypeKind::USIZE) {
                return ebm::CastType::INT_TO_FLOAT;
            }
            if (src->body.kind == ebm::TypeKind::FLOAT) {
                return ebm::CastType::FLOAT_TO_FLOAT;
            }
        }
        else if (dest->body.kind == ebm::TypeKind::BOOL) {
            if (src->body.kind == ebm::TypeKind::INT || src->body.kind == ebm::TypeKind::UINT) {
                return ebm::CastType::INT_TO_BOOL;
            }
        }
        else if (dest->body.kind == ebm::TypeKind::USIZE) {
            if (src->body.kind == ebm::TypeKind::INT || src->body.kind == ebm::TypeKind::UINT) {
                return ebm::CastType::INT_TO_USIZE;
            }
        }
        // STRUCT → int-like: defer to a same-format converter method (e.g. Uint32::u32()).
        // The actual call expression is filled in by the add_cast_func transform.
        // An enum is converted from the integer that such a method gives.
        if ((dest->body.kind == ebm::TypeKind::INT ||
             dest->body.kind == ebm::TypeKind::UINT ||
             dest->body.kind == ebm::TypeKind::USIZE ||
             dest->body.kind == ebm::TypeKind::ENUM) &&
            src->body.kind == ebm::TypeKind::STRUCT) {
            if (auto src_id = src->body.id()) {
                if (auto stmt = ctx.repository().get_statement(src_id->id)) {
                    if (auto struct_decl = stmt->body.struct_decl()) {
                        if (auto methods = struct_decl->methods()) {
                            for (auto& m : methods->container) {
                                auto decl = ctx.repository().get_statement(m);
                                if (!decl) continue;
                                auto func_decl = decl->body.func_decl();
                                if (!func_decl) continue;
                                if (func_decl->kind != ebm::FunctionKind::CAST) continue;
                                if (get_id(func_decl->return_type) == get_id(dest_ref)) {
                                    return ebm::CastType::FUNCTION_CAST;
                                }
                                if (auto ret_type = ctx.repository().get_type(func_decl->return_type)) {
                                    if (ret_type->body.kind == ebm::TypeKind::INT ||
                                        ret_type->body.kind == ebm::TypeKind::UINT ||
                                        ret_type->body.kind == ebm::TypeKind::USIZE) {
                                        return ebm::CastType::FUNCTION_CAST;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        // TODO: Add more complex type conversions (ARRAY, VECTOR, RECURSIVE_STRUCT)

        return ebm::CastType::OTHER;
    }

    template <class T>
    concept has_convert_expr_impl = requires(T t) {
        { convert_expr_impl(std::declval<std::shared_ptr<T>>(), std::declval<ebm::ExpressionBody&>()) } -> std::same_as<expected<void>>;
    };

    // ---- guards (see Guard in converter.hpp)

    std::shared_ptr<ast::Expr> strip_paren(std::shared_ptr<ast::Expr> e) {
        while (e) {
            if (auto p = ast::as<ast::Paren>(e)) {
                e = p->expr;
            }
            else if (auto i = ast::as<ast::Identity>(e)) {
                e = i->expr;
            }
            else {
                break;
            }
        }
        return e;
    }

    static std::shared_ptr<ast::Ident> defining_ident(const std::shared_ptr<ast::Ident>& i) {
        auto base = ast::tool::lookup_base(i);
        return base ? base->first : nullptr;
    }

    // the same value: the same names, members and literals; anything else is taken as different
    static bool same_ast(std::shared_ptr<ast::Expr> a, std::shared_ptr<ast::Expr> b) {
        a = strip_paren(a);
        b = strip_paren(b);
        if (!a || !b || a->node_type != b->node_type) {
            return false;
        }
        if (auto x = ast::as<ast::Ident>(a)) {
            auto y = ast::as<ast::Ident>(b);
            auto dx = defining_ident(ast::cast_to<ast::Ident>(a));
            return dx && dx == defining_ident(ast::cast_to<ast::Ident>(b)) && x->ident == y->ident;
        }
        if (auto x = ast::as<ast::MemberAccess>(a)) {
            auto y = ast::as<ast::MemberAccess>(b);
            return x->member && y->member && x->member->ident == y->member->ident && same_ast(x->target, y->target);
        }
        if (auto x = ast::as<ast::IntLiteral>(a)) {
            return x->value == ast::as<ast::IntLiteral>(b)->value;
        }
        if (auto x = ast::as<ast::Index>(a)) {
            auto y = ast::as<ast::Index>(b);
            return same_ast(x->expr, y->expr) && same_ast(x->index, y->index);
        }
        if (auto x = ast::as<ast::Binary>(a)) {
            auto y = ast::as<ast::Binary>(b);
            return x->op == y->op && same_ast(x->left, y->left) && same_ast(x->right, y->right);
        }
        return false;
    }

    static bool is_length_of(const std::shared_ptr<ast::Expr>& e, const std::shared_ptr<ast::Expr>& base) {
        auto m = ast::as<ast::MemberAccess>(strip_paren(e));
        return m && m->member && m->member->ident == "length" && same_ast(m->target, base);
    }

    // an index that the comparison the user wrote sees as it is: an integer literal, or an
    // unsigned integer of up to 64 bits. A comparison of a u64 with a length is done in u64
    // (get_common_type), so `i >= a.length || a[i]` keeps a big u64 out in every target.
    // A signed index is not: a negative one passes `i < a.length`.
    static bool is_unsigned_index(const std::shared_ptr<ast::Expr>& index) {
        if (auto lit = ast::as<ast::IntLiteral>(strip_paren(index))) {
            return lit->parse_as<std::uint64_t>().has_value();
        }
        auto int_type = ast::as<ast::IntType>(index->expr_type);
        return int_type && !int_type->is_signed && int_type->bit_size && *int_type->bit_size <= 64;
    }

    static bool is_zero_literal(const std::shared_ptr<ast::Expr>& e) {
        auto lit = ast::as<ast::IntLiteral>(strip_paren(e));
        return lit && lit->parse_as<std::uint64_t>() == std::uint64_t(0);
    }

    // `d <op> 0` or `0 <op> d`
    static bool compares_with_zero(const ast::Binary* b, ast::BinaryOp op, const std::shared_ptr<ast::Expr>& d) {
        return b->op == op && ((same_ast(b->left, d) && is_zero_literal(b->right)) || (is_zero_literal(b->left) && same_ast(b->right, d)));
    }

    // whether `cond` being true makes the guard true (`available(x) && ..`, `i < a.length && ..`, `d != 0 && ..`)
    static bool implies_guard(std::shared_ptr<ast::Expr> cond, const Guard& g) {
        cond = strip_paren(cond);
        if (auto b = ast::as<ast::Binary>(cond)) {
            if (b->op == ast::BinaryOp::logical_and) {
                return implies_guard(b->left, g) || implies_guard(b->right, g);
            }
            if (g.divisor) {
                return compares_with_zero(b, ast::BinaryOp::not_equal, g.divisor);
            }
            if (g.index && b->op == ast::BinaryOp::less) {
                // a signed index also needs 0 <= index, which this does not say
                return is_unsigned_index(g.index) && same_ast(b->left, g.index) && is_length_of(b->right, g.index_base);
            }
            if (g.index && b->op == ast::BinaryOp::grater) {
                return is_unsigned_index(g.index) && same_ast(b->right, g.index) && is_length_of(b->left, g.index_base);
            }
            return false;
        }
        if (auto a = ast::as<ast::Available>(cond); a && g.available_target) {
            return same_ast(a->target, g.available_target);
        }
        return false;
    }

    // whether `cond` being false makes the guard true (`!available(x) || ..`)
    static bool implies_guard_when_false(std::shared_ptr<ast::Expr> cond, const Guard& g) {
        cond = strip_paren(cond);
        if (auto u = ast::as<ast::Unary>(cond); u && u->op == ast::UnaryOp::not_) {
            return implies_guard(u->expr, g);
        }
        if (auto b = ast::as<ast::Binary>(cond); b && b->op == ast::BinaryOp::logical_or) {
            return implies_guard_when_false(b->left, g) || implies_guard_when_false(b->right, g);
        }
        // `d == 0 || n / d`
        if (auto b = ast::as<ast::Binary>(cond); b && g.divisor) {
            return compares_with_zero(b, ast::BinaryOp::equal, g.divisor);
        }
        // `i >= a.length || a[i]`: false is `i < a.length`
        if (auto b = ast::as<ast::Binary>(cond); b && g.index && b->op == ast::BinaryOp::grater_or_eq) {
            return is_unsigned_index(g.index) && same_ast(b->left, g.index) && is_length_of(b->right, g.index_base);
        }
        return false;
    }

    // whether evaluating `e` again could read the stream (input.get(), peek, ...), also in the
    // body of a function that it calls
    static bool may_read_stream(const std::shared_ptr<ast::Node>& n, std::unordered_set<const ast::Node*>& seen) {
        if (!n || !seen.insert(n.get()).second) {
            return false;
        }
        if (ast::as<ast::IOOperation>(n)) {
            return true;
        }
        if (ast::as<ast::Type>(n)) {
            return false;
        }
        if (auto call = ast::as<ast::Call>(n)) {
            std::shared_ptr<ast::Ident> callee;
            if (auto i = ast::as<ast::Ident>(call->callee)) {
                callee = ast::cast_to<ast::Ident>(call->callee);
            }
            else if (auto m = ast::as<ast::MemberAccess>(call->callee)) {
                callee = m->member;
            }
            if (callee) {
                auto def = defining_ident(callee);
                if (auto fn = def ? ast::as<ast::Function>(def->base.lock()) : nullptr) {
                    if (may_read_stream(fn->body, seen)) {
                        return true;
                    }
                }
                else if (!def) {
                    // cannot tell what is called
                    return true;
                }
            }
        }
        bool found = false;
        ast::traverse(n, [&](auto&& child) {
            if (!found && may_read_stream(child, seen)) {
                found = true;
            }
        });
        return found;
    }

    bool may_read_stream(const std::shared_ptr<ast::Expr>& e) {
        std::unordered_set<const ast::Node*> seen;
        return may_read_stream(ast::cast_to<ast::Node>(e), seen);
    }

    // Whether evaluating the expression twice is not the same as evaluating it once: it reads the
    // stream, or calls a function that assigns to a field.
    static bool may_change_field(const std::shared_ptr<ast::Node>& n, std::unordered_set<const ast::Node*>& seen) {
        if (!n || ast::as<ast::Type>(n) || !seen.insert(n.get()).second) {
            return false;
        }
        if (auto b = ast::as<ast::Binary>(n); b && is_reassignment(b->op)) {
            auto target = strip_paren(b->left);
            while (auto index = ast::as<ast::Index>(target)) {
                target = strip_paren(index->expr);
            }
            auto ident = ast::as<ast::Ident>(target) ? defining_ident(ast::cast_to<ast::Ident>(target)) : nullptr;
            if (!ident || !ast::as<ast::Binary>(ident->base.lock())) {
                return true;  // not a variable of the function
            }
        }
        if (auto call = ast::as<ast::Call>(n)) {
            std::shared_ptr<ast::Ident> callee;
            if (ast::as<ast::Ident>(call->callee)) {
                callee = ast::cast_to<ast::Ident>(call->callee);
            }
            else if (auto m = ast::as<ast::MemberAccess>(call->callee)) {
                callee = m->member;
            }
            auto def = callee ? defining_ident(callee) : nullptr;
            if (auto fn = def ? ast::as<ast::Function>(def->base.lock()) : nullptr; fn && may_change_field(fn->body, seen)) {
                return true;
            }
        }
        bool found = false;
        ast::traverse(n, [&](auto&& child) {
            if (!found && may_change_field(child, seen)) {
                found = true;
            }
        });
        return found;
    }

    static bool may_have_effect(const std::shared_ptr<ast::Expr>& e) {
        std::unordered_set<const ast::Node*> seen;
        return may_read_stream(e) || may_change_field(ast::cast_to<ast::Node>(e), seen);
    }

    // `operand` is evaluated only when `cond` is `when`: its guards hold only then.
    // `cond` becomes a variable if a part of `operand` is moved in front of the statement.
    expected<ebm::ExpressionRef> convert_conditional_operand(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& cond_ast, ebm::ExpressionRef& cond,
                                                             const std::shared_ptr<ast::Expr>& operand, bool when) {
        GuardScope scope;
        scope.hoist_all = ctx.state().should_hoist_all();
        ebm::ExpressionRef converted;
        {
            const auto _scope = ctx.state().enter_guard_scope(ctx.state().can_add_guard() ? &scope : nullptr);
            EBMA_CONVERT_EXPRESSION(c, operand);
            converted = c;
        }
        EBMU_BOOL_TYPE(bool_type);
        if (std::ranges::any_of(scope.guards, [](auto& g) { return g.is_hoisted(); })) {
            MAYBE(cond_value, hoist_value(ctx, cond));
            cond = cond_value;
            for (auto& g : scope.guards) {
                if (!is_nil(g.declaration)) {
                    ctx.state().hoist(g.declaration, {});  // the operand refers to it
                    g.declaration = {};
                }
            }
            std::erase_if(scope.guards, [](auto& g) { return !g.is_hoisted() && is_nil(g.cond) && is_nil(g.case_check); });
            ebm::ExpressionRef enter = cond;
            if (!when) {
                EBM_UNARY_OP(not_cond, ebm::UnaryOp::logical_not, bool_type, cond);
                enter = not_cond;
            }
            ebm::Block block;
            MAYBE_VOID(ok, append_guard_checks(ctx, scope, block));
            EBM_BLOCK(block_ref, std::move(block));
            EBM_IF_STATEMENT(evaluate, enter, block_ref, {});
            ctx.state().hoist({}, evaluate);
            return converted;
        }
        for (auto& g : scope.guards) {
            auto copy = g;
            if (is_nil(g.cond) || (when ? implies_guard(cond_ast, g) : implies_guard_when_false(cond_ast, g))) {
                if (is_nil(g.case_check)) {
                    continue;
                }
                copy.cond = {};
            }
            ebm::ExpressionRef enter = cond, skip = cond;
            if (when ? !is_nil(copy.cond) : !is_nil(g.case_check)) {
                EBM_UNARY_OP(not_cond, ebm::UnaryOp::logical_not, bool_type, cond);
                (when ? skip : enter) = not_cond;
            }
            if (!is_nil(copy.cond)) {
                EBM_BINARY_OP(implied, ebm::BinaryOp::logical_or, bool_type, skip, g.cond);
                copy.cond = implied;
            }
            if (!is_nil(g.case_check)) {
                ebm::Block only;
                append(only, g.case_check);
                EBM_BLOCK(only_ref, std::move(only));
                EBM_IF_STATEMENT(evaluated, enter, only_ref, {});
                copy.case_check = evaluated;
            }
            ctx.state().add_guard(std::move(copy));
        }
        return converted;
    }

    // `ref`, a path from the object itself, as the same path from `base`
    static expected<ebm::ExpressionRef> rebase_self(ConverterContext& ctx, ebm::ExpressionRef ref, ebm::ExpressionRef base) {
        MAYBE(expr, ctx.repository().get_expression(ref));
        if (expr.body.kind == ebm::ExpressionKind::SELF) {
            return base;
        }
        if (expr.body.kind != ebm::ExpressionKind::MEMBER_ACCESS) {
            return unexpect_error("the path of a union is not made of member accesses: {}", to_string(expr.body.kind));
        }
        auto body = expr.body;  // copy: adding objects may relocate the repository
        MAYBE(rebased, rebase_self(ctx, *body.base(), base));
        body.base(rebased);
        EBMA_ADD_EXPR(rebased_ref, std::move(body));
        return rebased_ref;
    }

    // The checks that the union with the member `node` holds the case that its condition chooses:
    // the getter of the member gives no value if it holds another one (the condition was changed
    // after the value was set). `base` is the object, nil for the format itself. Null if no case needs a check.
    static expected<ebm::StatementRef> union_case_check(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& node, ebm::ExpressionRef base) {
        EBMU_BOOL_TYPE(bool_type);
        const auto func = ctx.state().get_current_function_id();
        std::function<expected<ebm::StatementRef>(const std::shared_ptr<ast::UnionType>&)> lower = [&](const std::shared_ptr<ast::UnionType>& typ) -> expected<ebm::StatementRef> {
            ebm::ExpressionRef base_cond;
            if (auto b = typ->cond.lock()) {
                EBMA_CONVERT_EXPRESSION(cond, b);
                base_cond = cond;
            }
            struct Case {
                ebm::ExpressionRef cond;
                ebm::StatementRef check;  // null: nothing to check
            };
            std::vector<Case> cases;
            for (auto& c : typ->candidates) {
                EBMA_CONVERT_EXPRESSION(cond, c->cond.lock());
                if (!is_nil(base_cond)) {
                    MAYBE(eq, ctx.get_expression_converter().convert_equal(base_cond, cond));
                    cond = eq;
                }
                else {
                    MAYBE(joined, ctx.get_expression_converter().convert_condition_without_target(cond));
                    cond = joined;
                }
                ebm::StatementRef check;
                if (auto field = ast::as<ast::Field>(c->field.lock())) {
                    if (ast::as<ast::UnionType>(field->field_type)) {
                        MAYBE(nested, lower(ast::cast_to<ast::UnionType>(field->field_type)));
                        check = nested;
                    }
                    else {
                        MAYBE(field_id, ctx.state().is_visited(c->field.lock(), GenerateType::Normal));
                        MAYBE(field_stmt, ctx.repository().get_statement(field_id));
                        MAYBE(field_decl, field_stmt.body.field_decl());
                        MAYBE(chain, variant_chain(ctx, field_decl.parent_struct, {}));
                        ebm::Block checks;
                        for (auto& alt : chain | std::views::reverse) {
                            MAYBE(variant_ref, ctx.state().get_struct_variant_for_id(from_weak(alt)));
                            MAYBE(variant, ctx.repository().get_type(variant_ref));
                            MAYBE(desc, variant.body.struct_union_desc());
                            MAYBE(place, ctx.state().get_self_ref_for_id(from_weak(desc.related_field)));
                            if (!is_nil(base)) {
                                MAYBE(rebased, rebase_self(ctx, place, base));
                                place = rebased;
                            }
                            ebm::TypeBody struct_body{.kind = ebm::TypeKind::STRUCT};
                            struct_body.id(alt);
                            EBMA_ADD_TYPE(alt_type, std::move(struct_body));
                            MAYBE(init_check, make_union_init_check(ctx, alt_type, ebm::InitCheckType::union_init_encode, func, place));
                            append(checks, init_check);
                        }
                        if (!checks.container.empty()) {
                            EBM_BLOCK(checks_ref, std::move(checks));
                            check = checks_ref;
                        }
                    }
                }
                cases.push_back(Case{cond, check});
            }
            ebm::StatementRef rest;
            for (auto& c : cases | std::views::reverse) {
                if (is_nil(c.check) && is_nil(rest)) {
                    continue;
                }
                auto cond = c.cond;
                auto then = c.check;
                auto els = rest;
                if (is_nil(then)) {
                    EBM_UNARY_OP(other, ebm::UnaryOp::logical_not, bool_type, cond);
                    cond = other;
                    then = rest;
                    els = {};
                }
                if (ebm::Block block; then == rest) {
                    append(block, then);  // ebm2c takes the body of an `if` as a scope of its own
                    EBM_BLOCK(then_ref, std::move(block));
                    then = then_ref;
                }
                EBM_IF_STATEMENT(if_ref, cond, then, els);
                rest = if_ref;
            }
            return rest;
        };
        const auto _suppress = ctx.state().suppress_guards();
        const auto _union_read = ctx.state().set_union_read(node);
        const auto typ = ast::cast_to<ast::UnionType>(node->expr_type);
        if (is_nil(base)) {
            return lower(typ);
        }
        const auto _self = ctx.state().set_format_self_ref(base);
        const auto _available = ctx.state().set_on_available_check(true);
        return lower(typ);
    }

    // a member of a union is read: the data must have it, and the union must hold it
    expected<void> add_union_guard(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& node, ebm::ExpressionRef ref) {
        if (ctx.state().is_safe_in_function(node.get(), FunctionCheck::member)) {
            return {};
        }
        auto available = std::make_shared<ast::Available>();
        available->loc = node->loc;
        available->target = node;
        available->expr_type = std::make_shared<ast::BoolType>(node->loc);
        ebm::ExpressionRef cond;
        {
            const auto _suppress = ctx.state().suppress_guards();
            EBMA_CONVERT_EXPRESSION(c, available);
            cond = c;
        }
        ebm::StatementRef case_check;
        if (ctx.state().get_current_generate_type() == GenerateType::Encode) {
            ebm::ExpressionRef base;
            if (ast::as<ast::MemberAccess>(node)) {
                MAYBE(member, ctx.repository().get_expression(ref));
                MAYBE(object, member.body.base());
                MAYBE(object_expr, ctx.repository().get_expression(object));
                if (object_expr.body.kind != ebm::ExpressionKind::SELF) {
                    base = object;
                }
            }
            MAYBE(check, union_case_check(ctx, node, base));
            if (!is_nil(check)) {
                EBM_LENGTH_CHECK(marked, ebm::LengthCheckType::UNION_READ, ref, {}, {}, ctx.state().get_current_function_id(), check);
                case_check = marked;
            }
        }
        // the member is named by the path of the error (ADR 0074)
        ctx.state().add_guard(Guard{.cond = cond, .message = std::string(guard_message::not_present), .available_target = node, .case_check = case_check});
        return {};
    }

    // `for i in a.length` with a body that assigns nothing to a: the base `a`, else nullptr
    std::shared_ptr<ast::Expr> loop_index_range_base(const std::shared_ptr<ast::Expr>& range, const std::shared_ptr<ast::Node>& body) {
        auto m = ast::as<ast::MemberAccess>(strip_paren(range));
        if (!m || !m->member || m->member->ident != "length") {
            return nullptr;
        }
        auto root = [](std::shared_ptr<ast::Expr> e) {
            for (;;) {
                e = strip_paren(e);
                if (auto i = ast::as<ast::Index>(e)) {
                    e = i->expr;
                }
                else if (auto a = ast::as<ast::MemberAccess>(e)) {
                    e = a->target;
                }
                else {
                    return e;
                }
            }
        };
        auto base_root = root(m->target);
        bool assigned = false;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& n) {
            if (!n || assigned || ast::as<ast::Type>(n)) {
                return;
            }
            if (auto b = ast::as<ast::Binary>(n); b && (b->op == ast::BinaryOp::assign || b->op == ast::BinaryOp::append_assign ||
                                                         b->op == ast::BinaryOp::add_assign || b->op == ast::BinaryOp::sub_assign)) {
                if (same_ast(root(b->left), base_root)) {
                    assigned = true;
                    return;
                }
            }
            ast::traverse(n, [&](auto&& child) { walk(child); });
        };
        walk(body);
        return assigned ? nullptr : m->target;
    }

    // `index < base.length` (and `0 <= index` for a signed index), compared as u64 so that a
    // wide index does not wrap
    // `k - 1` of an unsigned k is not in the array if k is 0, but what it is differs: the largest
    // number, -1 (which is the last element in Python and Ruby), or an overflow that stops the program.
    // So each subtraction in an index is checked before the index is calculated.
    static expected<void> collect_no_underflow(ConverterContext& ctx, ebm::ExpressionRef ref, std::vector<ebm::ExpressionRef>& conds) {
        MAYBE(expr, ctx.repository().get_expression(ref));
        if (auto cast = expr.body.type_cast_desc()) {
            return collect_no_underflow(ctx, cast->source_expr, conds);
        }
        if (expr.body.kind != ebm::ExpressionKind::BINARY_OP) {
            return {};
        }
        const auto op = *expr.body.bop();
        const auto left = *expr.body.left();
        const auto right = *expr.body.right();
        const auto type_ref = expr.body.type;
        MAYBE_VOID(in_left, collect_no_underflow(ctx, left, conds));
        MAYBE_VOID(in_right, collect_no_underflow(ctx, right, conds));
        MAYBE(type, ctx.repository().get_type(type_ref));
        if (op == ebm::BinaryOp::sub && (type.body.kind == ebm::TypeKind::UINT || type.body.kind == ebm::TypeKind::USIZE)) {
            EBMU_BOOL_TYPE(bool_type);
            EBM_BINARY_OP(enough, ebm::BinaryOp::greater_or_eq, bool_type, left, right);
            conds.push_back(enough);
        }
        return {};
    }

    expected<void> add_index_guard(ConverterContext& ctx, const std::shared_ptr<ast::Index>& node, ebm::ExpressionRef base_ref, ebm::ExpressionRef index_ref) {
        auto array = ast::as<ast::ArrayType>(node->expr->expr_type);
        if (!array || ctx.state().is_safe_in_function(node.get(), FunctionCheck::index)) {
            return {};
        }
        if (auto lit = ast::as<ast::IntLiteral>(strip_paren(node->index)); lit && array->length_value) {
            if (auto v = lit->parse_as<std::uint64_t>(); v && *v < *array->length_value) {
                return {};
            }
        }
        for (auto& [index, base] : ctx.state().get_index_ranges()) {
            if (same_ast(node->index, index) && same_ast(node->expr, base)) {
                return {};
            }
        }
        // with should_hoist_all, what is read is in a variable
        if ((may_read_stream(node->expr) || may_read_stream(node->index)) && !ctx.state().should_hoist_all()) {
            return unexpect_error("{}:{}: the index reads the stream here, so it cannot be checked; read it into a field or a variable first",
                                  ctx.state().get_source_file(node->loc.file), node->loc.line);
        }
        MAYBE(index_expr, ctx.repository().get_expression(index_ref));
        const auto index_type = index_expr.body.type;
        MAYBE(itype, ctx.repository().get_type(index_type));
        if (itype.body.kind != ebm::TypeKind::INT && itype.body.kind != ebm::TypeKind::UINT &&
            itype.body.kind != ebm::TypeKind::USIZE) {
            return unexpect_error("{}:{}: an index is an integer, not {}", ctx.state().get_source_file(node->loc.file), node->loc.line, to_string(itype.body.kind));
        }
        EBMU_BOOL_TYPE(bool_type);
        EBMU_UINT_TYPE(u64_t, 64);
        EBMU_COUNTER_TYPE(counter_type);
        EBM_ARRAY_SIZE(size, base_ref);
        EBM_CAST(index64, u64_t, index_type, index_ref);
        EBM_CAST(size64, u64_t, counter_type, size);
        EBM_BINARY_OP(inside, ebm::BinaryOp::less, bool_type, index64, size64);
        ebm::ExpressionRef cond = inside;
        if (itype.body.kind == ebm::TypeKind::INT) {
            EBMU_INT_LITERAL(zero, 0);
            EBM_BINARY_OP(non_negative, ebm::BinaryOp::greater_or_eq, bool_type, index_ref, zero);
            EBM_BINARY_OP(both, ebm::BinaryOp::logical_and, bool_type, non_negative, inside);
            cond = both;
        }
        std::vector<ebm::ExpressionRef> no_underflow;
        MAYBE_VOID(collected, collect_no_underflow(ctx, index_ref, no_underflow));
        for (auto& enough : no_underflow | std::views::reverse) {
            EBM_BINARY_OP(both, ebm::BinaryOp::logical_and, bool_type, enough, cond);
            cond = both;
        }
        ctx.state().add_guard(Guard{.cond = cond, .message = std::string(guard_message::index), .index_base = node->expr, .index = node->index});
        return {};
    }

    static std::optional<std::int64_t> evaluate_constant(const std::shared_ptr<ast::Expr>& e) {
        brgen::ast::tool::Evaluator evaluator;
        evaluator.ident_mode = brgen::ast::tool::EvalIdentMode::resolve_ident;
        auto value = evaluator.eval(e);
        if (!value || value->type() != brgen::ast::tool::EResultType::integer) {
            return std::nullopt;
        }
        return value->get<brgen::ast::tool::EResultType::integer>();
    }

    // `n / divisor` and `n % divisor` (ADR 0056): a constant 0 is an error here, and a divisor
    // that can be 0 is checked where decode and encode can report an error.
    expected<void> add_divisor_guard(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& divisor, ebm::ExpressionRef divisor_ref) {
        MAYBE(expr, ctx.repository().get_expression(divisor_ref));
        MAYBE(type, ctx.repository().get_type(expr.body.type));
        if (type.body.kind != ebm::TypeKind::INT && type.body.kind != ebm::TypeKind::UINT && type.body.kind != ebm::TypeKind::USIZE) {
            return {};  // 0.0 is a divisor of a float
        }
        if (ast::as<ast::SizeOf>(strip_paren(divisor))) {
            return {};
        }
        const auto at = std::format("{}:{}", ctx.state().get_source_file(divisor->loc.file), divisor->loc.line);
        if (auto value = evaluate_constant(divisor)) {
            if (*value == 0) {
                return unexpect_error("{}: division by 0", at);
            }
            return {};
        }
        if (!ctx.state().can_add_guard() || ctx.state().is_safe_in_function(divisor.get(), FunctionCheck::divisor)) {
            return {};
        }
        if (may_read_stream(divisor)) {
            return unexpect_error("{}: the divisor reads the stream, so it cannot be checked for 0; read it into a field or a variable first", at);
        }
        EBMU_BOOL_TYPE(bool_type);
        EBMU_INT_LITERAL(zero, 0);
        EBM_BINARY_OP(cond, ebm::BinaryOp::not_equal, bool_type, divisor_ref, zero);
        ctx.state().add_guard(Guard{.cond = cond, .message = std::string(guard_message::divisor), .divisor = divisor});
        return {};
    }

    // `minimum / -1` does not fit in the type of the division (ADR 0056). `left` and `right` are the
    // operands after the cast to that type, `left_ref` and `right_ref` those before it.
    expected<void> add_quotient_guard(ConverterContext& ctx, const std::shared_ptr<ast::Binary>& node,
                                      ebm::ExpressionRef left_ref, ebm::ExpressionRef right_ref,
                                      ebm::ExpressionRef left, ebm::ExpressionRef right) {
        if (!ctx.state().can_add_guard() || ctx.state().is_safe_in_function(node.get(), FunctionCheck::quotient)) {
            return {};
        }
        MAYBE(left_expr, ctx.repository().get_expression(left));
        const auto type_ref = left_expr.body.type;
        MAYBE(type, ctx.repository().get_type(type_ref));
        if (type.body.kind != ebm::TypeKind::INT) {
            return {};
        }
        const auto bits = type.body.size()->value();
        if (bits < 2 || bits > 64) {
            return {};
        }
        // a value of a narrower type is not the minimum, and an unsigned one of a narrower type not -1
        MAYBE(from_left, ctx.repository().get_expression(left_ref));
        MAYBE(from_left_type, ctx.repository().get_type(from_left.body.type));
        if (auto size = from_left_type.body.size(); size && size->value() < bits) {
            return {};
        }
        MAYBE(from_right, ctx.repository().get_expression(right_ref));
        MAYBE(from_right_type, ctx.repository().get_type(from_right.body.type));
        if (auto size = from_right_type.body.size(); from_right_type.body.kind == ebm::TypeKind::UINT && size && size->value() < bits) {
            return {};
        }
        const auto max = std::int64_t(~std::uint64_t(0) >> (65 - bits));
        const auto dividend = evaluate_constant(node->left);
        const auto divisor = evaluate_constant(node->right);
        if ((dividend && *dividend != -max - 1) || (divisor && *divisor != -1)) {
            return {};
        }
        if (may_read_stream(node->left)) {
            return unexpect_error("{}:{}: the dividend reads the stream, so the quotient cannot be checked; read it into a field or a variable first",
                                  ctx.state().get_source_file(node->loc.file), node->loc.line);
        }
        EBMU_BOOL_TYPE(bool_type);
        // the minimum itself is not a literal in many languages
        EBM_AST_EXPRESSION(max_literal, get_int_literal_body, type_ref, std::uint64_t(max));
        EBM_UNARY_OP(above_min, ebm::UnaryOp::minus_sign, type_ref, max_literal);
        EBM_BINARY_OP(cond, ebm::BinaryOp::greater_or_eq, bool_type, left, above_min);
        if (!divisor) {
            EBM_AST_EXPRESSION(one, get_int_literal_body, type_ref, 1);
            EBM_UNARY_OP(minus_one, ebm::UnaryOp::minus_sign, type_ref, one);
            EBM_BINARY_OP(other_divisor, ebm::BinaryOp::not_equal, bool_type, right, minus_one);
            EBM_BINARY_OP(either, ebm::BinaryOp::logical_or, bool_type, cond, other_divisor);
            cond = either;
        }
        ctx.state().add_guard(Guard{.cond = cond, .message = std::string(guard_message::quotient), .at = node});
        return {};
    }

    // input.offset and the like get no type in the arguments of a field: src2json does not look for
    // them there.
    static std::string message_without_type(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& expr) {
        std::string builtin;
        auto loc = expr->loc;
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
        find(find, expr);
        std::string undefined;
        auto find_undefined = [&](auto&& self, const std::shared_ptr<ast::Node>& node) -> void {
            if (!node || !undefined.empty() || ast::as<ast::Type>(node)) {
                return;
            }
            if (auto ident = ast::as<ast::Ident>(node); ident && !ident->base.lock()) {
                undefined = ident->ident;
                loc = node->loc;
                return;
            }
            if (auto member = ast::as<ast::MemberAccess>(node)) {
                self(self, member->target);  // the name of a member has no definition if the target has no type
                if (undefined.empty() && member->target->expr_type && !member->expr_type) {
                    undefined = ast::tool::source_text(ast::cast_to<ast::Expr>(node));
                    loc = member->member->loc;
                }
                return;
            }
            ast::traverse(node, [&](auto&& child) {
                self(self, child);
            });
        };
        if (builtin.empty()) {
            find_undefined(find_undefined, expr);
        }
        const auto at = std::format("{}:{}", ctx.state().get_source_file(loc.file), loc.line);
        if (!undefined.empty()) {
            return std::format("{}: {} is not defined, or cannot be used here", at, undefined);
        }
        if (builtin.empty()) {
            return std::format("{}: the type of `{}` is not decided", at, ast::tool::source_text(expr));
        }
        return std::format("{}: {} in the arguments of a field is not supported", at, builtin);
    }

    expected<ebm::ExpressionRef> ExpressionConverter::convert_expr(const std::shared_ptr<ast::Expr>& node) {
        if (auto identity = ast::as<ast::Identity>(node)) {
            return convert_expr(identity->expr);
        }
        if (auto field = ctx.state().get_union_store_field(node.get())) {
            return *field;
        }
        if (auto index = ctx.state().get_settled_index(node.get())) {
            return *index;
        }
        if (auto constant = ast::tool::imported_constant(node)) {
            return convert_expr(constant);
        }
        ebm::ExpressionBody body;
        auto expr_type = node->expr_type;
        if (auto binary = ast::as<ast::Binary>(node); !expr_type && binary && ast::is_assign_op(binary->op)) {
            // The type of an assignment to `x` is void; that to `x.y` or `x[i]` has none.
            // The operation is in the type of the target either way.
            expr_type = binary->left->expr_type;
        }
        if (!expr_type) {
            return unexpect_error("{}", message_without_type(ctx, node));
        }
        EBMA_CONVERT_TYPE(type_ref, expr_type);
        body.type = type_ref;

        expected<void> result = unexpect_error("Unsupported expression type: {}", node_type_to_string(node->node_type));

        brgen::ast::visit(ast::cast_to<ast::Node>(node), [&](auto&& n) {
            using T = typename futils::helper::template_instance_of_t<std::decay_t<decltype(n)>, std::shared_ptr>::template param_at<0>;
            if constexpr (std::is_base_of_v<ast::Expr, T>) {
                result = convert_expr_impl(n, body);
            }
        });

        if (!result) {
            return unexpect_error(std::move(result.error()));
        }

        ebm::ExpressionRef ref;
        if (body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(new_id, ctx.repository().new_expression_id());
            EBMA_ADD_EXPR(ref_inner, new_id, std::move(body));
            ref = ref_inner;
        }
        else {
            EBMA_ADD_EXPR(ref_inner, std::move(body));
            ref = ref_inner;
        }
        ctx.repository().add_debug_loc(node->loc, ref);
        if ((ast::as<ast::Ident>(node) || ast::as<ast::MemberAccess>(node)) && ast::as<ast::UnionType>(node->expr_type) &&
            ctx.state().can_add_guard() && !ctx.state().is_on_available_check() && !ctx.state().is_assign_target(node.get())) {
            MAYBE_VOID(guarded, add_union_guard(ctx, node, ref));
        }
        return ref;
    }

    expected<ebm::ExpressionRef> get_alignment_requirement(ConverterContext& ctx, std::uint64_t alignment_bytes, ebm::StreamType type, ebm::StatementRef io_ref) {
        if (alignment_bytes == 0) {
            return unexpect_error("0 is not valid alignment");
        }
        if (alignment_bytes == 1) {
            EBMU_INT_LITERAL(lit, 1);
            return lit;
        }
        ebm::ExpressionBody body;
        EBMU_COUNTER_TYPE(counter_type);
        body.type = counter_type;
        body.kind = ebm::ExpressionKind::GET_STREAM_OFFSET;
        body.stream_type(type);
        body.unit(ebm::SizeUnit::BYTE_FIXED);
        body.io_ref(io_ref);
        EBMA_ADD_EXPR(stream_offset, std::move(body));
        ctx.state().get_current_io_input_desc().has_absolute_offset(true);
        ctx.state().need_propagate_io_input_desc();

        EBMU_INT_LITERAL(alignment, alignment_bytes);

        if (std::popcount(alignment_bytes) == 1) {
            EBMU_INT_LITERAL(alignment_bitmask, alignment_bytes - 1);
            // size(=offset) & (alignment - 1)
            EBM_BINARY_OP(mod, ebm::BinaryOp::bit_and, counter_type, stream_offset, alignment_bitmask);
            // alignment - (size & (alignment-1))
            EBM_BINARY_OP(cmp, ebm::BinaryOp::sub, counter_type, alignment, mod);
            // (alignment - (size & (alignment-1))) & (alignment - 1)
            EBM_BINARY_OP(req_size, ebm::BinaryOp::bit_and, counter_type, cmp, alignment_bitmask);
            return req_size;
        }
        else {
            // size(=offset) % alignment
            EBM_BINARY_OP(mod, ebm::BinaryOp::mod, counter_type, stream_offset, alignment);

            // alignment - (size % alignment)
            EBM_BINARY_OP(cmp, ebm::BinaryOp::sub, counter_type, alignment, mod);

            // (alignment - (size % alignment)) % alignment
            EBM_BINARY_OP(req_size, ebm::BinaryOp::mod, counter_type, cmp, alignment);
            return req_size;
        }
    }
    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::IntLiteral>& node, ebm::ExpressionBody& body) {
        auto value = node->parse_as<std::uint64_t>();
        if (!value) {
            return unexpect_error("cannot parse int literal");
        }
        body = get_int_literal_body(body.type, *value);
        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::SizeOf>& node, ebm::ExpressionBody& body) {
        body.kind = ebm::ExpressionKind::SIZEOF;
        EBMA_CONVERT_EXPRESSION(target, node->target);
        ebm::SizeofDesc sizeof_desc;
        if (!node->evaluated_value) {
            return unexpect_error("dynamic sizeof is not supported yet");
        }
        MAYBE(target_type, ctx.repository().get_expression(target));
        if (auto type_literal = target_type.body.type_ref()) {
            sizeof_desc.target_type = *type_literal;
        }
        else {
            sizeof_desc.target_type = target_type.body.type;
        }
        sizeof_desc.target_expr = target;
        sizeof_desc.size = get_size(*node->evaluated_value * 8);
        body.sizeof_desc(sizeof_desc);
        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::BoolLiteral>& node, ebm::ExpressionBody& body) {
        body.kind = ebm::ExpressionKind::LITERAL_BOOL;
        body.bool_value(node->value);
        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::StrLiteral>& node, ebm::ExpressionBody& body) {
        MAYBE(candidate, decode_base64(ast::cast_to<ast::StrLiteral>(node)));
        body.kind = ebm::ExpressionKind::LITERAL_STRING;
        EBMA_ADD_STRING(str_ref, candidate);
        body.string_value(str_ref);
        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::TypeLiteral>& node, ebm::ExpressionBody& body) {
        body.kind = ebm::ExpressionKind::LITERAL_TYPE;
        EBMA_CONVERT_TYPE(type_ref_inner, node->type_literal)
        body.type_ref(type_ref_inner);
        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Ident>& node, ebm::ExpressionBody& body) {
        body.kind = ebm::ExpressionKind::IDENTIFIER;
        auto base = ast::tool::lookup_base(ast::cast_to<ast::Ident>(node));
        if (!base) {
            return unexpect_error("Identifier {} not found", node->ident);
        }
        ebm::StatementKind kind = ebm::StatementKind::BLOCK;  // temporary init
        ebm::StatementRef id;
        bool is_state_variable = false;
        auto base_locked = base->first->base.lock();
        bool has_parent = false;
        if (auto m = ast::as<ast::Member>(base_locked); m && m->belong.lock()) {
            if (m->belong.lock()->node_type != ast::NodeType::function) {
                has_parent = true;
            }
        }
        if (auto f = ast::as<ast::Field>(base_locked); f && f->is_state_variable) {
            is_state_variable = true;
            auto current_func = ctx.state().get_format_encode_decode(ctx.state().get_current_node());
            if (!current_func) {
                return unexpect_error("State variable {} can be used only inside encode/decode function", node->ident);
            }
            for (auto& param : current_func->state_variables) {
                if (param.ast_field == base_locked) {
                    if (ctx.state().get_current_generate_type() == GenerateType::Encode) {
                        id = param.enc_var_def;
                    }
                    else if (ctx.state().get_current_generate_type() == GenerateType::Decode) {
                        id = param.dec_var_def;
                    }
                    else if (ctx.state().get_current_generate_type() == GenerateType::PropertyGetter) {
                        id = param.prop_get_var_def;
                    }
                    else if (ctx.state().get_current_generate_type() == GenerateType::PropertySetter) {
                        id = param.prop_set_var_def;
                    }
                    else if (auto& read = ctx.state().get_union_read()) {
                        auto member = ast::as<ast::MemberAccess>(read);
                        auto ident = member ? member->member.get() : ast::as<ast::Ident>(read);
                        return unexpect_error("{}:{}: {}", ctx.state().get_source_file(read->loc.file), read->loc.line,
                                              state_decides_field_message(ident ? std::string_view(ident->ident) : "a field", node->ident));
                    }
                    else {
                        return unexpect_error("{}:{}: the state variable {} cannot be used in a fn: a fn is not given the state",
                                              ctx.state().get_source_file(node->loc.file), node->loc.line, node->ident);
                    }
                    body.id(to_weak(id));
                    return {};
                }
            }
            return unexpect_error("State variable {} not found in current encode/decode function", node->ident);
        }
        if (auto define = ast::as<ast::Binary>(base_locked);
            define && is_format_local(ast::cast_to<ast::Binary>(base_locked)) &&
            (ctx.state().get_current_generate_type() == GenerateType::PropertyGetter ||
                       ctx.state().get_current_generate_type() == GenerateType::PropertySetter)) {
            // A property getter/setter has no decode-time locals: read the
            // variable's initializer instead (only fields and constants allowed).
            std::vector<const ast::Binary*> visiting;
            if (auto reason = local_not_replaceable(ast::cast_to<ast::Binary>(base_locked), visiting)) {
                return unexpect_error("variable {} is used in the condition of a union field, but a property getter/setter cannot compute it: {}", node->ident, *reason);
            }
            EBMA_CONVERT_EXPRESSION(init_ref, define->right);
            MAYBE(init_expr, ctx.repository().get_expression(init_ref));
            body = init_expr.body;
            return {};
        }
        if (ast::as<ast::Binary>(base_locked)) {
            // a variable of a format: preserve generate type (encode and decode have their own).
            // A variable of the file (`LIMIT ::= if WIDE: 8 else: 4`) is one declaration in the
            // file, also where encode or decode uses it.
            std::optional<decltype(ctx.state().set_current_generate_type(GenerateType::Normal))> file_scope;
            if (!is_format_local(ast::cast_to<ast::Binary>(base_locked))) {
                file_scope.emplace(ctx.state().set_current_generate_type(GenerateType::Normal));
            }
            EBMA_CONVERT_STATEMENT(id_ref, base_locked);
            body.id(to_weak(id_ref));
            id = id_ref;
        }
        else {  // switch to normal generate type
            const auto normal = ctx.state().set_current_generate_type(GenerateType::Normal);
            if (ast::as<ast::Function>(base_locked)) {
                MAYBE_VOID(prepared, ctx.get_statement_converter().prepare_method_call(ast::cast_to<ast::Function>(base_locked)));
            }
            EBMA_CONVERT_STATEMENT(id_ref, base_locked);
            body.id(to_weak(id_ref));
            id = id_ref;
        }
        if (auto self = ctx.state().get_self_ref(); self && has_parent && !is_state_variable) {
            if (ast::as<ast::Function>(base_locked)) {
                self = ctx.state().get_format_self_ref();
            }
            else if (!ctx.state().is_on_available_check()) {
                auto got = ctx.state().get_self_ref_for_id(id);
                if (got) {
                    MAYBE(expr, ctx.repository().get_expression(*got));
                    auto base = expr.body.base();
                    if (base) {
                        self = *base;
                    }
                }
            }
            EBMA_ADD_EXPR(ident_ref, std::move(body));
            body.kind = ebm::ExpressionKind::MEMBER_ACCESS;
            body.base(*self);
            body.member(ident_ref);
        }
        return {};
    }

    static expected<bool> is_enum_value(ConverterContext& ctx, ebm::ExpressionRef ref) {
        MAYBE(expr, ctx.repository().get_expression(ref));
        MAYBE(type, ctx.repository().get_type(expr.body.type));
        return type.body.kind == ebm::TypeKind::ENUM;
    }

    // A value of an enum as an integer of the base type, u64 if none is written
    static expected<ebm::ExpressionRef> enum_as_integer(ConverterContext& ctx, ebm::ExpressionRef ref) {
        MAYBE(expr, ctx.repository().get_expression(ref));
        const auto enum_type = expr.body.type;
        MAYBE(type, ctx.repository().get_type(enum_type));
        ebm::TypeRef base;
        if (auto written = type.body.base_type()) {
            base = *written;
        }
        if (is_nil(base)) {
            EBMU_UINT_TYPE(u64_t, 64);
            base = u64_t;
        }
        EBM_CAST(number, base, enum_type, ref);
        return number;
    }

    expected<std::pair<ebm::ExpressionRef, ebm::ExpressionRef>> insert_binary_op_cast(ConverterContext& ctx, ebm::BinaryOp bop, ebm::TypeRef dst_type, ebm::ExpressionRef left, ebm::ExpressionRef right) {
        MAYBE(kind, decide_binary_op_kind(bop));
        MAYBE(dst_type_obj, ctx.repository().get_type(dst_type));
        if (kind == ebm::BinaryOpKind::ARITHMETIC || kind == ebm::BinaryOpKind::BITWISE || kind == ebm::BinaryOpKind::COMPARISON) {
            MAYBE(left_expr, ctx.repository().get_expression(left));
            MAYBE(right_expr, ctx.repository().get_expression(right));
            auto left_type = left_expr.body.type;
            auto right_type = right_expr.body.type;
            if (dst_type_obj.body.kind == ebm::TypeKind::VOID) {  // on case of assignment
                dst_type = left_type;
            }
            if (kind == ebm::BinaryOpKind::COMPARISON) {
                MAYBE(common_type, get_common_type(ctx, left_type, right_type));
                if (common_type) {  //  TODO(on-keyday): currently, this is best effort
                    EBM_CAST(left_casted, *common_type, left_type, left);
                    EBM_CAST(right_casted, *common_type, right_type, right);
                    left = left_casted;
                    right = right_casted;
                }
                if (bop != ebm::BinaryOp::equal && bop != ebm::BinaryOp::not_equal) {
                    // The members of an enum are ordered by their numbers; the enum type of many
                    // languages has no order (rust, zig, swift, dart, kotlin).
                    MAYBE(left_is_enum, is_enum_value(ctx, left));
                    MAYBE(right_is_enum, is_enum_value(ctx, right));
                    if (left_is_enum && right_is_enum) {
                        MAYBE(left_number, enum_as_integer(ctx, left));
                        MAYBE(right_number, enum_as_integer(ctx, right));
                        left = left_number;
                        right = right_number;
                    }
                }
            }
            else {
                EBM_CAST(left_casted, dst_type, left_type, left);
                EBM_CAST(right_casted, dst_type, right_type, right);
                left = left_casted;
                right = right_casted;
            }
        }
        return std::make_pair(left, right);
    }

    // The two sides of a comparison of a signed and an unsigned integer. The VALUES are compared:
    // `a == b` of an i8 -1 and a u8 255 is false (ADR 0064).
    struct MixedSignOperands {
        ebm::ExpressionRef signed_ref;
        ebm::ExpressionRef unsigned_ref;
        size_t signed_bits = 0;
        size_t unsigned_bits = 0;  // 63 for a length, which is never more
        ebm::TypeRef signed_type;
        ebm::TypeRef unsigned_type;
        std::optional<std::uint64_t> unsigned_literal;
        bool signed_is_left = false;
    };

    static std::optional<std::uint64_t> int_literal_value(const ebm::ExpressionBody& body) {
        if (auto v = body.int_value()) {
            return v->value();
        }
        if (auto v = body.int64_value()) {
            return *v;
        }
        return std::nullopt;
    }

    static expected<std::optional<MixedSignOperands>> get_mixed_sign_operands(ConverterContext& ctx, ebm::ExpressionRef left, ebm::ExpressionRef right) {
        MixedSignOperands result;
        size_t signed_count = 0;
        for (auto ref : {left, right}) {
            MAYBE(expr, ctx.repository().get_expression(ref));
            const auto type_ref = expr.body.type;
            const auto literal = int_literal_value(expr.body);
            MAYBE(type, ctx.repository().get_type(type_ref));
            const auto kind = type.body.kind;
            if (kind != ebm::TypeKind::INT && kind != ebm::TypeKind::UINT && kind != ebm::TypeKind::USIZE) {
                return std::nullopt;
            }
            const size_t bits = kind == ebm::TypeKind::USIZE ? 63 : type.body.size()->value();
            if (bits == 0 || bits > 64) {
                return std::nullopt;
            }
            // `200` in `a == 200` has the type of `a`, also if that is i8, which does not have the value
            const bool beyond = kind == ebm::TypeKind::INT && literal && (*literal >> (bits - 1)) != 0;
            if (kind == ebm::TypeKind::INT && !beyond) {
                signed_count++;
                result.signed_ref = ref;
                result.signed_bits = bits;
                result.signed_type = type_ref;
                result.signed_is_left = get_id(ref) == get_id(left);
                continue;
            }
            result.unsigned_ref = ref;
            result.unsigned_bits = bits;
            result.unsigned_type = type_ref;
            result.unsigned_literal = literal;
            if (beyond) {
                EBMU_UINT_TYPE(unsigned_type, bits);
                EBM_AST_EXPRESSION(literal_ref, get_int_literal_body, unsigned_type, *literal);
                result.unsigned_ref = literal_ref;
                result.unsigned_type = unsigned_type;
            }
        }
        if (signed_count != 1) {
            return std::nullopt;
        }
        return result;
    }

    static expected<ebm::TypeRef> get_signed_n_int(ConverterContext& ctx, size_t n) {
        ebm::TypeBody typ;
        typ.kind = ebm::TypeKind::INT;
        MAYBE(bit_size, varint(n));
        typ.size(bit_size);
        EBMA_ADD_TYPE(type_ref, std::move(typ));
        return type_ref;
    }

    // Compares a signed and an unsigned integer by their values. No integer type has the values of
    // both an i64 and a u64, so there the signed side is tested for a negative value first.
    static expected<ebm::ExpressionBody> compare_mixed_sign(ConverterContext& ctx, ebm::BinaryOp bop, ebm::TypeRef bool_type, const MixedSignOperands& operands) {
        auto make = [&](ebm::ExpressionRef signed_side, ebm::ExpressionRef unsigned_side) {
            return operands.signed_is_left ? make_binary_op(bop, bool_type, signed_side, unsigned_side)
                                           : make_binary_op(bop, bool_type, unsigned_side, signed_side);
        };
        if (operands.unsigned_literal && (*operands.unsigned_literal >> (operands.signed_bits - 1)) == 0) {
            EBM_AST_EXPRESSION(literal, get_int_literal_body, operands.signed_type, *operands.unsigned_literal);
            return make(operands.signed_ref, literal);
        }
        if (operands.unsigned_bits < 64) {
            size_t bits = 8;
            while (bits < operands.signed_bits || bits < operands.unsigned_bits + 1) {
                bits *= 2;
            }
            MAYBE(common, get_signed_n_int(ctx, bits));
            EBM_CAST(signed_side, common, operands.signed_type, operands.signed_ref);
            EBM_CAST(unsigned_side, common, operands.unsigned_type, operands.unsigned_ref);
            return make(signed_side, unsigned_side);
        }
        // a negative value is less than every unsigned one
        const bool if_negative = bop == ebm::BinaryOp::not_equal ||
                                 (operands.signed_is_left ? bop == ebm::BinaryOp::less || bop == ebm::BinaryOp::less_or_eq
                                                          : bop == ebm::BinaryOp::greater || bop == ebm::BinaryOp::greater_or_eq);
        EBM_AST_EXPRESSION(zero, get_int_literal_body, operands.signed_type, 0);
        EBM_AST_EXPRESSION(sign_test, make_binary_op, if_negative ? ebm::BinaryOp::less : ebm::BinaryOp::greater_or_eq, bool_type, operands.signed_ref, zero);
        EBM_CAST(signed_side, operands.unsigned_type, operands.signed_type, operands.signed_ref);
        EBMA_ADD_EXPR(compared, make(signed_side, operands.unsigned_ref));
        return make_binary_op(if_negative ? ebm::BinaryOp::logical_or : ebm::BinaryOp::logical_and, bool_type, sign_test, compared);
    }

    // `-200` in `a > -200` has the type of `a`, also if that is i8, which does not have the value:
    // both sides are compared in a wider type.
    static expected<std::optional<ebm::ExpressionBody>> compare_with_too_small_literal(ConverterContext& ctx, ebm::BinaryOp bop, ebm::TypeRef bool_type, ebm::ExpressionRef left, ebm::ExpressionRef right) {
        size_t bits = 0;
        std::optional<std::uint64_t> magnitude[2];
        ebm::TypeRef types[2];
        for (size_t i = 0; i < 2; i++) {
            MAYBE(expr, ctx.repository().get_expression(i == 0 ? left : right));
            types[i] = expr.body.type;
            const auto operand = expr.body.uop() && *expr.body.uop() == ebm::UnaryOp::minus_sign ? *expr.body.operand() : ebm::ExpressionRef{};
            MAYBE(type, ctx.repository().get_type(types[i]));
            if (type.body.kind != ebm::TypeKind::INT) {
                return std::nullopt;
            }
            bits = std::max<size_t>(bits, type.body.size()->value());
            if (!is_nil(operand)) {
                MAYBE(literal, ctx.repository().get_expression(operand));
                magnitude[i] = int_literal_value(literal.body);
            }
        }
        auto too_small = [&](const std::optional<std::uint64_t>& m) {
            return m && bits <= 64 && *m > (std::uint64_t(1) << (bits - 1));
        };
        if (bits == 0 || (!too_small(magnitude[0]) && !too_small(magnitude[1]))) {
            return std::nullopt;
        }
        const auto largest = std::max(magnitude[0].value_or(0), magnitude[1].value_or(0));
        size_t wide = 8;
        while (wide < 64 && (wide <= bits || largest > (std::uint64_t(1) << (wide - 1)))) {
            wide *= 2;
        }
        if (largest > (std::uint64_t(1) << (wide - 1))) {
            return unexpect_error("the constant -{} is less than every value of a signed 64 bit integer", largest);
        }
        MAYBE(common, get_signed_n_int(ctx, wide));
        auto side = [&](size_t i, ebm::ExpressionRef ref) -> expected<ebm::ExpressionRef> {
            if (magnitude[i]) {
                EBM_AST_EXPRESSION(literal, get_int_literal_body, common, *magnitude[i]);
                EBM_UNARY_OP(negative, ebm::UnaryOp::minus_sign, common, literal);
                return negative;
            }
            EBM_CAST(casted, common, types[i], ref);
            return casted;
        };
        MAYBE(l, side(0, left));
        MAYBE(r, side(1, right));
        return make_binary_op(bop, bool_type, l, r);
    }

    expected<ebm::ExpressionRef> add_binary_op(ConverterContext& ctx, ebm::BinaryOp bop, ebm::TypeRef type, ebm::ExpressionRef left, ebm::ExpressionRef right) {
        MAYBE(kind, decide_binary_op_kind(bop));
        if (kind == ebm::BinaryOpKind::COMPARISON) {
            MAYBE(widened, compare_with_too_small_literal(ctx, bop, type, left, right));
            if (widened) {
                EBMA_ADD_EXPR(ref, std::move(*widened));
                return ref;
            }
            MAYBE(mixed, get_mixed_sign_operands(ctx, left, right));
            if (mixed) {
                MAYBE(compared, compare_mixed_sign(ctx, bop, type, *mixed));
                EBMA_ADD_EXPR(ref, std::move(compared));
                return ref;
            }
        }
        MAYBE(casted, insert_binary_op_cast(ctx, bop, type, left, right));
        EBMA_ADD_EXPR(ref, make_binary_op(bop, type, casted.first, casted.second));
        return ref;
    }

    // The result of a comparison of two constants of which one is negative. No integer type fits
    // both `n ::= 20` (u8) and `-10` (i8), so it is not left to the generated code.
    static std::optional<bool> compare_negative_constant(const std::shared_ptr<ast::Binary>& node) {
        switch (node->op) {
            case ast::BinaryOp::equal:
            case ast::BinaryOp::not_equal:
            case ast::BinaryOp::less:
            case ast::BinaryOp::less_or_eq:
            case ast::BinaryOp::grater:
            case ast::BinaryOp::grater_or_eq:
                break;
            default:
                return std::nullopt;
        }
        const auto left = ast::tool::plain_constant(node->left);
        const auto right = ast::tool::plain_constant(node->right);
        if (!left || !right || (*left >= 0 && *right >= 0)) {
            return std::nullopt;
        }
        switch (node->op) {
            case ast::BinaryOp::equal:
                return *left == *right;
            case ast::BinaryOp::not_equal:
                return *left != *right;
            case ast::BinaryOp::less:
                return *left < *right;
            case ast::BinaryOp::less_or_eq:
                return *left <= *right;
            case ast::BinaryOp::grater:
                return *left > *right;
            default:
                return *left >= *right;
        }
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Binary>& node, ebm::ExpressionBody& body) {
        if (node->op == ast::BinaryOp::define_assign || node->op == ast::BinaryOp::const_assign) {
            return unexpect_error("define_assign/const_assign should be handled as a statement, not an expression");
        }
        if (auto result = compare_negative_constant(node)) {
            body.kind = ebm::ExpressionKind::LITERAL_BOOL;
            body.bool_value(*result ? 1 : 0);
            return {};
        }
        const bool is_logical = node->op == ast::BinaryOp::logical_and || node->op == ast::BinaryOp::logical_or;
        const auto _order = ctx.state().set_in_order(ctx.state().is_in_order() || (!is_logical && needs_order(ctx, {node->left, node->right})));
        EBMA_CONVERT_EXPRESSION(left_ref, node->left);
        ebm::ExpressionRef right_ref;
        if (is_logical) {
            // the right side is evaluated only when the left side is true (&&) or false (||)
            MAYBE(r, convert_conditional_operand(ctx, node->left, left_ref, node->right, node->op == ast::BinaryOp::logical_and));
            right_ref = r;
        }
        else {
            MAYBE(kept, keep_before(ctx, node->left, left_ref, has_changing_call(ctx, node->right)));
            left_ref = kept;
            EBMA_CONVERT_EXPRESSION(r, node->right);
            right_ref = r;
        }
        // Range membership `x == (a..=b)`: route through convert_equal so it becomes a
        // RANGE_EQUAL (lowered to a<=x && x<=b, or x<b for `a..b`). Only when one side is a RANGE; plain
        // equality keeps the normal cast + BINARY_OP path below. `x != (a..=b)` is its negation.
        if (node->op == ast::BinaryOp::equal || node->op == ast::BinaryOp::not_equal) {
            MAYBE(le, ctx.repository().get_expression(left_ref));
            MAYBE(re, ctx.repository().get_expression(right_ref));
            if (le.body.kind == ebm::ExpressionKind::RANGE || re.body.kind == ebm::ExpressionKind::RANGE) {
                MAYBE(eq_ref, convert_equal(left_ref, right_ref));
                if (node->op == ast::BinaryOp::not_equal) {
                    body = make_unary_op(ebm::UnaryOp::logical_not, body.type, eq_ref);
                    return {};
                }
                MAYBE(eq_expr, ctx.repository().get_expression(eq_ref));
                body = eq_expr.body;
                return {};
            }
        }
        MAYBE(bop, convert_binary_op(node->op));
        if (bop == ebm::BinaryOp::div || bop == ebm::BinaryOp::mod) {
            MAYBE_VOID(checked, add_divisor_guard(ctx, node->right, right_ref));
        }
        MAYBE(bop_kind, decide_binary_op_kind(bop));
        if (bop_kind == ebm::BinaryOpKind::COMPARISON) {
            MAYBE(widened, compare_with_too_small_literal(ctx, bop, body.type, left_ref, right_ref));
            if (widened) {
                body = std::move(*widened);
                return {};
            }
            MAYBE(mixed, get_mixed_sign_operands(ctx, left_ref, right_ref));
            if (mixed) {
                const auto constant = evaluate_constant(mixed->signed_is_left ? node->left : node->right);
                if (mixed->unsigned_bits == 64 && constant && *constant < 0) {
                    // a constant that is negative cannot be converted to u64 in some languages
                    const bool less = bop == ebm::BinaryOp::less || bop == ebm::BinaryOp::less_or_eq;
                    const bool greater = bop == ebm::BinaryOp::greater || bop == ebm::BinaryOp::greater_or_eq;
                    body.kind = ebm::ExpressionKind::LITERAL_BOOL;
                    body.bool_value(bop == ebm::BinaryOp::not_equal || (mixed->signed_is_left ? less : greater));
                    return {};
                }
                const auto& signed_node = mixed->signed_is_left ? node->left : node->right;
                MAYBE(compared, compare_mixed_sign(ctx, bop, body.type, *mixed));
                if (compared.bop() && (*compared.bop() == ebm::BinaryOp::logical_and || *compared.bop() == ebm::BinaryOp::logical_or) &&
                    may_have_effect(signed_node)) {
                    return unexpect_error("{}:{}: the comparison of a signed and an unsigned 64 bit integer uses the signed one twice, and it reads the stream or changes a field; put it into a variable first",
                                          ctx.state().get_source_file(node->loc.file), node->loc.line);
                }
                body = std::move(compared);
                return {};
            }
        }
        MAYBE(casted, insert_binary_op_cast(ctx, bop, body.type, left_ref, right_ref));
        if (bop == ebm::BinaryOp::div) {
            MAYBE_VOID(checked, add_quotient_guard(ctx, node, left_ref, right_ref, casted.first, casted.second));
        }
        left_ref = casted.first;
        right_ref = casted.second;
        body = make_binary_op(bop, body.type, left_ref, right_ref);
        return {};
    }

    // Whether the width of an integer expression goes back to a type that was written
    // down. It does not if all of it comes from integer literals: a variable defined by
    // `v := 0` has the type u8, but is used for whatever is assigned to it later
    // (example/avro.bgn collects 32 bits in it).
    static bool has_declared_width(std::shared_ptr<ast::Expr> expr) {
        if (ast::as<ast::IntLiteral>(expr)) {
            return false;
        }
        if (auto paren = ast::as<ast::Paren>(expr)) {
            return has_declared_width(paren->expr);
        }
        if (auto unary = ast::as<ast::Unary>(expr)) {
            return has_declared_width(unary->expr);
        }
        if (auto binary = ast::as<ast::Binary>(expr)) {
            if (binary->op == ast::BinaryOp::left_logical_shift || binary->op == ast::BinaryOp::right_logical_shift ||
                binary->op == ast::BinaryOp::left_arithmetic_shift || binary->op == ast::BinaryOp::right_arithmetic_shift) {
                return has_declared_width(binary->left);
            }
            return has_declared_width(binary->left) || has_declared_width(binary->right);
        }
        if (auto ident = ast::as<ast::Ident>(expr)) {
            auto def = ast::as<ast::Ident>(ident->base.lock());
            auto definition = ast::as<ast::Binary>((def ? def : ident)->base.lock());
            if (definition && (definition->op == ast::BinaryOp::define_assign ||
                               definition->op == ast::BinaryOp::const_assign ||
                               definition->op == ast::BinaryOp::in_assign)) {
                return has_declared_width(definition->right);
            }
        }
        return true;
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Unary>& node, ebm::ExpressionBody& body) {
        EBMA_CONVERT_EXPRESSION(operand_ref, node->expr);
        MAYBE(uop, convert_unary_op(node->op, node->expr_type));
        // `!x` and `-x` of an unsigned x are values of x's own width. Few targets have an
        // integer of that width, and many compute in a wider one even for 8 and 16 bits
        // (c, java, python, ...), so the bits above the width are cut off here.
        // Without a declared width there is nothing to cut to (`-1` can be meant for an i8).
        if (uop == ebm::UnaryOp::logical_not || !has_declared_width(node->expr)) {
            body = make_unary_op(uop, body.type, operand_ref);
            return {};
        }
        const auto result_type = body.type;
        auto value_type = result_type;
        MAYBE(declared_type, ctx.repository().get_type(result_type));
        if (declared_type.body.kind == ebm::TypeKind::ENUM && !is_nil(*declared_type.body.base_type())) {
            value_type = *declared_type.body.base_type();
        }
        MAYBE(type, ctx.repository().get_type(value_type));
        if (type.body.kind != ebm::TypeKind::UINT) {
            body = make_unary_op(uop, result_type, operand_ref);
            return {};
        }
        const auto width = type.body.size()->value();
        if (width == 0 || width > 64) {
            return unexpect_error("{} of an integer of {} bits is not supported", to_string(uop), width);
        }
        EBM_CAST(operand, value_type, result_type, operand_ref);
        EBM_UNARY_OP(wide, uop, value_type, operand);
        EBMU_INT_LITERAL(mask, ~std::uint64_t(0) >> (64 - width));
        EBM_BINARY_OP(masked, ebm::BinaryOp::bit_and, value_type, wide, mask);
        EBM_CAST(result, result_type, value_type, masked);
        MAYBE(result_expr, ctx.repository().get_expression(result));
        body = result_expr.body;
        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Index>& node, ebm::ExpressionBody& body) {
        body.kind = ebm::ExpressionKind::INDEX_ACCESS;
        const auto _order = ctx.state().set_in_order(ctx.state().is_in_order() || needs_order(ctx, {node->expr, node->index}));
        SettledIndices settled(ctx.state());
        if (has_changing_call(ctx, node->index)) {
            MAYBE_VOID(ok, settle_place(ctx, node->expr, settled));
        }
        EBMA_CONVERT_EXPRESSION(base_ref, node->expr);
        EBMA_CONVERT_EXPRESSION(index_ref, node->index);
        MAYBE(index_expr, ctx.repository().get_expression(index_ref));
        const auto index_type = index_expr.body.type;
        MAYBE(itype, ctx.repository().get_type(index_type));
        if (itype.body.kind == ebm::TypeKind::ENUM) {  // not an integer in most of the targets
            EBMU_UINT_TYPE(u64_t, 64);
            EBM_CAST(as_integer, u64_t, index_type, index_ref);
            index_ref = as_integer;
        }
        body.base(base_ref);
        body.index(index_ref);
        if (ctx.state().can_add_guard()) {
            MAYBE_VOID(guarded, add_index_guard(ctx, node, base_ref, index_ref));
        }
        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::MemberAccess>& node, ebm::ExpressionBody& body) {
        if (auto typ_literal = ast::as<ast::TypeLiteral>(node->target); typ_literal) {
            if (auto ident_ = ast::as<ast::IdentType>(typ_literal->type_literal)) {
                auto base = ast::as<ast::EnumType>(ident_->base.lock());
                if (base) {
                    auto _scope = ctx.state().set_current_generate_type(GenerateType::Normal);
                    EBMA_CONVERT_STATEMENT(enum_decl_stmt, base->base.lock());
                    // Enum member access
                    body.kind = ebm::ExpressionKind::ENUM_MEMBER;
                    body.enum_decl(enum_decl_stmt);
                    auto temporary = ctx.state().set_self_ref(std::nullopt);
                    EBMA_CONVERT_EXPRESSION(member_ref, node->member);
                    body.member(member_ref);
                    return {};
                }
                // currently fallback to normal member access
            }
        }
        body.kind = ebm::ExpressionKind::MEMBER_ACCESS;
        EBMA_CONVERT_EXPRESSION(base_ref, node->target);
        if (auto member = ast::as<ast::Ident>(node->member); member && member->usage == ast::IdentUsage::reference_builtin_fn) {
            auto target_type = node->target->expr_type;
            if (auto union_ = ast::as<ast::UnionType>(target_type); union_ && union_->common_type) {
                // a field that only some arms have is used as the array that it is there, as by an index
                target_type = union_->common_type;
            }
            if (auto typ = ast::as<ast::ArrayType>(target_type)) {
                if (member->ident == "length") {
                    // replace type with USIZE
                    MAYBE(type, get_single_type(ebm::TypeKind::USIZE, ctx));
                    body.type = type;
                    body.kind = ebm::ExpressionKind::ARRAY_SIZE;
                    body.array_expr(base_ref);
                    return {};
                }
            }
            else if (auto ident_ = ast::as<ast::IdentType>(node->target->expr_type)) {
                if (auto enum_ = ast::as<ast::EnumType>(ident_->base.lock())) {
                    if (member->ident == "is_defined") {
                        MAYBE(target_expr, ctx.repository().get_expression(base_ref));
                        auto enum_type = target_expr.body.type;
                        body.kind = ebm::ExpressionKind::ENUM_IS_DEFINED;
                        body.target_expr(base_ref);
                        auto scope = ctx.state().set_current_generate_type(GenerateType::Normal);
                        EBMA_CONVERT_STATEMENT(base_stmt, enum_->base.lock());
                        scope.execute();
                        MAYBE(base_enum, ctx.repository().get_statement(base_stmt));
                        MAYBE(enum_decl_ref, base_enum.body.enum_decl());
                        auto enum_decl = enum_decl_ref;
                        ebm::ExpressionRef cond;
                        EBMU_BOOL_TYPE(bool_type);
                        for (auto& m : enum_decl.members.container) {
                            EBM_IDENTIFIER(member, m, enum_type);
                            EBM_ENUM_MEMBER(enum_member, enum_type, base_stmt, member);
                            MAYBE(eq, convert_equal(base_ref, enum_member));
                            if (is_nil(cond)) {
                                cond = eq;
                            }
                            else {
                                EBM_BINARY_OP(or_, ebm::BinaryOp::logical_or, bool_type, cond, eq);
                                cond = or_;
                            }
                        }
                        if (is_nil(cond)) {
                            return unexpect_error("Enum has no members");
                        }
                        body.lowered_expr(ebm::LoweredExpressionRef{cond});
                        return {};
                    }
                }
            }
            return unexpect_error("Unsupported builtin member function '{}' for type '{}'", member->ident, node_type_to_string(node->target->expr_type->node_type));
        }
        auto temporary = ctx.state().set_self_ref(std::nullopt);
        // If the base resolves to an imported module, the member is a generate-type-
        // independent module-level declaration (e.g. a function). Pin to Normal so it is
        // converted/cached once rather than once per Normal/Encode/Decode context
        // (the visited cache is keyed by generate_type).
        GenerateType member_gen = ctx.state().get_current_generate_type();
        {
            MAYBE(base_expr, ctx.repository().get_expression(base_ref));
            if (base_expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
                if (auto wid = base_expr.body.id()) {
                    auto sref = from_weak(*wid);
                    if (!is_nil(sref)) {
                        if (auto st = ctx.repository().get_statement(sref)) {
                            if (st->body.kind == ebm::StatementKind::IMPORT_MODULE) {
                                member_gen = GenerateType::Normal;
                            }
                        }
                    }
                }
            }
        }
        auto member_scope = ctx.state().set_current_generate_type(member_gen);
        ebm::ExpressionRef member_ref;
        {
            // the member alone is not read; the guard is of the whole access (convert_expr)
            const auto _suppress = ctx.state().suppress_guards();
            EBMA_CONVERT_EXPRESSION(member_ref_, node->member);
            member_ref = member_ref_;
        }
        member_scope.execute();
        body.base(base_ref);
        body.member(member_ref);
        return {};
    }

    // The value of a cast like `u8(-2)` or `u8(K)` with `K ::= -2`: 254. Go, C#, Rust and Zig refuse to
    // convert a negative constant to an unsigned type, and an integer of Python or Ruby stays negative.
    static std::optional<std::uint64_t> negative_constant_as_unsigned(const std::shared_ptr<ast::Cast>& node) {
        auto type = ast::as<ast::IntType>(node->expr_type);
        if (!type || type->is_signed || !type->bit_size || *type->bit_size == 0 || *type->bit_size > 64) {
            return std::nullopt;
        }
        const auto value = ast::tool::plain_constant(node->arguments[0]);
        if (!value || *value >= 0) {
            return std::nullopt;
        }
        return std::uint64_t(*value) & (~std::uint64_t(0) >> (64 - *type->bit_size));
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Cast>& node, ebm::ExpressionBody& body) {
        if (node->arguments.size() == 0) {
            body.kind = ebm::ExpressionKind::DEFAULT_VALUE;
            return {};
        }
        if (const auto bits = negative_constant_as_unsigned(node)) {
            if (const auto small = varint(*bits)) {
                body.kind = ebm::ExpressionKind::LITERAL_INT;
                body.int_value(*small);
            }
            else {
                body.kind = ebm::ExpressionKind::LITERAL_INT64;
                body.int64_value(*bits);
            }
            return {};
        }
        MAYBE(is_float_cast, convert_float_cast(node, body));
        if (is_float_cast) {
            return {};
        }
        body.kind = ebm::ExpressionKind::TYPE_CAST;
        EBMA_CONVERT_EXPRESSION(source_expr_ref, node->arguments[0]);
        EBMA_CONVERT_TYPE(source_expr_type_ref, node->arguments[0]->expr_type);
        {
            MAYBE(common, cast_to_common_type(ctx, source_expr_ref, source_expr_type_ref));
            MAYBE(common_type, ctx.repository().get_type(common.second));
            MAYBE(target_type, ctx.repository().get_type(body.type));
            auto common_size = common_type.body.size();
            auto target_size = target_type.body.size();
            if (common_size && target_size && target_size->value() < common_size->value()) {
                source_expr_ref = common.first;
                source_expr_type_ref = common.second;
            }
        }
        ebm::TypeCastDesc type_cast;
        type_cast.source_expr = source_expr_ref;
        type_cast.from_type = source_expr_type_ref;
        MAYBE(cast_kind, ctx.get_type_converter().get_cast_type(body.type, source_expr_type_ref));
        type_cast.cast_kind = cast_kind;
        if (cast_kind == ebm::CastType::FUNCTION_CAST) {
            // find cast function
            type_cast.cast_call({});  // at post transform phase, fill this field
        }
        body.type_cast_desc(type_cast);
        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Range>& node, ebm::ExpressionBody& body) {
        body.kind = ebm::ExpressionKind::RANGE;
        ebm::ExpressionRef start, end;
        if (node->start) {
            EBMA_CONVERT_EXPRESSION(start_ref, node->start);
            start = start_ref;
        }
        if (node->end) {
            EBMA_CONVERT_EXPRESSION(end_ref, node->end);
            end = end_ref;
        }
        body.start(start);
        body.end(end);
        // `a..` and `a..=` are the same
        body.is_inclusive(!is_nil(end) && node->op == ast::BinaryOp::range_inclusive ? 1 : 0);
        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::IOOperation>& node, ebm::ExpressionBody& body) {
        switch (node->method) {
            case ast::IOMethod::input_get:
            case ast::IOMethod::input_peek:
            case ast::IOMethod::input_offset:
            case ast::IOMethod::input_bit_offset:
            case ast::IOMethod::input_remain:
            case ast::IOMethod::output_put: {
                if (!ctx.state().get_format_encode_decode(ctx.state().get_current_node())) {
                    std::string name = ast::to_string(node->method);  // input_bit_offset for input.bit_offset
                    if (auto separator = name.find('_'); separator != std::string::npos) {
                        name[separator] = '.';
                    }
                    return unexpect_error(
                        "{} in a function that is not in a format is not supported: the function has no input or output; "
                        "move the function into the format, or give it the value as an argument",
                        name);
                }
                break;
            }
            default:
                break;
        }
        switch (node->method) {
            case ast::IOMethod::input_get:
            case ast::IOMethod::input_peek: {
                body.kind = ebm::ExpressionKind::READ_DATA;
                EBMA_CONVERT_TYPE(type_ref, node->expr_type);
                EBM_DEFAULT_VALUE(default_, type_ref);
                EBM_DEFINE_ANONYMOUS_VARIABLE(var, type_ref, default_);
                body.target_stmt(var_def);
                MAYBE(decode_info, ctx.get_decoder_converter().decode_field_type(node->expr_type, var, nullptr, ctx.state().get_current_function_id()));
                if (node->method == ast::IOMethod::input_peek) {
                    auto read_data = decode_info.read_data();
                    if (auto checked = decode_info.block()) {  // the read comes after the checks of its length
                        read_data = ctx.repository().get_statement(checked->container.back())->body.read_data();
                    }
                    if (!read_data) {
                        return unexpect_error("input.peek did not become a read");
                    }
                    read_data->attribute.is_peek(true);
                }
                EBMA_ADD_STATEMENT(io_statement_ref, std::move(decode_info));
                body.io_statement(io_statement_ref);
                if (ctx.state().should_hoist_all()) {
                    // a check may use the value too: it is read once, in front of the statement
                    EBMA_ADD_EXPR(value, std::move(body));
                    MAYBE(variable, hoist_value(ctx, value));
                    MAYBE(variable_expr, ctx.repository().get_expression(variable));
                    body = variable_expr.body;
                }
                break;
            }
            case ast::IOMethod::output_put: {
                body.kind = ebm::ExpressionKind::WRITE_DATA;
                EBMA_CONVERT_EXPRESSION(output, node->arguments[0]);
                body.target_expr(output);
                MAYBE(encode_info, ctx.get_encoder_converter().encode_field_type(node->arguments[0]->expr_type, output, nullptr, ctx.state().get_current_function_id()));
                EBMA_ADD_STATEMENT(io_statement_ref, std::move(encode_info));
                body.io_statement(io_statement_ref);
                break;
            }
            case ast::IOMethod::input_offset:
            case ast::IOMethod::input_bit_offset: {
                body.kind = ebm::ExpressionKind::GET_STREAM_OFFSET;
                MAYBE(current_encdec, ctx.state().get_format_encode_decode(ctx.state().get_current_node()));
                if (ctx.state().get_current_generate_type() == GenerateType::Decode) {
                    // decoding reads its own input
                    body.io_ref(current_encdec.decoder_input_def);
                    body.stream_type(ebm::StreamType::INPUT);
                }
                else if (ctx.state().get_current_generate_type() == GenerateType::Encode) {
                    // What input.offset means while encoding is not decided. The position in
                    // the encoder's own output is what the backends already produce (they
                    // use the stream of the function they are in), so keep that.
                    body.io_ref(current_encdec.encoder_input_def);
                    body.stream_type(ebm::StreamType::OUTPUT);
                }
                else {
                    // other generate types keep the encoder's stream, as before
                    body.io_ref(current_encdec.encoder_input_def);
                    body.stream_type(ebm::StreamType::OUTPUT);
                }
                body.unit(node->method == ast::IOMethod::input_bit_offset ? ebm::SizeUnit::BIT_FIXED : ebm::SizeUnit::BYTE_FIXED);
                if (node->method == ast::IOMethod::input_offset) {
                    ctx.state().get_current_io_input_desc().has_absolute_offset(true);
                }
                else {
                    ctx.state().get_current_io_input_desc().has_bit_offset(true);
                }
                ctx.state().need_propagate_io_input_desc();
                break;
            }
            case ast::IOMethod::input_remain: {
                body.kind = ebm::ExpressionKind::GET_REMAINING_BYTES;
                body.stream_type(ebm::StreamType::INPUT);
                MAYBE(current_encdec, ctx.state().get_format_encode_decode(ctx.state().get_current_node()));
                if (ctx.state().get_current_generate_type() == GenerateType::Decode) {
                    // decoding reads its own input
                    body.io_ref(current_encdec.decoder_input_def);
                }
                else if (ctx.state().get_current_generate_type() == GenerateType::Encode) {
                    body.io_ref(current_encdec.decoder_input_def);
                }
                else {
                    // other generate types keep the encoder's stream, as before
                    body.io_ref(current_encdec.encoder_input_def);
                }
                break;
            }
            case ast::IOMethod::input_subrange: {
                return unexpect_error("not implemented yet: {}", ast::to_string(node->method));
            }
            case ast::IOMethod::config_endian_big:
            case ast::IOMethod::config_bit_order_msb:
            case ast::IOMethod::config_endian_little:
            case ast::IOMethod::config_bit_order_lsb:
            case ast::IOMethod::config_endian_native: {
                // Selector constants for `input.endian = <expr>` / `input.bit_order = <expr>`.
                // A constant assignment never reaches here: typing_specify_order folds it into
                // SpecifyOrder::order_value, which convert_statement_impl(ast::SpecifyOrder)
                // reads directly. This path is for the dynamic form, e.g. elf.bgn's
                // `endian == Endian.LittleEndian ? config.endian.little : config.endian.big`.
                //
                // The values must match src/core/ast/tool/eval.h, which is what produced
                // order_value on the folded path, and what Expression_IS_LITTLE_ENDIAN
                // compares the lowered endian variable against (1 == little).
                std::uint64_t selector = 0;  // big / msb
                if (node->method == ast::IOMethod::config_endian_little || node->method == ast::IOMethod::config_bit_order_lsb) {
                    selector = 1;
                }
                else if (node->method == ast::IOMethod::config_endian_native) {
                    selector = 2;
                }
                // Fixed width so both arms of a conditional selector share a type. The
                // narrowest type per value would make 0 and 1 u1 but 2 u2.
                EBMU_U8(selector_type);
                body = get_int_literal_body(selector_type, selector);
                break;
            }
            default: {
                return unexpect_error("Unhandled IOMethod: {}", ast::to_string(node->method));
            }
        }
        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Paren>& node, ebm::ExpressionBody& body) {
        expected<void> result = unexpect_error("Expected expression inside parentheses, got {}", node_type_to_string(node->expr->node_type));
        brgen::ast::visit(ast::cast_to<ast::Node>(node->expr), [&](auto&& n) {
            using T = typename futils::helper::template_instance_of_t<std::decay_t<decltype(n)>, std::shared_ptr>::template param_at<0>;
            if constexpr (std::is_base_of_v<ast::Expr, T>) {
                result = convert_expr_impl(n, body);
            }
            else {
                result = unexpect_error("Expected expression inside parentheses, got {}", node_type_to_string(node->expr->node_type));
            }
        });
        return result;
    }

    expected<void> convert_conditional_statement(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node, ebm::ExpressionBody& body) {
        body.kind = ebm::ExpressionKind::CONDITIONAL_STATEMENT;
        EBM_DEFAULT_VALUE(default_, body.type);
        EBM_DEFINE_ANONYMOUS_VARIABLE(var, body.type, default_);
        body.target_stmt(var_def);

        const auto _defer = ctx.state().set_current_yield_statement(var_def);

        if (ctx.state().should_hoist_all()) {
            // the condition is evaluated where the expression is
            ctx.state().set_pending_guard_scope(ctx.state().get_guard_scope());
        }
        EBMA_CONVERT_STATEMENT(conditional_stmt_ref, node);
        body.conditional_stmt(conditional_stmt_ref);
        if (ctx.state().is_in_order() && ctx.state().can_hoist() && has_changing_call(ctx, node)) {
            EBMA_ADD_EXPR(value, ebm::ExpressionBody(body));
            MAYBE(variable, hoist_value(ctx, value));
            MAYBE(variable_expr, ctx.repository().get_expression(variable));
            body = variable_expr.body;
        }

        return {};
    }

    // The value of a condition made only of literals and of `::=` constants (a bool or an integer,
    // compared as numbers, not in a type of the target). nullopt when any part is not one.
    struct ConstantCondition {
        bool is_bool = false;
        bool boolean = false;
        __int128 integer = 0;
    };

    static std::optional<ConstantCondition> constant_condition(const std::shared_ptr<ast::Expr>& e, size_t depth = 0) {
        if (!e || depth > 64) {
            return std::nullopt;
        }
        if (auto value = ast::tool::plain_constant(e)) {
            return ConstantCondition{.integer = *value};
        }
        if (auto lit = ast::as<ast::BoolLiteral>(e)) {
            return ConstantCondition{.is_bool = true, .boolean = lit->value};
        }
        if (ast::as<ast::If>(e) || ast::as<ast::Match>(e)) {
            auto value = constant_arm_value(e, depth + 1);
            return value ? constant_condition(value, depth + 1) : std::nullopt;
        }
        if (auto paren = ast::as<ast::Paren>(e)) {
            return constant_condition(paren->expr, depth + 1);
        }
        if (auto identity = ast::as<ast::Identity>(e)) {
            return constant_condition(identity->expr, depth + 1);
        }
        if (auto constant = ast::tool::imported_constant(e)) {
            return constant_condition(constant, depth + 1);
        }
        if (ast::as<ast::Ident>(e)) {
            auto found = ast::tool::lookup_base(ast::cast_to<ast::Ident>(e));
            auto def = found ? ast::as<ast::Binary>(found->first->base.lock()) : nullptr;
            if (!def || def->op != ast::BinaryOp::const_assign) {
                return std::nullopt;
            }
            return constant_condition(def->right, depth + 1);
        }
        if (auto unary = ast::as<ast::Unary>(e); unary && unary->op == ast::UnaryOp::not_) {
            auto value = constant_condition(unary->expr, depth + 1);
            if (!value || !value->is_bool) {
                return std::nullopt;
            }
            return ConstantCondition{.is_bool = true, .boolean = !value->boolean};
        }
        auto binary = ast::as<ast::Binary>(e);
        if (!binary) {
            return std::nullopt;
        }
        auto left = constant_condition(binary->left, depth + 1);
        auto right = left ? constant_condition(binary->right, depth + 1) : std::nullopt;
        if (!right || left->is_bool != right->is_bool) {
            return std::nullopt;
        }
        auto result = [](bool b) { return ConstantCondition{.is_bool = true, .boolean = b}; };
        switch (binary->op) {
            case ast::BinaryOp::logical_and:
                return left->is_bool ? std::optional(result(left->boolean && right->boolean)) : std::nullopt;
            case ast::BinaryOp::logical_or:
                return left->is_bool ? std::optional(result(left->boolean || right->boolean)) : std::nullopt;
            case ast::BinaryOp::equal:
                return result(left->is_bool ? left->boolean == right->boolean : left->integer == right->integer);
            case ast::BinaryOp::not_equal:
                return result(left->is_bool ? left->boolean != right->boolean : left->integer != right->integer);
            case ast::BinaryOp::less:
                return left->is_bool ? std::nullopt : std::optional(result(left->integer < right->integer));
            case ast::BinaryOp::less_or_eq:
                return left->is_bool ? std::nullopt : std::optional(result(left->integer <= right->integer));
            case ast::BinaryOp::grater:
                return left->is_bool ? std::nullopt : std::optional(result(left->integer > right->integer));
            case ast::BinaryOp::grater_or_eq:
                return left->is_bool ? std::nullopt : std::optional(result(left->integer >= right->integer));
            default:
                return std::nullopt;
        }
    }

    // The value of a block that is only `value` (an implicit yield), else nullptr.
    static std::shared_ptr<ast::Expr> only_yielded_value(const std::shared_ptr<ast::Node>& block) {
        std::shared_ptr<ast::Node> only;
        if (auto scoped = ast::as<ast::ScopedStatement>(block)) {
            only = scoped->statement;
        }
        else if (auto indent = ast::as<ast::IndentBlock>(block)) {
            for (auto& element : indent->elements) {
                if (ast::as<ast::Comment>(element) || ast::as<ast::CommentGroup>(element)) {
                    continue;
                }
                if (only) {
                    return nullptr;
                }
                only = element;
            }
        }
        auto yield = ast::as<ast::ImplicitYield>(only);
        return yield ? yield->expr : nullptr;
    }

    // Whether the case `branch` of a match on `value` is taken. nullopt when it is not known.
    static std::optional<bool> constant_match_case(const std::optional<ConstantCondition>& value, const std::shared_ptr<ast::Expr>& branch) {
        auto case_ = branch;
        while (auto identity = ast::as<ast::Identity>(case_)) {
            case_ = identity->expr;
        }
        if (auto range = ast::as<ast::Range>(case_)) {
            if (!value || value->is_bool) {
                return std::nullopt;
            }
            std::optional<ConstantCondition> start, end;
            if (range->start && !(start = constant_condition(range->start))) {
                return std::nullopt;
            }
            if (range->end && !(end = constant_condition(range->end))) {
                return std::nullopt;
            }
            if ((start && start->is_bool) || (end && end->is_bool)) {
                return std::nullopt;
            }
            const bool above = !start || start->integer <= value->integer;
            const bool below = !end || (range->op == ast::BinaryOp::range_inclusive ? value->integer <= end->integer : value->integer < end->integer);
            return above && below;
        }
        auto case_value = constant_condition(case_);
        if (!case_value) {
            return std::nullopt;
        }
        if (!value) {  // `match:` without a value: each case is a condition
            return case_value->is_bool ? std::optional(case_value->boolean) : std::nullopt;
        }
        if (case_value->is_bool != value->is_bool) {
            return std::nullopt;
        }
        return value->is_bool ? case_value->boolean == value->boolean : case_value->integer == value->integer;
    }

    // The value an if or a match of constants takes: the one value of the arm its constant
    // conditions choose. nullptr when a condition is not a constant, the chosen arm does more than
    // give a value, or no arm is chosen. Only the choice is made here: the value is converted as it
    // is written, so its arithmetic stays that of the generated code.
    std::shared_ptr<ast::Expr> constant_arm_value(const std::shared_ptr<ast::Node>& node, size_t depth) {
        if (depth > 64) {
            return nullptr;
        }
        if (auto if_ = ast::as<ast::If>(node)) {
            auto cond = constant_condition(if_->cond, depth + 1);
            if (!cond || !cond->is_bool) {
                return nullptr;
            }
            if (cond->boolean) {
                return only_yielded_value(if_->then);
            }
            if (ast::as<ast::If>(if_->els)) {
                return constant_arm_value(if_->els, depth + 1);
            }
            return if_->els ? only_yielded_value(if_->els) : nullptr;
        }
        auto match = ast::as<ast::Match>(node);
        if (!match || match->trial_match) {
            return nullptr;
        }
        std::optional<ConstantCondition> value;
        if (match->cond) {
            if (!(value = constant_condition(match->cond, depth + 1))) {
                return nullptr;
            }
        }
        for (auto& branch : match->branch) {
            auto taken = constant_match_case(value, branch->cond);
            if (!taken) {
                return nullptr;
            }
            if (*taken) {
                return only_yielded_value(branch->then);
            }
        }
        return nullptr;
    }

    // An if or a match of constants is the value of its chosen arm (in the type of the if or match),
    // so a constant of the file that is one is an expression, not statements.
    static expected<bool> convert_constant_arm(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node, ebm::ExpressionBody& body) {
        auto value = constant_arm_value(node);
        if (!value) {
            return false;
        }
        EBMA_CONVERT_EXPRESSION(value_ref, value);
        MAYBE(value_expr, ctx.repository().get_expression(value_ref));
        EBM_CAST(casted, body.type, value_expr.body.type, value_ref);
        MAYBE(casted_expr, ctx.repository().get_expression(casted));
        body = casted_expr.body;
        return true;
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::If>& node, ebm::ExpressionBody& body) {
        MAYBE(folded, convert_constant_arm(ctx, node, body));
        if (folded) {
            return {};
        }
        return convert_conditional_statement(ctx, node, body);
    }
    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Match>& node, ebm::ExpressionBody& body) {
        MAYBE(folded, convert_constant_arm(ctx, node, body));
        if (folded) {
            return {};
        }
        return convert_conditional_statement(ctx, node, body);
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::CharLiteral>& node, ebm::ExpressionBody& body) {
        body.kind = ebm::ExpressionKind::LITERAL_CHAR;
        MAYBE(value, varint(static_cast<std::uint32_t>(node->code)));
        body.char_value(value);
        return {};
    }

    expected<ebm::ExpressionBody> make_conditional(ConverterContext& ctx, ebm::TypeRef type, ebm::ExpressionRef cond, ebm::ExpressionRef then, ebm::ExpressionRef els) {
        ebm::ExpressionBody body;
        body.type = type;
        body.kind = ebm::ExpressionKind::CONDITIONAL;
        // reusing cast insertion logic TODO(on-keyday): change name of function?
        MAYBE(casted, insert_binary_op_cast(ctx, ebm::BinaryOp::add, type, then, els));
        then = casted.first;
        els = casted.second;
        body.condition(cond);
        body.then(then);
        body.else_(els);

        // lowered
        EBM_DEFAULT_VALUE(default_, body.type);
        EBM_DEFINE_ANONYMOUS_VARIABLE(yielded_value, body.type, default_);
        EBM_IDENTIFIER(temp_var, yielded_value_def, body.type);
        ebm::StatementBody lowered_body;
        lowered_body.kind = ebm::StatementKind::YIELD;
        lowered_body.target(temp_var);
        lowered_body.value(then);
        EBMA_ADD_STATEMENT(yield_then, std::move(lowered_body));
        lowered_body.kind = ebm::StatementKind::YIELD;
        lowered_body.target(temp_var);
        lowered_body.value(els);
        EBMA_ADD_STATEMENT(yield_els, std::move(lowered_body));
        EBM_IF_STATEMENT(cond_stmt, cond, yield_then, yield_els);
        ebm::ExpressionBody lowered_expr;
        lowered_expr.type = body.type;
        lowered_expr.kind = ebm::ExpressionKind::CONDITIONAL_STATEMENT;
        lowered_expr.target_stmt(yielded_value_def);
        lowered_expr.conditional_stmt(cond_stmt);
        EBMA_ADD_EXPR(low_expr, std::move(lowered_expr));
        body.lowered_expr(ebm::LoweredExpressionRef{low_expr});
        return body;
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Cond>& node, ebm::ExpressionBody& body) {
        EBMA_CONVERT_EXPRESSION(cond, node->cond);
        MAYBE(then, convert_conditional_operand(ctx, node->cond, cond, node->then, true));
        MAYBE(els, convert_conditional_operand(ctx, node->cond, cond, node->els, false));
        MAYBE(body_, make_conditional(ctx, body.type, cond, then, els));
        body = std::move(body_);

        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::OrCond>& node, ebm::ExpressionBody& body) {
        body.kind = ebm::ExpressionKind::OR_COND;
        ebm::Expressions conds;
        for (auto& cond : node->conds) {
            EBMA_CONVERT_EXPRESSION(c, cond);
            append(conds, c);
        }
        body.or_cond(std::move(conds));
        return {};
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Expr>& node, ebm::ExpressionBody& body) {
        return unexpect_error("expr not implemented yet: {}", node_type_to_string(node->node_type));
    }

    expected<ebm::ExpressionRef> convert_equal_impl(ConverterContext& ctx, ebm::ExpressionRef a, ebm::ExpressionRef b, ebm::Expression& A, ebm::Expression& B) {
        EBMU_BOOL_TYPE(bool_type);
        if (A.body.kind != B.body.kind) {  // to prevent expression like 0..1 == 1..0
            if (auto start_ = A.body.start()) {
                auto end_ = A.body.end();
                auto start = *start_;
                auto end = *end_;
                const auto end_op = *A.body.is_inclusive() ? ebm::BinaryOp::less_or_eq : ebm::BinaryOp::less;
                if (is_nil(start) && is_nil(end)) {
                    EBM_BOOL_LITERAL(true_, true);
                    return true_;
                }
                // Not every language has an order for the values of an enum, so compare
                // the integers.
                auto compared = b;
                MAYBE(value_type, ctx.repository().get_type(B.body.type));
                if (auto enum_base = value_type.body.base_type(); enum_base && value_type.body.kind == ebm::TypeKind::ENUM && !is_nil(*enum_base)) {
                    const ebm::TypeRef int_type = *enum_base;
                    auto to_int = [&](ebm::ExpressionRef expr) -> expected<ebm::ExpressionRef> {
                        MAYBE(source, ctx.repository().get_expression(expr));
                        EBM_CAST(casted, int_type, source.body.type, expr);
                        return casted;
                    };
                    MAYBE(int_value, to_int(b));
                    compared = int_value;
                    if (!is_nil(start)) {
                        MAYBE(int_start, to_int(start));
                        start = int_start;
                    }
                    if (!is_nil(end)) {
                        MAYBE(int_end, to_int(end));
                        end = int_end;
                    }
                }
                ebm::ExpressionRef ref;
                if (!is_nil(start)) {
                    EBM_BINARY_OP(greater, ebm::BinaryOp::less_or_eq, bool_type, start, compared);
                    ref = greater;
                }
                if (!is_nil(end)) {
                    EBM_BINARY_OP(greater, end_op, bool_type, compared, end);
                    if (!is_nil(ref)) {
                        EBM_BINARY_OP(and_, ebm::BinaryOp::logical_and, bool_type, ref, greater);
                        ref = and_;
                    }
                    else {
                        ref = greater;
                    }
                }
                // Keep the range-membership meaning in the IR (RANGE_EQUAL) with the
                // expanded a<=x && x<=b (x<b for `a..b`) stashed in lowered_expr (see ADR; backends may
                // emit a native range check or fall back to the lowered form).
                EBM_RANGE_EQUAL(range_eq, bool_type, b, a, ref);
                return range_eq;
            }
            else if (auto start = B.body.start()) {
                return convert_equal_impl(ctx, b, a, B, A);
            }
            else if (auto or_cond = A.body.or_cond()) {
                ebm::ExpressionRef cond;
                for (auto& or_ : or_cond->container) {
                    MAYBE(eq, ctx.get_expression_converter().convert_equal(or_, b));
                    if (is_nil(cond)) {
                        cond = eq;
                    }
                    else {
                        EBM_BINARY_OP(ored, ebm::BinaryOp::logical_or, bool_type, cond, eq);
                        cond = ored;
                    }
                }
                return cond;
            }
            else if (auto end = B.body.or_cond()) {
                return convert_equal_impl(ctx, b, a, B, A);
            }
        }
        EBM_BINARY_OP(eq, ebm::BinaryOp::equal, bool_type, a, b);
        return eq;
    }

    expected<ebm::ExpressionRef> ExpressionConverter::convert_equal(ebm::ExpressionRef a, ebm::ExpressionRef b) {
        MAYBE(A, ctx.repository().get_expression(a));
        MAYBE(B, ctx.repository().get_expression(b));
        return convert_equal_impl(ctx, a, b, A, B);
    }

    expected<ebm::ExpressionRef> ExpressionConverter::convert_condition_without_target(ebm::ExpressionRef cond) {
        // The condition is already a boolean expression, but the children of an OR_COND (`a, b =>`,
        // or the branches in front of a field, which can be such lists again) have to be joined
        // here, and `..` is always true. Backends emit neither: they have a meaning only as an
        // operand of convert_equal.
        MAYBE(expr, ctx.repository().get_expression(cond));
        if (expr.body.kind == ebm::ExpressionKind::RANGE) {
            if (!is_nil(*expr.body.start()) || !is_nil(*expr.body.end())) {
                return unexpect_error("a range cannot be the condition of a match without a target");
            }
            EBM_BOOL_LITERAL(true_, true);
            return true_;
        }
        if (expr.body.kind != ebm::ExpressionKind::OR_COND) {
            return cond;
        }
        auto children = expr.body.or_cond()->container;  // copy: adding objects may relocate the repository
        EBMU_BOOL_TYPE(bool_type);
        ebm::ExpressionRef joined;
        for (auto& child : children) {
            MAYBE(child_cond, convert_condition_without_target(child));
            if (is_nil(joined)) {
                joined = child_cond;
            }
            else {
                EBM_BINARY_OP(ored, ebm::BinaryOp::logical_or, bool_type, joined, child_cond);
                joined = ored;
            }
        }
        return joined;
    }

    // Whether the types are the same as written: also the sign and the byte order. This is the rule
    // of nast (`equivalent`); ast::tool::equal_type takes i8 and u8, or ul16 and u16, as the same.
    static bool same_written_type(std::shared_ptr<ast::Type> a, std::shared_ptr<ast::Type> b) {
        auto unwrap = [](std::shared_ptr<ast::Type> t) {
            while (auto ident = ast::as<ast::IdentType>(t)) {
                auto base = ident->base.lock();
                if (!base) {
                    break;
                }
                t = base;
            }
            return t;
        };
        a = unwrap(a);
        b = unwrap(b);
        if (!a || !b || a->node_type != b->node_type) {
            return false;
        }
        if (a == b) {
            return true;
        }
        if (auto x = ast::as<ast::IntType>(a)) {
            auto y = ast::as<ast::IntType>(b);
            return x->bit_size == y->bit_size && x->is_signed == y->is_signed && x->endian == y->endian;
        }
        if (auto x = ast::as<ast::FloatType>(a)) {
            auto y = ast::as<ast::FloatType>(b);
            return x->bit_size == y->bit_size && x->endian == y->endian;
        }
        if (auto x = ast::as<ast::EnumType>(a)) {
            return x->base.lock() == ast::as<ast::EnumType>(b)->base.lock();
        }
        if (auto x = ast::as<ast::ArrayType>(a)) {
            auto y = ast::as<ast::ArrayType>(b);
            if (!same_written_type(x->element_type, y->element_type)) {
                return false;
            }
            if (x->length_value || y->length_value) {
                return x->length_value == y->length_value;
            }
            auto to_the_end = [](const std::shared_ptr<ast::Expr>& length) {
                auto range = ast::as<ast::Range>(strip_paren(length));
                return range && !range->start && !range->end;
            };
            return (to_the_end(x->length) && to_the_end(y->length)) || same_ast(x->length, y->length);
        }
        return ast::as<ast::BoolType>(a) != nullptr;
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Available>& node, ebm::ExpressionBody& body) {
        body.kind = ebm::ExpressionKind::AVAILABLE;
        // Look at the AST shape BEFORE EBM conversion: bare `available(field)`
        // (target = Ident) needs no rebase of the gating condition, while
        // qualified `available(a.b.field)` (target = MemberAccess with a
        // non-SELF base) does. After EBMA_CONVERT_EXPRESSION the Ident gets
        // auto-rebased into a MEMBER_ACCESS chain too, so checking the
        // converted target's kind would over-fire for the bare case --
        // setting additional_base spuriously and then `on_available_check
        // = true` which skips parent-scope Ident rebase inside the lowered
        // gating condition (`header.flag.padding` ends up under the variant
        // path instead of root). See [[feedback_hook_existence_check_procedure]]:
        // verify the AST kind, not the post-conversion shape.
        bool target_is_qualified_access =
            ast::as<ast::MemberAccess>(node->target) != nullptr;
        ebm::ExpressionRef target;
        {
            // available(x) does not read x
            const auto _suppress = ctx.state().suppress_guards();
            EBMA_CONVERT_EXPRESSION(target_, node->target);
            target = target_;
        }
        body.target_expr(target);
        ebm::ExpressionRef additional_base;
        if (target_is_qualified_access) {
            if (auto member = ctx.repository().get_expression(target)) {
                if (member->body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
                    auto base_ref = *member->body.base();
                    if (auto base = ctx.repository().get_expression(base_ref)) {
                        if (base->body.kind != ebm::ExpressionKind::SELF) {
                            additional_base = base_ref;
                        }
                    }
                }
            }
        }
        // The answer would always be false, so it is a mistake
        auto no_such_type = [&]() {
            return unexpect_error("{}:{}: available(...) asks for a type that the field never has; write the type as it is in the declaration, with its sign and byte order",
                                  ctx.state().get_source_file(node->loc.file), node->loc.line);
        };
        bool found_type = false;
        EBMU_BOOL_TYPE(bool_type);
        EBM_BOOL_LITERAL(true_, true);
        EBM_BOOL_LITERAL(false_, false);
        const auto _union_read = ctx.state().set_union_read(node->target);
        if (auto typ = ast::as<ast::UnionType>(node->target->expr_type)) {
            // A branch whose field is the field of another match (or if) in it has the
            // field only if that one has it.
            std::function<expected<ebm::ExpressionRef>(const std::shared_ptr<ast::UnionType>&)> lower_union = [&](const std::shared_ptr<ast::UnionType>& typ) -> expected<ebm::ExpressionRef> {
                ebm::ExpressionRef base_cond;
                if (auto b = typ->cond.lock()) {
                    EBMA_CONVERT_EXPRESSION(cond, b);
                    base_cond = cond;
                }
                struct LCond {
                    ebm::ExpressionRef cond;
                    ebm::ExpressionRef then;
                };

                std::vector<LCond> conds;
                for (auto& c : typ->candidates) {
                    auto expr = c->cond.lock();
                    EBMA_CONVERT_EXPRESSION(cond, expr);
                    if (!is_nil(base_cond)) {
                        MAYBE(eq, convert_equal(base_cond, cond));
                        cond = eq;
                    }
                    else {
                        MAYBE(joined, convert_condition_without_target(cond));
                        cond = joined;
                    }
                    auto then = false_;
                    if (auto field = ast::as<ast::Field>(c->field.lock())) {
                        // `available(x, u8)` asks for the branches where x is a u8
                        if (!node->expected_type || same_written_type(field->field_type, node->expected_type)) {
                            then = true_;
                            found_type = true;
                        }
                        if (ast::as<ast::UnionType>(field->field_type)) {
                            MAYBE(nested_expr, lower_union(ast::cast_to<ast::UnionType>(field->field_type)));
                            then = nested_expr;
                        }
                    }
                    conds.push_back(LCond{cond, then});
                }
                ebm::ExpressionRef else_ = false_;
                for (auto& cond : conds | std::views::reverse) {
                    MAYBE(conditional, make_conditional(ctx, bool_type, cond.cond, cond.then, else_));
                    EBMA_ADD_EXPR(ref, std::move(conditional));
                    else_ = ref;
                }
                return else_;
            };
            auto make_lowered_expr = [&]() -> expected<void> {
                MAYBE(lowered, lower_union(ast::cast_to<ast::UnionType>(node->target->expr_type)));
                body.lowered_expr(ebm::LoweredExpressionRef{lowered});
                return {};
            };
            if (!is_nil(additional_base)) {
                auto self_ = ctx.state().set_format_self_ref(additional_base);
                auto available_ = ctx.state().set_on_available_check(true);
                MAYBE_VOID(ok, make_lowered_expr());
            }
            else {
                MAYBE_VOID(ok, make_lowered_expr());
            }
            if (node->expected_type && !found_type) {
                return no_such_type();
            }
        }
        else {
            if (node->expected_type && !same_written_type(node->target->expr_type, node->expected_type)) {
                return no_such_type();
            }
            EBM_BOOL_LITERAL(result, true);
            body.lowered_expr(ebm::LoweredExpressionRef{result});
        }
        return {};
    }

    // ADR 0034: resolve the callee's parameter list so each argument can be tagged with
    // the PARAMETER_DECL it is passed to. Returns nullopt when the callee isn't a plain
    // function/method reference (codegen then falls back to passing by value).
    //
    // Only for callees we know nothing about but the expression - i.e. a user-written
    // ast::Call. It reads the callee's FUNCTION_DECL out of the repository, so it fails
    // outright (not nullopt) if that statement is still being converted; see the
    // INVARIANT note on convert_statement in statement.cpp. Do not call it from a site
    // that already holds the params: the synthesized encode/decode calls in encode.cpp /
    // decode.cpp take them from ConverterState::format_encode_decode instead, which is
    // populated up front and therefore works on cyclic type graphs too.
    expected<std::optional<std::vector<ebm::StatementRef>>> resolve_callee_params(ConverterContext& ctx, ebm::ExpressionRef callee) {
        MAYBE(ce, ctx.repository().get_expression(callee));
        ebm::ExpressionRef fn_ident = callee;
        if (ce.body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
            MAYBE(m, ce.body.member());
            fn_ident = m;
        }
        MAYBE(fe, ctx.repository().get_expression(fn_ident));
        if (fe.body.kind != ebm::ExpressionKind::IDENTIFIER) {
            return std::optional<std::vector<ebm::StatementRef>>{};
        }
        MAYBE(wid, fe.body.id());
        // the body of the function can be in the middle of its conversion, or postponed
        if (auto declared = ctx.state().get_function_params(from_weak(wid))) {
            return std::optional<std::vector<ebm::StatementRef>>{*declared};
        }
        MAYBE(fst, ctx.repository().get_statement(from_weak(wid)));
        if (fst.body.kind != ebm::StatementKind::FUNCTION_DECL) {
            return std::optional<std::vector<ebm::StatementRef>>{};
        }
        MAYBE(fd, fst.body.func_decl());
        std::vector<ebm::StatementRef> params;
        params.reserve(fd.params.container.size());
        for (auto& p : fd.params.container) {
            params.push_back(p);
        }
        return params;
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::Call>& node, ebm::ExpressionBody& body) {
        body.kind = ebm::ExpressionKind::CALL;
        ebm::CallDesc call;
        auto after = [&](size_t i) {
            return std::any_of(node->arguments.begin() + i, node->arguments.end(), [&](auto& arg) { return has_changing_call(ctx, arg); });
        };
        auto called = called_function(node->callee);
        auto member = ast::as<ast::MemberAccess>(strip_paren(node->callee));
        auto operands = node->arguments;
        if (member) {
            operands.push_back(member->target);
        }
        const bool is_method = called && ast::as<ast::Format>(called->belong.lock());
        const auto _order = ctx.state().set_in_order(ctx.state().is_in_order() || needs_order(ctx, operands, is_method && after(0)));
        SettledIndices settled(ctx.state());
        if (member && after(0)) {
            MAYBE_VOID(ok, settle_place(ctx, member->target, settled));
        }
        EBMA_CONVERT_EXPRESSION(callee, node->callee);
        call.callee = callee;
        MAYBE(callee_params, resolve_callee_params(ctx, callee));
        std::size_t arg_idx = 0;
        for (const auto& arg : node->arguments) {
            EBMA_CONVERT_EXPRESSION(arg_value, arg);
            MAYBE(arg_ref, keep_before(ctx, arg, arg_value, after(arg_idx + 1)));
            MAYBE(expr, ctx.repository().get_expression(arg_ref));
            ebm::StatementRef param_ref{};
            if (callee_params.has_value() && arg_idx < callee_params->size()) {
                param_ref = (*callee_params)[arg_idx];
            }
            EBM_AS_ARG_PARAM(as_arg, expr.body.type, arg_ref, param_ref);
            append(call.arguments, as_arg);
            ++arg_idx;
        }
        body.call_desc(std::move(call));
        if (ctx.state().is_statement_call(node.get())) {
            return {};
        }
        if (called && ctx.state().get_fail_reason(called.get())) {
            return hoist_failing_call(ctx, node, called, body);
        }
        const bool moves = ctx.state().is_in_order() && ctx.state().can_hoist() && is_changing_call(ctx, node);
        if ((ctx.state().should_hoist_all() || moves) && !ast::as<ast::VoidType>(node->expr_type)) {
            const auto type = body.type;
            EBMA_ADD_EXPR(value, std::move(body));
            MAYBE(variable, hoist_value(ctx, value));
            MAYBE(variable_expr, ctx.repository().get_expression(variable));
            body = variable_expr.body;
        }
        return {};
    }

}  // namespace ebmgen
