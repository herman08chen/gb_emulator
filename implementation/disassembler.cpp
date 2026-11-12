#include "disassembler.h"

#include <cstddef>

namespace gb {
namespace {

// Instruction formats. Placeholders:
//   $8  unsigned 8-bit immediate     -> $hh
//   $16 16-bit immediate              -> $hhhh
//   @8  signed relative target        -> $hhhh (address of next instruction + e8)
//   #8  signed 8-bit value            -> +$hh / -$hh
const std::array<std::string, 256>& opcode_table() {
    static const std::array<std::string, 256> table = [] {
        std::array<std::string, 256> t{};
        const auto set = [&t](const unsigned opcode, const char* text) { t.at(opcode) = text; };
        constexpr std::array<const char*, 8> regs{"B", "C", "D", "E", "H", "L", "(HL)", "A"};
        constexpr std::array<const char*, 8> alu{
            "ADD A,", "ADC A,", "SUB ", "SBC A,", "AND ", "XOR ", "OR ", "CP ",
        };

        set(0x00, "NOP");
        set(0x01, "LD BC,$16");
        set(0x02, "LD (BC),A");
        set(0x03, "INC BC");
        set(0x04, "INC B");
        set(0x05, "DEC B");
        set(0x06, "LD B,$8");
        set(0x07, "RLCA");
        set(0x08, "LD ($16),SP");
        set(0x09, "ADD HL,BC");
        set(0x0A, "LD A,(BC)");
        set(0x0B, "DEC BC");
        set(0x0C, "INC C");
        set(0x0D, "DEC C");
        set(0x0E, "LD C,$8");
        set(0x0F, "RRCA");
        set(0x10, "STOP $8");
        set(0x11, "LD DE,$16");
        set(0x12, "LD (DE),A");
        set(0x13, "INC DE");
        set(0x14, "INC D");
        set(0x15, "DEC D");
        set(0x16, "LD D,$8");
        set(0x17, "RLA");
        set(0x18, "JR @8");
        set(0x19, "ADD HL,DE");
        set(0x1A, "LD A,(DE)");
        set(0x1B, "DEC DE");
        set(0x1C, "INC E");
        set(0x1D, "DEC E");
        set(0x1E, "LD E,$8");
        set(0x1F, "RRA");
        set(0x20, "JR NZ,@8");
        set(0x21, "LD HL,$16");
        set(0x22, "LD (HL+),A");
        set(0x23, "INC HL");
        set(0x24, "INC H");
        set(0x25, "DEC H");
        set(0x26, "LD H,$8");
        set(0x27, "DAA");
        set(0x28, "JR Z,@8");
        set(0x29, "ADD HL,HL");
        set(0x2A, "LD A,(HL+)");
        set(0x2B, "DEC HL");
        set(0x2C, "INC L");
        set(0x2D, "DEC L");
        set(0x2E, "LD L,$8");
        set(0x2F, "CPL");
        set(0x30, "JR NC,@8");
        set(0x31, "LD SP,$16");
        set(0x32, "LD (HL-),A");
        set(0x33, "INC SP");
        set(0x34, "INC (HL)");
        set(0x35, "DEC (HL)");
        set(0x36, "LD (HL),$8");
        set(0x37, "SCF");
        set(0x38, "JR C,@8");
        set(0x39, "ADD HL,SP");
        set(0x3A, "LD A,(HL-)");
        set(0x3B, "DEC SP");
        set(0x3C, "INC A");
        set(0x3D, "DEC A");
        set(0x3E, "LD A,$8");
        set(0x3F, "CCF");

        for (unsigned i = 0; i < 8; ++i) {
            for (unsigned j = 0; j < 8; ++j) {
                const auto opcode = 0x40u + (i * 8u) + j;
                if (opcode == 0x76) {
                    t.at(opcode) = "HALT";
                    continue;
                }
                t.at(opcode) = std::string("LD ") + regs.at(i) + "," + regs.at(j);
            }
            for (unsigned op = 0; op < 8; ++op) {
                t.at(0x80u + (i * 8u) + op) = std::string(alu.at(i)) + regs.at(op);
            }
        }

        set(0xC0, "RET NZ");
        set(0xC1, "POP BC");
        set(0xC2, "JP NZ,$16");
        set(0xC3, "JP $16");
        set(0xC4, "CALL NZ,$16");
        set(0xC5, "PUSH BC");
        set(0xC6, "ADD A,$8");
        set(0xC7, "RST $00");
        set(0xC8, "RET Z");
        set(0xC9, "RET");
        set(0xCA, "JP Z,$16");
        set(0xCB, ""); // two-byte CB prefix, handled separately
        set(0xCC, "CALL Z,$16");
        set(0xCD, "CALL $16");
        set(0xCE, "ADC A,$8");
        set(0xCF, "RST $08");
        set(0xD0, "RET NC");
        set(0xD1, "POP DE");
        set(0xD2, "JP NC,$16");
        set(0xD4, "CALL NC,$16");
        set(0xD5, "PUSH DE");
        set(0xD6, "SUB $8");
        set(0xD7, "RST $10");
        set(0xD8, "RET C");
        set(0xD9, "RETI");
        set(0xDA, "JP C,$16");
        set(0xDC, "CALL C,$16");
        set(0xDE, "SBC A,$8");
        set(0xDF, "RST $18");
        set(0xE0, "LDH ($8),A");
        set(0xE1, "POP HL");
        set(0xE2, "LDH (C),A");
        set(0xE5, "PUSH HL");
        set(0xE6, "AND $8");
        set(0xE7, "RST $20");
        set(0xE8, "ADD SP,#8");
        set(0xE9, "JP HL");
        set(0xEA, "LD ($16),A");
        set(0xEE, "XOR $8");
        set(0xEF, "RST $28");
        set(0xF0, "LDH A,($8)");
        set(0xF1, "POP AF");
        set(0xF2, "LDH A,(C)");
        set(0xF3, "DI");
        set(0xF5, "PUSH AF");
        set(0xF6, "OR $8");
        set(0xF7, "RST $30");
        set(0xF8, "LD HL,SP#8");
        set(0xF9, "LD SP,HL");
        set(0xFA, "LD A,($16)");
        set(0xFB, "EI");
        set(0xFE, "CP $8");
        set(0xFF, "RST $38");
        // 0xD3/DB/DD/E3/E4/EB/EC/ED/F4/FC/FD are undefined: left empty -> "??".
        return t;
    }();
    return table;
}

std::string hex2(const unsigned value) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string out(2, '0');
    out.at(0) = digits[(value >> 4u) & 0x0Fu];
    out.at(1) = digits[static_cast<unsigned>(value) & 0x0Fu];
    return out;
}

std::string hex4(const unsigned value) {
    return hex2((value >> 8u) & 0xFFu) + hex2(static_cast<unsigned>(value) & 0xFFu);
}

std::string render(const std::string& format, const std::array<std::uint8_t, 3>& bytes,
                   const std::uint16_t address) {
    std::string out;
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format.compare(i, 3, "$16") == 0) {
            out += '$' +
                   hex4(static_cast<unsigned>(bytes.at(1)) | (static_cast<unsigned>(bytes.at(2)) << 8u));
            i += 2;
        } else if (format.compare(i, 2, "$8") == 0) {
            out += '$' + hex2(bytes.at(1));
            i += 1;
        } else if (format.compare(i, 2, "@8") == 0) {
            const auto next = static_cast<unsigned>(address) + 2u;
            const auto target =
                (next + static_cast<unsigned>(static_cast<std::int8_t>(bytes.at(1)))) & 0xFFFFu;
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
    constexpr std::array<const char*, 8> regs{"B", "C", "D", "E", "H", "L", "(HL)", "A"};
    constexpr std::array<const char*, 8> shifts{
        "RLC", "RRC", "RL", "RR", "SLA", "SRA", "SWAP", "SRL",
    };
    if (opcode < 0x40) {
        return std::string(shifts.at(opcode >> 3u)) + " " + regs.at(opcode & 7u);
    }
    const auto bit = std::to_string((static_cast<unsigned>(opcode) >> 3u) & 7u);
    if (opcode < 0x80) {
        return std::string("BIT ") + bit + "," + regs.at(opcode & 7u);
    }
    if (opcode < 0xC0) {
        return std::string("RES ") + bit + "," + regs.at(opcode & 7u);
    }
    return std::string("SET ") + bit + "," + regs.at(opcode & 7u);
}

} // namespace

disassembly_t disassemble(const std::uint16_t address, const std::array<std::uint8_t, 3>& bytes) {
    disassembly_t result;
    result.address = address;
    result.bytes = bytes;
    if (bytes.at(0) == 0xCB) {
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
