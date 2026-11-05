//
// Created by herman on 10/1/26.
//

#ifndef GB_EMULATOR_OPERANDS_H
#define GB_EMULATOR_OPERANDS_H

#include <type_traits>

namespace gb {
enum class r8 { A, B, C, D, E, H, L };

enum class r16 { AF, BC, DE, HL, SP };

enum class cc { Z, NZ, C, NC };

// Unsigned 8-bit immediate.
enum class u8_imm { IMM8 };

// Unsigned 16-bit immediate.
enum class u16_imm { IMM16 };

// Signed 8-bit immediate.
// Used by instructions such as ADD SP,e8.
enum class s8_imm { IMM8 };

// Signed 8-bit relative displacement.
// Used by JR and conditional JR.
enum class rel8 { REL8 };

enum class mem {
    IND_HL, // [HL]
    IND_BC, // [BC]
    IND_DE, // [DE]
    IND_C,  // [C]
    HIGH8,  // [$FF00 + n8]
    ABS16,  // [nn]
    HLI,    // [HL+]
    HLD     // [HL-]
};

template <auto Operand> [[nodiscard]] consteval std::size_t operand_size() {
    using operand_t = decltype(Operand);

    if constexpr (std::is_same_v<operand_t, r8> || std::is_same_v<operand_t, r16> ||
                  std::is_same_v<operand_t, cc>) {
        return 0;
    } else if constexpr (std::is_same_v<operand_t, u8_imm> || std::is_same_v<operand_t, s8_imm> ||
                         std::is_same_v<operand_t, rel8>) {
        return 1;
    } else if constexpr (std::is_same_v<operand_t, u16_imm>) {
        return 2;
    } else if constexpr (std::is_same_v<operand_t, mem>) {
        if constexpr (Operand == mem::HIGH8) {
            return 1;
        } else if constexpr (Operand == mem::ABS16) {
            return 2;
        } else {
            return 0;
        }
    } else {
        static_assert(std::is_same_v<operand_t, void>, "Unknown operand type");
        return 0;
    }
}

} // namespace gb

#endif // GB_EMULATOR_OPERANDS_H
