/*license*/
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include "../converter.hpp"

// The conversions of floats (ADR 0058): f32(x) and u32(f) convert the number; f32.from_bits(x),
// f.to_bits() and the IO of a float take the bits.
namespace ebmgen {
    // The bits of the f16, f32 or f64 nearest to `value`, and to even in the middle.
    std::uint64_t float_bits_of(double value, size_t width);

    // The value of a float expression made only of constants; nothing for any other one, and for
    // one that is an error by itself (it is reported where that part is converted).
    std::optional<double> constant_float(const std::shared_ptr<ast::Expr>& expr);

    expected<ebm::TypeRef> float_type(ConverterContext& ctx, size_t width);

    // The cast between a value and its bits, for the lowering of an IO. Between two integers it
    // is the usual cast.
    expected<ebm::ExpressionRef> cast_bits(ConverterContext& ctx, ebm::TypeRef to, ebm::TypeRef from, ebm::ExpressionRef value);

    // whether `value` (an f16, f32 or f64) is finite, but infinite in a float of `width` bits
    expected<ebm::ExpressionRef> becomes_infinite(ConverterContext& ctx, ebm::ExpressionRef value, ebm::TypeRef value_type, size_t width);

    // ENCODE_FLOAT_RANGE: a finite `value` must not become infinite in the `width` bits of its field.
    expected<ebm::StatementRef> make_float_range_check(ConverterContext& ctx, ebm::ExpressionRef value, ebm::TypeRef value_type, size_t width, ebm::StatementRef field_ref, std::string_view field_name, ebm::StatementRef related_function);

    // whether evaluating `e` again could read the stream (convert/expression.cpp)
    bool may_read_stream(const std::shared_ptr<ast::Expr>& e);
}  // namespace ebmgen

#define EBM_BITS_CAST(ref_name, to_typ, from_typ, expr)                    \
    ebm::ExpressionRef ref_name;                                           \
    {                                                                      \
        MAYBE(cast_bits_ebm_ebm, cast_bits(ctx, to_typ, from_typ, expr));  \
        ref_name = cast_bits_ebm_ebm;                                      \
    }
