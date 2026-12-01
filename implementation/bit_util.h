#ifndef GB_EMULATOR_BIT_UTIL_H
#define GB_EMULATOR_BIT_UTIL_H

// Byte and nibble helpers shared by the CPU, bus, cartridge, debugger and
// tools. They work in `unsigned`, so no operand is promoted to `int`.

#include <cstdint>
#include <limits>

namespace gb {
inline constexpr unsigned bits_per_byte = std::numeric_limits<std::uint8_t>::digits;
inline constexpr unsigned bits_per_nibble = bits_per_byte / 2;
inline constexpr unsigned byte_msb = 0x80u; // bit 7 of a byte
inline constexpr unsigned nibble_mask = 0x0Fu;

// The 16-bit value with `high` in bits 15-8 and `low` in bits 7-0. Both
// arguments are expected to be byte values.
[[nodiscard]] constexpr std::uint16_t make_u16(const unsigned high, const unsigned low) noexcept {
    return static_cast<std::uint16_t>((high << bits_per_byte) | low);
}
[[nodiscard]] constexpr std::uint8_t high_byte(const unsigned value) noexcept {
    return static_cast<std::uint8_t>(value >> bits_per_byte);
}
[[nodiscard]] constexpr std::uint8_t low_byte(const unsigned value) noexcept {
    return static_cast<std::uint8_t>(value);
}
[[nodiscard]] constexpr unsigned low_nibble(const unsigned value) noexcept {
    return value & nibble_mask;
}
} // namespace gb

#endif
