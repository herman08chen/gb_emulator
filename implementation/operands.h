//
// Created by herman on 10/1/26.
//

#ifndef GB_EMULATOR_OPERANDS_H
#define GB_EMULATOR_OPERANDS_H

#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

#include "bit_util.h"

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
    HLD,    // [HL-]
};

template <auto T>
concept register8_operand = std::is_same_v<decltype(T), r8>;

template <auto T>
concept register16_operand = std::is_same_v<decltype(T), r16>;

template <auto T>
concept condition_operand = std::is_same_v<decltype(T), cc>;

template <auto T>
concept immediate8_operand =
    std::is_same_v<decltype(T), u8_imm> ||
    std::is_same_v<decltype(T), s8_imm> ||
    std::is_same_v<decltype(T), rel8>;

template <auto T>
concept immediate16_operand = std::is_same_v<decltype(T), u16_imm>;

template <auto T>
concept memory_operand = std::is_same_v<decltype(T), mem>;

template <auto Operand> [[nodiscard]] consteval std::size_t operand_size() {
    if constexpr (register8_operand<Operand> || register16_operand<Operand> ||
                  condition_operand<Operand>) {
        return 0;
    } else if constexpr (immediate8_operand<Operand>) {
        return 1;
    } else if constexpr (immediate16_operand<Operand>) {
        return 2;
    } else if constexpr (memory_operand<Operand>) {
        if constexpr (Operand == mem::HIGH8) {
            return 1;
        } else if constexpr (Operand == mem::ABS16) {
            return 2;
        } else {
            return 0;
        }
    } else {
        static_assert(std::is_same_v<decltype(Operand), void>, "Unknown operand type");
        return 0;
    }
}

// SM83 instruction encoding (Pan Docs "CPU Instruction Set"; the x/y/z/p/q
// field naming follows the "Decoding Gameboy Z80 opcodes" table).
// Opcodes are one byte, so each opcode table has one entry per byte value.
inline constexpr std::size_t opcode_count = std::size_t{std::numeric_limits<std::uint8_t>::max()} + 1;

namespace opcode_field {
inline constexpr unsigned x_shift = 6u; // bits 7-6: instruction block
inline constexpr unsigned y_shift = 3u; // bits 5-3: register, ALU operation or bit
inline constexpr unsigned p_shift = 4u; // bits 5-4: register pair
inline constexpr unsigned q_shift = 3u; // bit 3
inline constexpr unsigned yz_mask = 0x07u; // y and z are three bits wide
inline constexpr unsigned p_mask = 0x03u;  // p is two bits wide
inline constexpr unsigned q_mask = 0x01u;  // q is one bit wide
} // namespace opcode_field

// SM83 opcode fields (bits 7-6 = x, 5-3 = y, 5-4 = p, 3 = q, 2-0 = z). These
// work in `unsigned` so no operand is promoted to `int`.
[[nodiscard]] constexpr unsigned opcode_x(const std::uint8_t opcode) noexcept {
    return unsigned{opcode} >> opcode_field::x_shift;
}
[[nodiscard]] constexpr unsigned opcode_y(const std::uint8_t opcode) noexcept {
    return (unsigned{opcode} >> opcode_field::y_shift) & opcode_field::yz_mask;
}
[[nodiscard]] constexpr unsigned opcode_p(const std::uint8_t opcode) noexcept {
    return (unsigned{opcode} >> opcode_field::p_shift) & opcode_field::p_mask;
}
[[nodiscard]] constexpr unsigned opcode_q(const std::uint8_t opcode) noexcept {
    return (unsigned{opcode} >> opcode_field::q_shift) & opcode_field::q_mask;
}
[[nodiscard]] constexpr unsigned opcode_z(const std::uint8_t opcode) noexcept {
    return unsigned{opcode} & opcode_field::yz_mask;
}

// The 8-bit register operand as encoded in the y and z fields.
namespace r8_index {
inline constexpr unsigned b = 0;
inline constexpr unsigned c = 1;
inline constexpr unsigned d = 2;
inline constexpr unsigned e = 3;
inline constexpr unsigned h = 4;
inline constexpr unsigned l = 5;
inline constexpr unsigned hl_indirect = 6; // (HL): a memory operand
inline constexpr unsigned a = 7;
} // namespace r8_index

// The ALU operation of the y field of ADD/ADC/SUB/SBC/AND/XOR/OR/CP.
namespace alu_op {
inline constexpr unsigned add = 0;
inline constexpr unsigned adc = 1;
inline constexpr unsigned sub = 2;
inline constexpr unsigned sbc = 3;
inline constexpr unsigned and_ = 4;
inline constexpr unsigned xor_ = 5;
inline constexpr unsigned or_ = 6;
inline constexpr unsigned cp = 7;
} // namespace alu_op

// The x field of a CB-prefixed opcode, and the y field of its rotates/shifts.
namespace cb_group {
inline constexpr unsigned rotate_shift = 0;
inline constexpr unsigned bit = 1;
inline constexpr unsigned res = 2;
inline constexpr unsigned set = 3;
} // namespace cb_group
namespace cb_shift {
inline constexpr unsigned rlc = 0;
inline constexpr unsigned rrc = 1;
inline constexpr unsigned rl = 2;
inline constexpr unsigned rr = 3;
inline constexpr unsigned sla = 4;
inline constexpr unsigned sra = 5;
inline constexpr unsigned swap = 6;
inline constexpr unsigned srl = 7;
} // namespace cb_shift

// Opcodes named after their SM83 mnemonic (Pan Docs opcode table). Operand
// spelling: n8/n16 immediates, a16 address, e8 signed offset, `_ind` a
// register used as a memory address, hli/hld (HL+)/(HL-).
namespace opcodes {
using byte = std::uint8_t;
inline constexpr byte nop = 0x00;
inline constexpr byte ld_bc_ind_a = 0x02;
inline constexpr byte ld_a16_sp = 0x08;
inline constexpr byte ld_a_bc_ind = 0x0A;
inline constexpr byte rlca = 0x07;
inline constexpr byte rrca = 0x0F;
inline constexpr byte stop = 0x10;
inline constexpr byte ld_de_ind_a = 0x12;
inline constexpr byte rla = 0x17;
inline constexpr byte jr_e8 = 0x18;
inline constexpr byte ld_a_de_ind = 0x1A;
inline constexpr byte rra = 0x1F;
inline constexpr byte jr_nz_e8 = 0x20;
inline constexpr byte ld_hli_a = 0x22;
inline constexpr byte daa = 0x27;
inline constexpr byte jr_z_e8 = 0x28;
inline constexpr byte ld_a_hli = 0x2A;
inline constexpr byte cpl = 0x2F;
inline constexpr byte jr_nc_e8 = 0x30;
inline constexpr byte ld_hld_a = 0x32;
inline constexpr byte inc_hl_ind = 0x34;
inline constexpr byte dec_hl_ind = 0x35;
inline constexpr byte ld_hl_ind_n8 = 0x36;
inline constexpr byte scf = 0x37;
inline constexpr byte jr_c_e8 = 0x38;
inline constexpr byte ld_a_hld = 0x3A;
inline constexpr byte ccf = 0x3F;

inline constexpr byte inc_bc = 0x03;
inline constexpr byte inc_de = 0x13;
inline constexpr byte inc_hl = 0x23;
inline constexpr byte inc_sp = 0x33;
inline constexpr byte dec_bc = 0x0B;
inline constexpr byte dec_de = 0x1B;
inline constexpr byte dec_hl = 0x2B;
inline constexpr byte dec_sp = 0x3B;
inline constexpr byte add_hl_bc = 0x09;
inline constexpr byte add_hl_de = 0x19;
inline constexpr byte add_hl_hl = 0x29;
inline constexpr byte add_hl_sp = 0x39;

// LD r,r' (0x40-0x7F) and ALU A,r (0x80-0xBF) fill whole blocks; HALT sits
// where LD (HL),(HL) would be.
inline constexpr byte ld_r_r_first = 0x40;
inline constexpr byte ld_r_r_last = 0x7F;
inline constexpr byte halt = 0x76;
inline constexpr byte alu_a_r_first = 0x80;
inline constexpr byte alu_a_r_last = 0xBF;

inline constexpr byte ret_nz = 0xC0;
inline constexpr byte jp_nz_a16 = 0xC2;
inline constexpr byte jp_a16 = 0xC3;
inline constexpr byte call_nz_a16 = 0xC4;
inline constexpr byte add_a_n8 = 0xC6;
inline constexpr byte ret_z = 0xC8;
inline constexpr byte ret = 0xC9;
inline constexpr byte jp_z_a16 = 0xCA;
inline constexpr byte prefix_cb = 0xCB;
inline constexpr byte call_z_a16 = 0xCC;
inline constexpr byte call_a16 = 0xCD;
inline constexpr byte adc_a_n8 = 0xCE;
inline constexpr byte ret_nc = 0xD0;
inline constexpr byte jp_nc_a16 = 0xD2;
inline constexpr byte call_nc_a16 = 0xD4;
inline constexpr byte sub_n8 = 0xD6;
inline constexpr byte ret_c = 0xD8;
inline constexpr byte reti = 0xD9;
inline constexpr byte jp_c_a16 = 0xDA;
inline constexpr byte call_c_a16 = 0xDC;
inline constexpr byte sbc_a_n8 = 0xDE;
inline constexpr byte ldh_a8_a = 0xE0;
inline constexpr byte ldh_c_a = 0xE2;
inline constexpr byte and_n8 = 0xE6;
inline constexpr byte add_sp_e8 = 0xE8;
inline constexpr byte jp_hl = 0xE9;
inline constexpr byte ld_a16_a = 0xEA;
inline constexpr byte xor_n8 = 0xEE;
inline constexpr byte ldh_a_a8 = 0xF0;
inline constexpr byte ldh_a_c = 0xF2;
inline constexpr byte di = 0xF3;
inline constexpr byte or_n8 = 0xF6;
inline constexpr byte ld_hl_sp_e8 = 0xF8;
inline constexpr byte ld_sp_hl = 0xF9;
inline constexpr byte ld_a_a16 = 0xFA;
inline constexpr byte ei = 0xFB;
inline constexpr byte cp_n8 = 0xFE;

// Instruction families whose register operand varies. An opcode belongs to a
// family when it equals the family's B/BC form (or RST $00) after masking out
// the register field with r8_family_mask (clears y) or r16_family_mask
// (clears p).
inline constexpr unsigned r8_family_mask = 0xC7u;
inline constexpr unsigned r16_family_mask = 0xCFu;
inline constexpr byte inc_r = 0x04;     // INC B
inline constexpr byte dec_r = 0x05;     // DEC B
inline constexpr byte ld_r_n8 = 0x06;   // LD B,n8
inline constexpr byte rst = 0xC7;       // RST $00
inline constexpr byte ld_rr_n16 = 0x01; // LD BC,n16
inline constexpr byte pop_rr = 0xC1;    // POP BC
inline constexpr byte push_rr = 0xC5;   // PUSH BC
// RST n jumps to address n, which the opcode carries in bits 5-3.
inline constexpr unsigned rst_vector_mask = 0x38u;

[[nodiscard]] constexpr bool in_r8_family(const byte opcode, const byte family) noexcept {
    return (unsigned{opcode} & r8_family_mask) == family;
}
[[nodiscard]] constexpr bool in_r16_family(const byte opcode, const byte family) noexcept {
    return (unsigned{opcode} & r16_family_mask) == family;
}
} // namespace opcodes

} // namespace gb

#endif // GB_EMULATOR_OPERANDS_H
