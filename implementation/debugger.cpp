#include "debugger.h"

#include "emulator.h"
#include "hardware.h"

#include <algorithm>
#include <utility>

namespace gb {

debugger_t::debugger_t(emulator_t& emulator, const std::size_t log_limit)
    : emulator_(emulator), log_limit_(std::max<std::size_t>(log_limit, 1)) {}

debugger_t::log_entry debugger_t::capture(const std::uint16_t pc) const {
    std::array<std::uint8_t, 3> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes.at(i) = read_memory(static_cast<std::uint16_t>(pc + i));
    }
    const auto decoded = gb::disassemble(pc, bytes);
    const auto cpu = emulator_.cpu().snapshot();
    log_entry entry;
    entry.pc = pc;
    entry.bytes = decoded.bytes;
    entry.length = decoded.length;
    entry.text = decoded.text;
    entry.af = make_u16(cpu.a, cpu.f);
    entry.bc = make_u16(cpu.b, cpu.c);
    entry.de = make_u16(cpu.d, cpu.e);
    entry.hl = make_u16(cpu.h, cpu.l);
    entry.sp = cpu.sp;
    return entry;
}

void debugger_t::record(log_entry entry) {
    log_.push_back(std::move(entry));
    while (log_.size() > log_limit_) {
        log_.pop_front();
    }
}

void debugger_t::step() {
    const auto pc = emulator_.cpu().snapshot().pc;
    auto entry = capture(pc);
    // Normal instructions retire within a few dozen cycles. A halted/stopped
    // CPU retires nothing, so bound the wait to two frames of emulated time
    // (enough to wake on any interrupt) instead of a full second.
    constexpr std::uint64_t halted_wait_cycles = std::uint64_t{timing::dots_per_frame} * 2u;
    emulator_.run_instruction(halted_wait_cycles);
    record(std::move(entry));
    // The single step already moved past any breakpoint at the old PC.
    skip_breakpoint_ = false;
    paused_ = true;
}

bool debugger_t::run_for(const std::uint64_t max_cycles) {
    auto budget = max_cycles;
    while (budget > 0) {
        const auto pc = emulator_.cpu().snapshot().pc;
        if (skip_breakpoint_) {
            skip_breakpoint_ = false; // resume from the paused PC exactly once
        } else if (has_breakpoint(pc)) {
            paused_ = true;
            return true;
        }
        auto entry = capture(pc);
        const auto used = emulator_.run_instruction(budget);
        record(std::move(entry));
        if (used >= budget) {
            break;
        }
        budget -= used;
    }
    return false;
}

void debugger_t::reset(const bool boot_rom) {
    emulator_.reset(boot_rom);
    log_.clear();
    skip_breakpoint_ = false;
}

void debugger_t::add_breakpoint(const std::uint16_t address) {
    const auto position = std::ranges::lower_bound(breakpoints_, address);
    if (position == breakpoints_.end() || *position != address) {
        breakpoints_.insert(position, address);
    }
}

void debugger_t::remove_breakpoint(const std::uint16_t address) {
    const auto position = std::ranges::lower_bound(breakpoints_, address);
    if (position != breakpoints_.end() && *position == address) {
        breakpoints_.erase(position);
    }
}

void debugger_t::toggle_breakpoint(const std::uint16_t address) {
    if (has_breakpoint(address)) {
        remove_breakpoint(address);
    } else {
        add_breakpoint(address);
    }
}

void debugger_t::clear_breakpoints() {
    breakpoints_.clear();
}

bool debugger_t::has_breakpoint(const std::uint16_t address) const {
    return std::ranges::binary_search(breakpoints_, address);
}

debugger_t::cpu_state debugger_t::cpu() const {
    const auto snapshot = emulator_.cpu().snapshot();
    cpu_state out;
    out.a = snapshot.a;
    out.f = snapshot.f;
    out.b = snapshot.b;
    out.c = snapshot.c;
    out.d = snapshot.d;
    out.e = snapshot.e;
    out.h = snapshot.h;
    out.l = snapshot.l;
    out.af = make_u16(snapshot.a, snapshot.f);
    out.bc = make_u16(snapshot.b, snapshot.c);
    out.de = make_u16(snapshot.d, snapshot.e);
    out.hl = make_u16(snapshot.h, snapshot.l);
    out.pc = snapshot.pc;
    out.sp = snapshot.sp;
    out.zero = (snapshot.f & cpu_flag::z) != 0;
    out.subtract = (snapshot.f & cpu_flag::n) != 0;
    out.half_carry = (snapshot.f & cpu_flag::h) != 0;
    out.carry = (snapshot.f & cpu_flag::c) != 0;
    out.ime = snapshot.ime;
    out.halted = snapshot.halted;
    out.stopped = snapshot.stopped;
    return out;
}

debugger_t::hardware_state debugger_t::state() const {
    const auto& bus = emulator_.bus();
    hardware_state out;
    out.ly = bus.read_unrestricted(io::ly);
    out.lyc = bus.read_unrestricted(io::lyc);
    out.ppu_mode = bus.ppu_mode();
    out.ppu_dot = emulator_.ppu().dot();
    out.lcdc = bus.read_unrestricted(io::lcdc);
    out.stat = bus.read_unrestricted(io::stat);
    out.div = bus.read_unrestricted(io::div);
    out.tima = bus.read_unrestricted(io::tima);
    out.if_ = bus.interrupt_flags();
    out.ie = bus.interrupt_enable();
    const auto* cartridge = bus.cartridge();
    out.rom_bank = cartridge ? cartridge->current_rom_bank() : 0;
    out.ram_bank = cartridge ? cartridge->current_ram_bank() : 0;
    return out;
}

disassembly_t debugger_t::disassemble(const std::uint16_t address) const {
    std::array<std::uint8_t, 3> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes.at(i) = read_memory(static_cast<std::uint16_t>(address + i));
    }
    return gb::disassemble(address, bytes);
}

std::vector<disassembly_t> debugger_t::disassemble_block(const std::uint16_t start,
                                                         const std::size_t count) const {
    std::vector<disassembly_t> out;
    out.reserve(count);
    auto address = start;
    for (std::size_t i = 0; i < count; ++i) {
        auto decoded = disassemble(address);
        address = static_cast<std::uint16_t>(address + decoded.length);
        out.push_back(std::move(decoded));
    }
    return out;
}

std::vector<disassembly_t> debugger_t::disassemble_around(const std::uint16_t pc,
                                                          const std::size_t before,
                                                          const std::size_t total) const {
    // Decoding backwards is ambiguous, so try aligned starts shortly before
    // PC: decode forward and keep the window only if it lands exactly on PC.
    const auto max_back = std::min<std::uint16_t>(8, pc);
    for (unsigned back = max_back + 1; back-- > 0;) { // largest aligned window first
        const auto start = static_cast<std::uint16_t>(pc - back);
        std::vector<disassembly_t> prefix;
        auto address = start;
        while (address < pc) {
            auto decoded = disassemble(address);
            const auto next = static_cast<std::uint16_t>(address + decoded.length);
            if (next > pc) {
                break; // overshoot: not aligned
            }
            prefix.push_back(std::move(decoded));
            address = next;
        }
        if (address != pc) {
            continue;
        }
        if (prefix.size() > before) {
            prefix.erase(prefix.begin(), prefix.end() - static_cast<std::ptrdiff_t>(before));
        }
        std::vector<disassembly_t> out = std::move(prefix);
        auto at_pc = disassemble(pc);
        const auto length = at_pc.length;
        out.push_back(std::move(at_pc));
        const auto after = total > out.size() ? total - out.size() : 0;
        if (after > 0) {
            auto following = disassemble_block(static_cast<std::uint16_t>(pc + length), after);
            out.insert(out.end(), std::make_move_iterator(following.begin()),
                       std::make_move_iterator(following.end()));
        }
        return out;
    }
    return disassemble_block(pc, total);
}

std::uint8_t debugger_t::read_memory(const std::uint16_t address) const noexcept {
    return emulator_.bus().read_unrestricted(address);
}

} // namespace gb
