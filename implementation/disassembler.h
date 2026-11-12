#ifndef GB_EMULATOR_DISASSEMBLER_H
#define GB_EMULATOR_DISASSEMBLER_H

#include <array>
#include <cstdint>
#include <string>

namespace gb {
// One decoded instruction. `text` is the mnemonic plus operands
// (e.g. "LD A,$8" rendered as "LD A,$42"); `length` is 1..3 bytes.
struct disassembly_t {
    std::uint16_t address{};
    std::array<std::uint8_t, 3> bytes{};
    std::uint8_t length{1};
    std::string text;
};

// Decode the instruction at `address` from a 3-byte window. Pure function:
// it reads only `bytes`, never emulator state. Undefined Game Boy opcodes
// render as "??".
[[nodiscard]] disassembly_t disassemble(std::uint16_t address,
                                        const std::array<std::uint8_t, 3>& bytes);
} // namespace gb

#endif
