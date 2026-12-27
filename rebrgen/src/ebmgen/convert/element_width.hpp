/*license*/
#pragma once
#include <core/ast/ast.h>
#include <memory>

namespace ebmgen {
    // Which numbers of bits decoding one value can take from the input
    struct ElementWidth {
        bool none = false;  // 0
        bool some = false;  // more than 0

        friend bool operator==(const ElementWidth&, const ElementWidth&) = default;
    };

    // Where it cannot be told, both are set. Neither is set if decoding never ends well,
    // as for a format that always has itself as a field.
    ElementWidth decoded_width(const std::shared_ptr<brgen::ast::Type>& type);
}  // namespace ebmgen
