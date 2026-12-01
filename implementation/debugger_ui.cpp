#include "debugger_ui.h"

#include "debugger.h"
#include "hex_util.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string_view>
#include <utility>

namespace gb {
namespace {

// Panel layout: the row of each line or section. Each section's heading is
// on the row above its first row.
constexpr std::size_t title_row = 0;
constexpr std::size_t help_row = 1;
constexpr std::size_t registers_heading_row = 3;
constexpr std::size_t registers_row = 4;
constexpr std::size_t register_pairs_row = 5;
constexpr std::size_t flags_row = 6;
constexpr std::size_t hardware_heading_row = 8;
constexpr std::size_t ppu_state_row = 9;
constexpr std::size_t system_state_row = 10;
constexpr std::size_t disasm_first_row = 13;
constexpr std::size_t disasm_rows = 9;
constexpr std::size_t disasm_rows_before_pc = 4;
constexpr std::size_t memory_first_row = 24;
constexpr std::size_t memory_rows = 16;
constexpr std::size_t log_first_row = 42;
constexpr std::size_t log_rows = 18;
constexpr std::size_t breakpoint_first_row = 62;
constexpr std::size_t breakpoint_rows = 5;
constexpr std::size_t status_row = 68;
constexpr std::size_t footer_row = status_row + 1;
// Log columns: instruction bytes ("XX XX XX") and disassembly text.
constexpr std::size_t log_bytes_width = 8;
constexpr std::size_t log_text_width = 14;
constexpr std::size_t breakpoints_per_row = 12;

// Bytes per hex dump row; rows start at multiples of it.
constexpr unsigned memory_row_bytes = 16;
constexpr std::string_view hex_digits = "0123456789ABCDEF";

[[nodiscard]] constexpr std::uint16_t memory_row_start(const std::uint16_t address) noexcept {
    return static_cast<std::uint16_t>(address & ~(memory_row_bytes - 1u));
}

std::string disasm_bytes(const std::array<std::uint8_t, 3>& bytes, const std::uint8_t length) {
    std::string out;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i != 0) {
            out += ' ';
        }
        out += i < length ? hex2(bytes.at(i)) : "--";
    }
    return out;
}

std::string hex_dump_row(const debugger_t& debugger, const std::uint16_t address) {
    std::string row = " " + hex4(address) + "  ";
    std::string ascii;
    for (unsigned i = 0; i < memory_row_bytes; ++i) {
        const auto value = debugger.read_memory(static_cast<std::uint16_t>(address + i));
        row += hex2(value) + ' ';
        const auto ch = static_cast<char>(value);
        ascii += (value >= ' ' && value <= '~') ? ch : '.'; // printable ASCII
    }
    return row + ascii;
}

std::string pad_right(std::string text, const std::size_t width) {
    if (text.size() > width) {
        text.resize(width);
    }
    text.append(width - text.size(), ' ');
    return text;
}

} // namespace

void debugger_view_t::scroll_memory(const int row_delta) {
    const auto delta = static_cast<std::uint16_t>(row_delta * static_cast<int>(memory_row_bytes));
    memory_address_ = static_cast<std::uint16_t>(memory_address_ + delta);
}

void debugger_view_t::begin_input(const input_kind kind) {
    input_kind_ = kind;
    input_text_.clear();
}

void debugger_view_t::input_char(const char character) {
    if (input_kind_ == input_kind::none || input_text_.size() >= 4) {
        return;
    }
    const auto upper = static_cast<char>(std::toupper(static_cast<unsigned char>(character)));
    if ((upper >= '0' && upper <= '9') || (upper >= 'A' && upper <= 'F')) {
        input_text_ += upper;
    }
}

void debugger_view_t::backspace() {
    if (!input_text_.empty()) {
        input_text_.pop_back();
    }
}

void debugger_view_t::cancel_input() {
    input_kind_ = input_kind::none;
    input_text_.clear();
    status_ = "Input cancelled";
}

void debugger_view_t::confirm_input(debugger_t& debugger) {
    if (input_kind_ == input_kind::none) {
        return;
    }
    const auto kind = input_kind_;
    const auto text = input_text_;
    cancel_input();
    if (text.empty()) {
        return;
    }
    // input_char() accepts only (upper-case) hex digits.
    std::size_t value = 0;
    for (const auto character : text) {
        value = (value * hex_digits.size()) + hex_digits.find(character);
    }
    const auto address = static_cast<std::uint16_t>(value);
    if (kind == input_kind::memory_goto) {
        memory_address_ = memory_row_start(address);
        status_ = "Memory view at $" + hex4(memory_address_);
    } else {
        debugger.add_breakpoint(address);
        status_ = "Breakpoint added at $" + hex4(address);
    }
}

debugger_view_t::panel debugger_view_t::compose(const debugger_t& debugger) const {
    panel out;
    const auto cpu = debugger.cpu();
    const auto hardware = debugger.state();
    auto& lines = out.lines;

    lines.at(title_row) = std::string(" GB DEBUGGER   ") + (debugger.paused() ? "PAUSED" : "RUNNING") +
               "   PC=$" + hex4(cpu.pc);
    lines.at(help_row) = " F1/` panel F5=run F6=pause F10=step F12=reset B=bp Shift+B=addr X=clear G=goto";

    lines.at(registers_heading_row) = " REGISTERS";
    lines.at(registers_row) = " A=" + hex2(cpu.a) + " F=" + hex2(cpu.f) + "  B=" + hex2(cpu.b) +
               " C=" + hex2(cpu.c) + "  D=" + hex2(cpu.d) + " E=" + hex2(cpu.e) +
               "  H=" + hex2(cpu.h) + " L=" + hex2(cpu.l);
    lines.at(register_pairs_row) = " AF=" + hex4(cpu.af) + " BC=" + hex4(cpu.bc) + " DE=" + hex4(cpu.de) +
               " HL=" + hex4(cpu.hl) + " PC=" + hex4(cpu.pc) + " SP=" + hex4(cpu.sp);
    lines.at(flags_row) = std::string(" Z=") + (cpu.zero ? "1" : "0") + " N=" + (cpu.subtract ? "1" : "0") +
               " H=" + (cpu.half_carry ? "1" : "0") + " C=" + (cpu.carry ? "1" : "0") +
               "  IME=" + (cpu.ime ? "1" : "0") + " HALT=" + (cpu.halted ? "1" : "0") +
               " STOP=" + (cpu.stopped ? "1" : "0");

    lines.at(hardware_heading_row) = " HARDWARE STATE";
    lines.at(ppu_state_row) = " LY=" + hex2(hardware.ly) + " LYC=" + hex2(hardware.lyc) +
               " MODE=" + std::to_string(hardware.ppu_mode) +
               " DOT=" + std::to_string(hardware.ppu_dot) + " LCDC=" + hex2(hardware.lcdc) +
               " STAT=" + hex2(hardware.stat);
    lines.at(system_state_row) = " DIV=" + hex2(hardware.div) + " TIMA=" + hex2(hardware.tima) +
                " IF=" + hex2(hardware.if_) + " IE=" + hex2(hardware.ie) +
                " ROMB=" + std::to_string(hardware.rom_bank) +
                " RAMB=" + std::to_string(hardware.ram_bank);

    lines.at(disasm_first_row - 1) = " DISASSEMBLY  (next instruction starts with >)";
    const auto window = debugger.disassemble_around(cpu.pc, disasm_rows_before_pc, disasm_rows);
    for (std::size_t i = 0; i < window.size() && i < disasm_rows; ++i) {
        const auto& instruction = window.at(i);
        const bool at_pc = instruction.address == cpu.pc;
        if (at_pc) {
            out.highlight_row = static_cast<int>(disasm_first_row + i);
        }
        lines.at(disasm_first_row + i) = std::string(at_pc ? ">" : " ") + hex4(instruction.address) +
                                      "  " + disasm_bytes(instruction.bytes, instruction.length) +
                                      "  " + instruction.text;
    }

    lines.at(memory_first_row - 1) = " MEMORY  G=goto  Up/Dn=16B  PgUp/PgDn=256B";
    for (std::size_t i = 0; i < memory_rows; ++i) {
        const auto address = static_cast<std::uint16_t>(memory_row_start(memory_address_) +
                                                        (static_cast<unsigned>(i) * memory_row_bytes));
        lines.at(memory_first_row + i) = hex_dump_row(debugger, address);
    }

    lines.at(log_first_row - 1) = " LOG (most recent instructions)";
    const auto& log = debugger.log();
    const auto shown = std::min(log.size(), log_rows);
    if (shown == 0) {
        lines.at(log_first_row) = " (empty - step or run with the panel open)";
    } else {
        const auto first = log.size() - shown;
        for (std::size_t i = 0; i < shown; ++i) {
            const auto& entry = log.at(first + i);
            std::string row = " " + hex4(entry.pc) + " " +
                              pad_right(disasm_bytes(entry.bytes, entry.length), log_bytes_width) + " " +
                              pad_right(entry.text, log_text_width) + " AF=" + hex4(entry.af) +
                              " BC=" + hex4(entry.bc) + " DE=" + hex4(entry.de) +
                              " HL=" + hex4(entry.hl) + " SP=" + hex4(entry.sp);
            lines.at(log_first_row + i) = std::move(row);
        }
    }

    lines.at(breakpoint_first_row - 1) = " BREAKPOINTS  (B=toggle at PC, Shift+B=address, X=clear)";
    const auto& breakpoints = debugger.breakpoints();
    if (breakpoints.empty()) {
        lines.at(breakpoint_first_row) = " (none)";
    } else {
        std::size_t index = 0;
        for (std::size_t line = 0; line < breakpoint_rows && index < breakpoints.size(); ++line) {
            std::string row = " ";
            for (std::size_t column = 0; column < breakpoints_per_row && index < breakpoints.size();
                 ++column, ++index) {
                row += "$" + hex4(breakpoints.at(index)) + " ";
            }
            lines.at(breakpoint_first_row + line) = std::move(row);
        }
    }

    if (input_kind_ != input_kind::none) {
        lines.at(status_row) =
            std::string(" ") +
            (input_kind_ == input_kind::memory_goto ? "MEMORY GOTO: " : "BREAKPOINT ADDR: ") +
            input_text_ + "_";
    } else {
        lines.at(status_row) = " " + status_;
    }
    lines.at(footer_row) = " Esc=close panel (Esc again quits)  `=toggle panel";
    return out;
}

} // namespace gb
