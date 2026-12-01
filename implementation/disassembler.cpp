#include "disassembler.h"

#include "hex_util.h"
#include "operands.h"

#include <array>
#include <cstddef>
#include <string>

namespace gb {
namespace {

// Instruction formats. Placeholders:
//   $8  unsigned 8-bit immediate     -> $hh
//   $16 16-bit immediate              -> $hhhh
//   @8  signed relative target        -> $hhhh (address of next instruction + e8)
//   #8  signed 8-bit value            -> +$hh / -$hh
struct fixed_opcode {
    std::uint8_t opcode;
    const char* text;
};

// Every opcode outside the LD r,r' and ALU A,r blocks, which are generated
// from their register and operation fields.
constexpr auto fixed_opcodes = std::to_array<fixed_opcode>({
    {0x00, "NOP"},
    {0x01, "LD BC,$16"},
    {0x02, "LD (BC),A"},
    {0x03, "INC BC"},
    {0x04, "INC B"},
    {0x05, "DEC B"},
    {0x06, "LD B,$8"},
    {0x07, "RLCA"},
    {0x08, "LD ($16),SP"},
    {0x09, "ADD HL,BC"},
    {0x0A, "LD A,(BC)"},
    {0x0B, "DEC BC"},
    {0x0C, "INC C"},
    {0x0D, "DEC C"},
    {0x0E, "LD C,$8"},
    {0x0F, "RRCA"},
    {0x10, "STOP $8"},
    {0x11, "LD DE,$16"},
    {0x12, "LD (DE),A"},
    {0x13, "INC DE"},
    {0x14, "INC D"},
    {0x15, "DEC D"},
    {0x16, "LD D,$8"},
    {0x17, "RLA"},
    {0x18, "JR @8"},
    {0x19, "ADD HL,DE"},
    {0x1A, "LD A,(DE)"},
    {0x1B, "DEC DE"},
    {0x1C, "INC E"},
    {0x1D, "DEC E"},
    {0x1E, "LD E,$8"},
    {0x1F, "RRA"},
    {0x20, "JR NZ,@8"},
    {0x21, "LD HL,$16"},
    {0x22, "LD (HL+),A"},
    {0x23, "INC HL"},
    {0x24, "INC H"},
    {0x25, "DEC H"},
    {0x26, "LD H,$8"},
    {0x27, "DAA"},
    {0x28, "JR Z,@8"},
    {0x29, "ADD HL,HL"},
    {0x2A, "LD A,(HL+)"},
    {0x2B, "DEC HL"},
    {0x2C, "INC L"},
    {0x2D, "DEC L"},
    {0x2E, "LD L,$8"},
    {0x2F, "CPL"},
    {0x30, "JR NC,@8"},
    {0x31, "LD SP,$16"},
    {0x32, "LD (HL-),A"},
    {0x33, "INC SP"},
    {0x34, "INC (HL)"},
    {0x35, "DEC (HL)"},
    {0x36, "LD (HL),$8"},
    {0x37, "SCF"},
    {0x38, "JR C,@8"},
    {0x39, "ADD HL,SP"},
    {0x3A, "LD A,(HL-)"},
    {0x3B, "DEC SP"},
    {0x3C, "INC A"},
    {0x3D, "DEC A"},
    {0x3E, "LD A,$8"},
    {0x3F, "CCF"},
    {0xC0, "RET NZ"},
    {0xC1, "POP BC"},
    {0xC2, "JP NZ,$16"},
    {0xC3, "JP $16"},
    {0xC4, "CALL NZ,$16"},
    {0xC5, "PUSH BC"},
    {0xC6, "ADD A,$8"},
    {0xC7, "RST $00"},
    {0xC8, "RET Z"},
    {0xC9, "RET"},
    {0xCA, "JP Z,$16"},
    {0xCB, ""}, // two-byte CB prefix, handled separately
    {0xCC, "CALL Z,$16"},
    {0xCD, "CALL $16"},
    {0xCE, "ADC A,$8"},
    {0xCF, "RST $08"},
    {0xD0, "RET NC"},
    {0xD1, "POP DE"},
    {0xD2, "JP NC,$16"},
    {0xD4, "CALL NC,$16"},
    {0xD5, "PUSH DE"},
    {0xD6, "SUB $8"},
    {0xD7, "RST $10"},
    {0xD8, "RET C"},
    {0xD9, "RETI"},
    {0xDA, "JP C,$16"},
    {0xDC, "CALL C,$16"},
    {0xDE, "SBC A,$8"},
    {0xDF, "RST $18"},
    {0xE0, "LDH ($8),A"},
    {0xE1, "POP HL"},
    {0xE2, "LDH (C),A"},
    {0xE5, "PUSH HL"},
    {0xE6, "AND $8"},
    {0xE7, "RST $20"},
    {0xE8, "ADD SP,#8"},
    {0xE9, "JP HL"},
    {0xEA, "LD ($16),A"},
    {0xEE, "XOR $8"},
    {0xEF, "RST $28"},
    {0xF0, "LDH A,($8)"},
    {0xF1, "POP AF"},
    {0xF2, "LDH A,(C)"},
    {0xF3, "DI"},
    {0xF5, "PUSH AF"},
    {0xF6, "OR $8"},
    {0xF7, "RST $30"},
    {0xF8, "LD HL,SP#8"},
    {0xF9, "LD SP,HL"},
    {0xFA, "LD A,($16)"},
    {0xFB, "EI"},
    {0xFE, "CP $8"},
    {0xFF, "RST $38"},
    // 0xD3/DB/DD/E3/E4/EB/EC/ED/F4/FC/FD are undefined: left empty -> "??".
});

// The operand names in the order of the opcode's register field.
constexpr std::array<const char*, 8> regs{"B", "C", "D", "E", "H", "L", "(HL)", "A"};

const std::array<std::string, opcode_count>& opcode_table() {
    static const std::array<std::string, opcode_count> table = [] {
        std::array<std::string, opcode_count> t{};
        constexpr std::array<const char*, 8> alu{
            "ADD A,", "ADC A,", "SUB ", "SBC A,", "AND ", "XOR ", "OR ", "CP ",
        };
        for (const auto& [opcode, text] : fixed_opcodes) {
            t.at(opcode) = text;
        }
        for (unsigned dst = 0; dst < regs.size(); ++dst) {
            for (unsigned src = 0; src < regs.size(); ++src) {
                const auto opcode = opcodes::ld_r_r_first + (dst * regs.size()) + src;
                t.at(opcode) = opcode == opcodes::halt
                                   ? std::string("HALT")
                                   : std::string("LD ") + regs.at(dst) + "," + regs.at(src);
            }
        }
        for (unsigned op = 0; op < alu.size(); ++op) {
            for (unsigned src = 0; src < regs.size(); ++src) {
                t.at(opcodes::alu_a_r_first + (op * regs.size()) + src) =
                    std::string(alu.at(op)) + regs.at(src);
            }
        }
        return t;
    }();
    return table;
}

std::string render(const std::string& format, const std::array<std::uint8_t, 3>& bytes,
                   const std::uint16_t address) {
    std::string out;
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format.compare(i, 3, "$16") == 0) {
            out += '$' + hex4(make_u16(bytes.at(2), bytes.at(1)));
            i += 2;
        } else if (format.compare(i, 2, "$8") == 0) {
            out += '$' + hex2(bytes.at(1));
            i += 1;
        } else if (format.compare(i, 2, "@8") == 0) {
            const auto next = static_cast<unsigned>(address) + 2u;
            const auto target = static_cast<std::uint16_t>(
                next + static_cast<unsigned>(static_cast<std::int8_t>(bytes.at(1))));
            out += '$' + hex4(target);
            i += 1;
        } else if (format.compare(i, 2, "#8") == 0) {
            const auto value = static_cast<std::int8_t>(bytes.at(1));
            out += (value < 0 ? "-$" : "+$") +
                   hex2(static_cast<unsigned>(value < 0 ? -static_cast<int>(value)
                                                        : static_cast<int>(value)));
            i += 1;
        } else {
            out += format.at(i);
        }
    }
    return out;
}

std::uint8_t instruction_length(const std::string& format) {
    if (format.contains("$16")) {
        return 3;
    }
    if (format.contains("$8") || format.contains("@8") || format.contains("#8")) {
        return 2;
    }
    return 1;
}

std::string cb_text(const std::uint8_t opcode) {
    constexpr std::array<const char*, 8> shifts{
        "RLC", "RRC", "RL", "RR", "SLA", "SRA", "SWAP", "SRL",
    };
    const char* const reg = regs.at(opcode_z(opcode));
    const auto bit = std::to_string(opcode_y(opcode));
    switch (opcode_x(opcode)) {
    case cb_group::rotate_shift:
        return std::string(shifts.at(opcode_y(opcode))) + " " + reg;
    case cb_group::bit:
        return std::string("BIT ") + bit + "," + reg;
    case cb_group::res:
        return std::string("RES ") + bit + "," + reg;
    default:
        return std::string("SET ") + bit + "," + reg;
    }
}

} // namespace

disassembly_t disassemble(const std::uint16_t address, const std::array<std::uint8_t, 3>& bytes) {
    disassembly_t result;
    result.address = address;
    result.bytes = bytes;
    if (bytes.at(0) == opcodes::prefix_cb) {
        result.length = 2;
        result.text = cb_text(bytes.at(1));
        return result;
    }
    const auto& format = opcode_table().at(bytes.at(0));
    if (format.empty()) {
        result.length = 1;
        result.text = "??";
        return result;
    }
    result.length = instruction_length(format);
    result.text = render(format, bytes, address);
    return result;
}

} // namespace gb
