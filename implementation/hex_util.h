#ifndef GB_EMULATOR_HEX_UTIL_H
#define GB_EMULATOR_HEX_UTIL_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "bit_util.h"

namespace gb {

// Format an 8-bit value as two uppercase hex digits, e.g. 0x42 -> "42".
// constexpr so it can be used in constant expressions.
[[nodiscard]] constexpr std::string hex2(const unsigned value) noexcept {
    constexpr std::string_view digits = "0123456789ABCDEF";
    // One digit per 4-bit nibble, high nibble first.
    return std::string{
        digits.at((value >> 4u) % digits.size()),
        digits.at(value % digits.size()),
    };
}

// Format a 16-bit value as four uppercase hex digits, e.g. 0xC000 -> "C000".
[[nodiscard]] constexpr std::string hex4(const unsigned value) noexcept {
    // hex2 formats the low byte of its argument: high byte first.
    return hex2(value >> bits_per_byte) + hex2(value);
}

} // namespace gb

#endif // GB_EMULATOR_HEX_UTIL_H
