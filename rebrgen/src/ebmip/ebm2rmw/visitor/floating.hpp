/*license*/
#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include "inst.hpp"

// A floating point number is held as its bits. The instructions have its width.
namespace ebm2rmw {
    inline double half_to_double(std::uint16_t bits) {
        const int exponent = (bits >> 10) & 0x1f;
        const double fraction = bits & 0x3ff;
        double magnitude = 0;
        if (exponent == 0x1f) {
            magnitude = fraction == 0 ? std::numeric_limits<double>::infinity() : std::numeric_limits<double>::quiet_NaN();
        }
        else if (exponent == 0) {
            magnitude = std::ldexp(fraction, -24);  // zero or subnormal
        }
        else {
            magnitude = std::ldexp(1024 + fraction, exponent - 25);
        }
        return (bits & 0x8000) ? -magnitude : magnitude;
    }

    inline std::uint16_t double_to_half(double value) {
        const std::uint16_t sign = std::signbit(value) ? 0x8000 : 0;
        const double magnitude = std::fabs(value);
        if (std::isnan(value)) {
            return sign | 0x7e00;
        }
        if (magnitude >= 65520) {
            return sign | 0x7c00;
        }
        // the step between two f16 near the value; the fraction may round up to the next exponent
        const int exponent = magnitude == 0 ? -14 : std::max(std::ilogb(magnitude), -14);
        const auto steps = std::uint32_t(std::nearbyint(std::ldexp(magnitude, 10 - exponent)));
        return std::uint16_t(sign | (steps < 1024 ? steps : (std::uint32_t(exponent + 15) << 10) + steps - 1024));
    }

    constexpr bool is_floating_width(std::uint64_t width) {
        return width == 16 || width == 32 || width == 64;
    }

    inline double floating_from_bits(std::uint64_t bits, std::uint64_t width) {
        switch (width) {
            case 16:
                return half_to_double(std::uint16_t(bits));
            case 32:
                return std::bit_cast<float>(std::uint32_t(bits));
            default:
                return std::bit_cast<double>(bits);
        }
    }

    // the nearest number of the width, to even in the middle
    inline std::uint64_t floating_to_bits(double value, std::uint64_t width) {
        switch (width) {
            case 16:
                return double_to_half(value);
            case 32:
                return std::bit_cast<std::uint32_t>(float(value));
            default:
                return std::bit_cast<std::uint64_t>(value);
        }
    }

    // The number of the bits after a NOP with float_conversion_flag. An integer is held with its sign
    // extended to 64 bits. Nothing if the number is not in the range of the integer type.
    inline std::optional<std::uint64_t> convert_floating(std::uint64_t value, std::uint64_t conversion) {
        const auto from_width = first_width(conversion);
        const auto to_width = second_width(conversion);
        const bool is_signed = conversion & float_conversion_signed;
        if (conversion & float_conversion_from_int) {
            if (to_width == 32) {  // not through a double, which would round twice
                return std::bit_cast<std::uint32_t>(is_signed ? float(std::int64_t(value)) : float(value));
            }
            return floating_to_bits(is_signed ? double(std::int64_t(value)) : double(value), to_width);
        }
        const double number = floating_from_bits(value, from_width);
        if (!(conversion & float_conversion_to_int)) {
            return from_width == to_width ? value : floating_to_bits(number, to_width);
        }
        const double whole = std::trunc(number);
        const double end = std::ldexp(1.0, int(is_signed ? to_width - 1 : to_width));
        if (!(whole >= (is_signed ? -end : 0.0) && whole < end)) {  // also a NaN
            return std::nullopt;
        }
        return is_signed ? std::uint64_t(std::int64_t(whole)) : std::uint64_t(whole);
    }
}  // namespace ebm2rmw
