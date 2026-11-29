#ifndef GB_EMULATOR_HEX_UTIL_H
#define GB_EMULATOR_HEX_UTIL_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace gb {

// Format an 8-bit value as two uppercase hex digits, e.g. 0x42 -> "42".
// constexpr so it can be used in constant expressions.
[[nodiscard]] inline constexpr std::string hex2(const unsigned value) noexcept {
    constexpr char digits[] = "0123456789ABCDEF";
    return std::string{
        digits[(value >> 4u) & 0x0Fu],
        digits[static_cast<unsigned>(value) & 0x0Fu],
    };
}

// Format a 16-bit value as four uppercase hex digits, e.g. 0xC000 -> "C000".
[[nodiscard]] inline constexpr std::string hex4(const unsigned value) noexcept {
    return hex2((value >> 8u) & 0xFFu) + hex2(static_cast<unsigned>(value) & 0xFFu);
}

} // namespace gb

#endif // GB_EMULATOR_HEX_UTIL_H
