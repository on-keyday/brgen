/*license*/
#pragma once
#include <string_view>

namespace ebmgen {
    // The messages of the errors that a guard (converter.hpp) reports. A generator that runs the
    // statements of decode again (ebm2c, to free what decode allocated) finds the guards by them:
    // in the EBM a guard is an `if` with an error report, as one that the user wrote.
    namespace guard_message {
        constexpr std::string_view index = "index out of range";
        constexpr std::string_view not_present_suffix = " is not present";
        constexpr std::string_view divisor = "division by zero";
        constexpr std::string_view quotient = "the quotient does not fit in its type";
        constexpr std::string_view to_integer = "the float does not fit in the integer";
        constexpr std::string_view to_float = "the number does not fit in the float";
    }  // namespace guard_message

    constexpr bool is_guard_message(std::string_view message) {
        return message == guard_message::index || message.ends_with(guard_message::not_present_suffix) ||
               message == guard_message::divisor || message == guard_message::quotient ||
               message == guard_message::to_integer || message == guard_message::to_float;
    }
}  // namespace ebmgen
