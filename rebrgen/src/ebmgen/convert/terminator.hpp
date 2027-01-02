/*license*/
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <core/ast/ast.h>
#include "../common.hpp"
#include "../converter.hpp"

namespace ebmgen {
    using ByteMap = std::function<expected<ebm::ExpressionRef>(ebm::ExpressionRef byte, ebm::ExpressionRef index)>;

    // `data :[..]T` with a string after it: decode reads elements until the bytes of the next ones are
    // those of the string. So an encode must refuse an array that has the string in it, or that makes
    // it earlier together with the first bytes of the string itself (ADR 0093).
    // nullopt: the array ends in another way, or no element can look like the string.
    // map: what is written for a byte of a field with input.map; the string is looked for in those.
    expected<std::optional<ebm::StatementRef>> make_terminator_check(ConverterContext& ctx, const std::shared_ptr<ast::Field>& field, const std::shared_ptr<ast::ArrayType>& array,
                                                                     ebm::ExpressionRef data, ebm::StatementRef field_ref, const ByteMap& map = {});

    // `magic :"PNG"`: the value of the field is the string, or all zeros (a new object: not set).
    expected<ebm::StatementRef> make_literal_check(ConverterContext& ctx, const std::shared_ptr<ast::Field>& field, const std::shared_ptr<ast::StrLiteralType>& literal,
                                                   ebm::ExpressionRef value, ebm::StatementRef field_ref);
}  // namespace ebmgen
