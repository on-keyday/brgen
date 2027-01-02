/*license*/
#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <core/ast/ast.h>
#include "../common.hpp"

namespace ebmgen {
    namespace ast = brgen::ast;

    // conditions of `if` that hold together; false: the condition does not hold
    using PeekPath = std::vector<std::pair<std::shared_ptr<ast::Expr>, bool>>;

    // `next :u8(input.peek = true)` is read and not taken from the input. Encode writes nothing
    // for it, so what it writes next has to be the same value (ADR 0088). One of these is a check
    // in front of a field that can be the next one.
    struct PeekCheck {
        std::shared_ptr<ast::Field> peek;
        // the next field, and if it is of a format, the first field of that, and so on
        std::vector<std::shared_ptr<ast::Field>> next;
        // the ways on which an earlier field already was the next one: nothing to check then
        std::vector<PeekPath> already_written;
    };

    // (input.peek = true); a constant 0 or false means no peek
    bool is_peek_field(const ast::Field& field);

    // the checks for the peek fields that are elements of the block itself. An error if it
    // cannot be told which field comes next, or if it is not an integer of the same form.
    expected<std::vector<PeekCheck>> find_peek_checks(const ast::IndentBlock& block);

    // the integer that a peek field is read as, after the checks of its type
    expected<std::shared_ptr<ast::IntType>> peek_int_type(const ast::Field& field);
}  // namespace ebmgen
