/*license*/
#include "float.hpp"
#include <bit>
#include <cmath>
#include <core/ast/tool/constant.h>
#include <core/ast/tool/ident.h>
#include <core/ast/tool/source_text.h>
#include <core/ast/traverse.h>
#include <limits>
#include "../guard_message.hpp"
#include "helper.hpp"

namespace ebmgen {
    namespace {
        // the smallest number that becomes infinite in a float of this width: the maximum and half a step
        double overflow_of(size_t width) {
            return width == 16 ? 65520.0 : std::ldexp(33554431.0, 103);  // 2^128 - 2^103
        }

        bool is_float_width(size_t width) {
            return width == 16 || width == 32 || width == 64;
        }

        double value_of_bits(std::uint64_t bits, size_t width) {
            switch (width) {
                case 32:
                    return std::bit_cast<float>(std::uint32_t(bits));
                case 64:
                    return std::bit_cast<double>(bits);
                default: {
                    const auto fraction = double(bits & 0x3ff);
                    const auto exponent = int(bits >> 10 & 0x1f);
                    const double magnitude = exponent == 0x1f ? (fraction == 0 ? std::numeric_limits<double>::infinity() : std::numeric_limits<double>::quiet_NaN())
                                             : exponent == 0  ? std::ldexp(fraction, -24)
                                                              : std::ldexp(1024 + fraction, exponent - 25);
                    return bits >> 15 & 1 ? -magnitude : magnitude;
                }
            }
        }

        size_t float_width(const std::shared_ptr<ast::Expr>& expr) {
            auto type = ast::as<ast::FloatType>(expr->expr_type);
            return type && type->bit_size ? *type->bit_size : 0;
        }

        // a constant of the type f64
        expected<ebm::ExpressionRef> f64_literal(ConverterContext& ctx, double value) {
            MAYBE(f64_type, float_type(ctx, 64));
            EBMU_UINT_TYPE(u64_t, 64);
            EBM_AST_EXPRESSION(bits, get_int_literal_body, u64_t, std::bit_cast<std::uint64_t>(value));
            EBMA_ADD_EXPR(literal, make_cast(f64_type, u64_t, bits, ebm::CastType::INT_TO_FLOAT_BIT));
            return literal;
        }

        expected<ebm::ExpressionRef> to_f64(ConverterContext& ctx, ebm::ExpressionRef value, ebm::TypeRef value_type) {
            MAYBE(f64_type, float_type(ctx, 64));
            EBM_CAST(wide, f64_type, value_type, value);
            return wide;
        }

        std::string source_line(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node) {
            return std::format("{}:{}", ctx.state().get_source_file(node->loc.file), node->loc.line);
        }

        std::string constant_text(std::shared_ptr<ast::Expr> expr) {
            while (auto paren = ast::as<ast::Paren>(expr)) {
                expr = paren->expr;
            }
            return ast::tool::source_text(expr);
        }

        // the bits of a constant, as the float of them
        expected<void> constant_body(ConverterContext& ctx, ebm::ExpressionBody& body, std::uint64_t bits, size_t width) {
            EBMU_UINT_TYPE(bits_type, width);
            EBM_AST_EXPRESSION(literal, get_int_literal_body, bits_type, bits);
            body = make_cast(body.type, bits_type, literal, ebm::CastType::INT_TO_FLOAT_BIT);
            return {};
        }

        // The number toward zero is in the range of the integer: min - 1 < value && value < max + 1.
        // It is false for a NaN.
        expected<ebm::ExpressionRef> fits_integer(ConverterContext& ctx, ebm::ExpressionRef value, ebm::TypeRef value_type, size_t width, bool is_signed) {
            EBMU_BOOL_TYPE(bool_type);
            MAYBE(wide, to_f64(ctx, value, value_type));
            const double end = std::ldexp(1.0, int(is_signed ? width - 1 : width));
            const double min = is_signed ? -end : 0.0;
            const bool exact = min - 1 != min;  // else no f64 is between min - 1 and min
            MAYBE(low, f64_literal(ctx, exact ? min - 1 : min));
            MAYBE(high, f64_literal(ctx, end));
            EBM_BINARY_OP(above, exact ? ebm::BinaryOp::greater : ebm::BinaryOp::greater_or_eq, bool_type, wide, low);
            EBM_BINARY_OP(below, ebm::BinaryOp::less, bool_type, wide, high);
            EBM_BINARY_OP(both, ebm::BinaryOp::logical_and, bool_type, above, below);
            return both;
        }
    }  // namespace

    expected<ebm::TypeRef> float_type(ConverterContext& ctx, size_t width) {
        ebm::TypeBody body;
        body.kind = ebm::TypeKind::FLOAT;
        MAYBE(size, varint(width));
        body.size(size);
        EBMA_ADD_TYPE(type, std::move(body));
        return type;
    }

    std::uint64_t float_bits_of(double value, size_t width) {
        if (width == 64) {
            return std::bit_cast<std::uint64_t>(value);
        }
        if (width == 32) {
            return std::bit_cast<std::uint32_t>(float(value));
        }
        const std::uint64_t sign = std::signbit(value) ? 0x8000 : 0;
        const double magnitude = std::fabs(value);
        if (std::isnan(value)) {
            return sign | 0x7e00;
        }
        if (magnitude >= overflow_of(16)) {
            return sign | 0x7c00;
        }
        // the step between two f16 near the value; the fraction may round up to the next exponent
        const int exponent = magnitude == 0 ? -14 : std::max(std::ilogb(magnitude), -14);
        const auto steps = std::uint64_t(std::nearbyint(std::ldexp(magnitude, 10 - exponent)));
        return sign | (steps < 1024 ? steps : (std::uint64_t(exponent + 15) << 10) + steps - 1024);
    }

    std::optional<double> constant_float(const std::shared_ptr<ast::Expr>& expr) {
        if (!expr) {
            return std::nullopt;
        }
        if (auto paren = ast::as<ast::Paren>(expr)) {
            return constant_float(paren->expr);
        }
        if (auto identity = ast::as<ast::Identity>(expr)) {
            return constant_float(identity->expr);
        }
        if (auto constant = ast::tool::imported_constant(expr)) {
            return constant_float(constant);
        }
        if (auto ident = ast::as<ast::Ident>(expr)) {
            auto found = ast::tool::lookup_base(ast::cast_to<ast::Ident>(expr));
            auto def = found ? ast::as<ast::Binary>(found->first->base.lock()) : nullptr;
            return def && def->op == ast::BinaryOp::const_assign ? constant_float(def->right) : std::nullopt;
        }
        const auto width = float_width(expr);
        if (!is_float_width(width)) {
            return std::nullopt;
        }
        if (auto unary = ast::as<ast::Unary>(expr)) {
            auto value = unary->op == ast::UnaryOp::minus_sign ? constant_float(unary->expr) : std::nullopt;
            return value ? std::optional(-*value) : std::nullopt;
        }
        if (auto bits = ast::as<ast::BitCast>(expr)) {
            auto value = ast::tool::plain_constant(bits->target);
            if (!value || *value < 0 || *value >> width != 0) {
                return std::nullopt;
            }
            return value_of_bits(std::uint64_t(*value), width);
        }
        std::optional<double> result;
        if (auto cast = ast::as<ast::Cast>(expr)) {
            if (cast->arguments.size() != 1) {
                return std::nullopt;
            }
            if (auto integer = ast::tool::plain_constant(cast->arguments[0])) {
                // not through an f64, which would round twice
                result = width == 32 ? double(float(*integer)) : double(*integer);
            }
            else {
                result = constant_float(cast->arguments[0]);
            }
            if (result && std::isfinite(*result) && width < 64 && std::fabs(*result) >= overflow_of(width)) {
                return std::nullopt;
            }
        }
        else if (auto binary = ast::as<ast::Binary>(expr)) {
            auto left = constant_float(binary->left);
            auto right = constant_float(binary->right);
            if (!left || !right) {
                return std::nullopt;
            }
            // an f64 has more than twice the bits of an f32, so rounding its result again is exact
            switch (binary->op) {
                case ast::BinaryOp::add:
                    result = *left + *right;
                    break;
                case ast::BinaryOp::sub:
                    result = *left - *right;
                    break;
                case ast::BinaryOp::mul:
                    result = *left * *right;
                    break;
                case ast::BinaryOp::div:
                    result = *left / *right;
                    break;
                default:
                    return std::nullopt;
            }
        }
        if (!result) {
            return std::nullopt;
        }
        return value_of_bits(float_bits_of(*result, width), width);
    }

    expected<ebm::ExpressionRef> cast_bits(ConverterContext& ctx, ebm::TypeRef to, ebm::TypeRef from, ebm::ExpressionRef value) {
        if (get_id(to) == get_id(from)) {
            return value;
        }
        MAYBE(to_type, ctx.repository().get_type(to));
        MAYBE(from_type, ctx.repository().get_type(from));
        const bool to_float = to_type.body.kind == ebm::TypeKind::FLOAT;
        const bool from_float = from_type.body.kind == ebm::TypeKind::FLOAT;
        if (to_float == from_float) {
            EBM_CAST(casted, to, from, value);
            return casted;
        }
        MAYBE(size, to_float ? to_type.body.size() : from_type.body.size());
        const auto width = size.value();
        EBMU_UINT_TYPE(bits_type, width);
        // the integer may be wider, like the one that holds a group of fields
        if (to_float) {
            EBM_CAST(bits, bits_type, from, value);
            EBMA_ADD_EXPR(casted, make_cast(to, bits_type, bits, ebm::CastType::INT_TO_FLOAT_BIT));
            return casted;
        }
        EBMA_ADD_EXPR(bits, make_cast(bits_type, from, value, ebm::CastType::FLOAT_TO_INT_BIT));
        EBM_CAST(casted, to, bits_type, bits);
        return casted;
    }

    expected<ebm::ExpressionRef> becomes_infinite(ConverterContext& ctx, ebm::ExpressionRef value, ebm::TypeRef value_type, size_t width) {
        EBMU_BOOL_TYPE(bool_type);
        MAYBE(wide, to_f64(ctx, value, value_type));
        auto outside = [&](double from, double to, ebm::BinaryOp from_op, ebm::BinaryOp to_op) -> expected<ebm::ExpressionRef> {
            MAYBE(from_literal, f64_literal(ctx, from));
            MAYBE(to_literal, f64_literal(ctx, to));
            EBM_BINARY_OP(reached, from_op, bool_type, wide, from_literal);
            EBM_BINARY_OP(finite, to_op, bool_type, wide, to_literal);
            EBM_BINARY_OP(both, ebm::BinaryOp::logical_and, bool_type, reached, finite);
            return both;
        };
        const auto overflow = overflow_of(width);
        const auto max = std::numeric_limits<double>::max();
        MAYBE(above, outside(overflow, max, ebm::BinaryOp::greater_or_eq, ebm::BinaryOp::less_or_eq));
        MAYBE(below, outside(-overflow, -max, ebm::BinaryOp::less_or_eq, ebm::BinaryOp::greater_or_eq));
        EBM_BINARY_OP(either, ebm::BinaryOp::logical_or, bool_type, above, below);
        return either;
    }

    expected<ebm::StatementRef> make_float_range_check(ConverterContext& ctx, ebm::ExpressionRef value, ebm::TypeRef value_type, size_t width, ebm::StatementRef field_ref, std::string_view field_name, ebm::StatementRef related_function) {
        EBMA_ADD_STRING(error_msg, std::format("does not fit in f{}", width));  // the path names the field (ADR 0074)
        EBM_ERROR_REPORT(error_report, error_msg, {}, ebm::ErrorKind::VALUE, field_ref);
        MAYBE(fails, becomes_infinite(ctx, value, value_type, width));
        EBM_IF_STATEMENT(lowered, fails, error_report, {});
        EBM_LENGTH_CHECK(check, ebm::LengthCheckType::ENCODE_FLOAT_RANGE, value, {}, field_ref, related_function, lowered);
        return check;
    }

    expected<void> ExpressionConverter::convert_expr_impl(const std::shared_ptr<ast::BitCast>& node, ebm::ExpressionBody& body) {
        if (auto type = ast::as<ast::FloatType>(node->expr_type)) {
            if (auto bits = ast::tool::plain_constant(node->target)) {
                return constant_body(ctx, body, std::uint64_t(*bits), *type->bit_size);
            }
        }
        else if (auto value = constant_float(node->target); value && !std::isnan(*value)) {
            body = get_int_literal_body(body.type, float_bits_of(*value, float_width(node->target)));
            return {};
        }
        EBMA_CONVERT_EXPRESSION(target, node->target);
        MAYBE(target_expr, ctx.repository().get_expression(target));
        MAYBE(target_type, ctx.repository().get_type(target_expr.body.type));
        const bool to_bits = target_type.body.kind == ebm::TypeKind::FLOAT;
        body = make_cast(body.type, target_expr.body.type, target, to_bits ? ebm::CastType::FLOAT_TO_INT_BIT : ebm::CastType::INT_TO_FLOAT_BIT);
        return {};
    }

    expected<bool> ExpressionConverter::convert_float_cast(const std::shared_ptr<ast::Cast>& node, ebm::ExpressionBody& body) {
        const auto& argument = node->arguments[0];
        const auto to_type = body.type;
        MAYBE(to, ctx.repository().get_type(to_type));
        const auto to_kind = to.body.kind;
        const auto to_size = to.body.size() ? to.body.size()->value() : 0;
        const bool from_float = ast::as<ast::FloatType>(argument->expr_type) != nullptr;
        if (to_kind != ebm::TypeKind::FLOAT && !from_float) {
            return false;
        }
        const auto at = source_line(ctx, node);
        if (to_kind == ebm::TypeKind::FLOAT && !is_float_width(to_size)) {
            return unexpect_error("{}: a conversion to f{} is not supported; use f16, f32 or f64", at, to_size);
        }
        if (from_float && !is_float_width(float_width(argument))) {
            return unexpect_error("{}: a conversion from f{} is not supported; use f16, f32 or f64", at, float_width(argument));
        }

        if (to_kind != ebm::TypeKind::FLOAT) {
            const bool is_signed = to_kind == ebm::TypeKind::INT;
            if (to_kind == ebm::TypeKind::BOOL) {
                return unexpect_error("{}: a float is not converted to a bool; compare it, like `x != f32(0)`", at);
            }
            if ((to_kind != ebm::TypeKind::UINT && !is_signed) || to_size == 0 || to_size > 64) {
                return unexpect_error("{}: a float is converted to an integer of up to 64 bits only; convert it to one first, like u32(x)", at);
            }
            const auto constant = constant_float(argument);
            if (constant) {
                const auto whole = std::trunc(*constant);
                const auto end = std::ldexp(1.0, int(is_signed ? to_size - 1 : to_size));
                if (!(whole >= (is_signed ? -end : 0.0) && whole < end)) {
                    return unexpect_error("{}: {} does not fit in {}{}", at, constant_text(argument), is_signed ? "i" : "u", to_size);
                }
                if (whole >= 0) {
                    body = get_int_literal_body(to_type, std::uint64_t(whole));
                    return true;
                }
                // the minimum of an i64 is not a literal in many languages: -(value + 1) - 1
                ebm::TypeBody i64_body;
                i64_body.kind = ebm::TypeKind::INT;
                MAYBE(i64_size, varint(64));
                i64_body.size(i64_size);
                EBMA_ADD_TYPE(i64_t, std::move(i64_body));
                EBM_AST_EXPRESSION(literal, get_int_literal_body, i64_t, std::uint64_t(-(whole + (whole == -end ? 1 : 0))));
                EBM_UNARY_OP(number, ebm::UnaryOp::minus_sign, i64_t, literal);
                if (whole == -end) {
                    EBM_AST_EXPRESSION(one, get_int_literal_body, i64_t, 1);
                    EBM_BINARY_OP(minimum, ebm::BinaryOp::sub, i64_t, number, one);
                    number = minimum;
                }
                EBM_CAST(converted, to_type, i64_t, number);
                MAYBE(converted_expr, ctx.repository().get_expression(converted));
                body = converted_expr.body;
                return true;
            }
            EBMA_CONVERT_EXPRESSION(source, argument);
            MAYBE(source_expr, ctx.repository().get_expression(source));
            const auto source_type = source_expr.body.type;
            if (ctx.state().can_add_guard()) {
                if (may_read_stream(argument)) {
                    return unexpect_error("{}: the float reads the stream, so its range cannot be checked; read it into a field or a variable first", at);
                }
                MAYBE(cond, fits_integer(ctx, source, source_type, to_size, is_signed));
                ctx.state().add_guard(Guard{.cond = cond, .message = std::string(guard_message::to_integer), .at = argument});
            }
            body = make_cast(to_type, source_type, source, ebm::CastType::FLOAT_TO_INT);
            return true;
        }

        if (auto value = constant_float(node); value && !std::isnan(*value)) {
            MAYBE_VOID(ok, constant_body(ctx, body, float_bits_of(*value, to_size), to_size));
            return true;
        }
        const auto integer = from_float ? std::nullopt : ast::tool::plain_constant(argument);
        const auto constant = from_float ? constant_float(argument) : integer ? std::optional(double(*integer))
                                                                              : std::nullopt;
        if (constant && std::isfinite(*constant)) {
            return unexpect_error("{}: {} does not fit in f{}", at, constant_text(argument), to_size);
        }
        EBMA_CONVERT_EXPRESSION(source, argument);
        MAYBE(source_expr, ctx.repository().get_expression(source));
        const auto source_type = source_expr.body.type;
        MAYBE(from, ctx.repository().get_type(source_type));
        const auto from_kind = from.body.kind;
        const auto from_size = from.body.size() ? from.body.size()->value() : 64;
        const bool from_integer = from_kind == ebm::TypeKind::INT || from_kind == ebm::TypeKind::UINT || from_kind == ebm::TypeKind::USIZE;
        if (from_kind != ebm::TypeKind::FLOAT && (!from_integer || from_size == 0 || from_size > 64)) {
            return unexpect_error("{}: only a float or an integer of up to 64 bits is converted to a float; convert it to an integer first, like f{}(u8(x))", at, to_size);
        }
        body = make_cast(to_type, source_type, source, from_integer ? ebm::CastType::INT_TO_FLOAT : ebm::CastType::FLOAT_TO_FLOAT);

        // of the integers, only f16 cannot hold the largest ones
        const bool can_overflow = from_integer ? to_size == 16 && from_size - (from_kind == ebm::TypeKind::INT) >= 16 : to_size < from_size;
        if (constant || !can_overflow || !ctx.state().can_add_guard()) {
            return true;
        }
        if (may_read_stream(argument)) {
            return unexpect_error("{}: the number reads the stream, so its range cannot be checked; read it into a field or a variable first", at);
        }
        ebm::ExpressionRef cond;
        if (from_integer) {
            EBMU_BOOL_TYPE(bool_type);
            EBM_AST_EXPRESSION(limit, get_int_literal_body, source_type, std::uint64_t(overflow_of(16)));
            EBM_BINARY_OP(below, ebm::BinaryOp::less, bool_type, source, limit);
            cond = below;
            if (from_kind == ebm::TypeKind::INT) {
                EBM_UNARY_OP(negative_limit, ebm::UnaryOp::minus_sign, source_type, limit);
                EBM_BINARY_OP(above, ebm::BinaryOp::greater, bool_type, source, negative_limit);
                EBM_BINARY_OP(both, ebm::BinaryOp::logical_and, bool_type, above, below);
                cond = both;
            }
        }
        else {
            EBMU_BOOL_TYPE(bool_type);
            MAYBE(infinite, becomes_infinite(ctx, source, source_type, to_size));
            EBM_UNARY_OP(stays_finite, ebm::UnaryOp::logical_not, bool_type, infinite);
            cond = stays_finite;
        }
        ctx.state().add_guard(Guard{.cond = cond, .message = std::string(guard_message::to_float), .float_value = source, .at = argument});
        return true;
    }
}  // namespace ebmgen
