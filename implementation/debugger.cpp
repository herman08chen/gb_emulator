#include "debugger.h"

#include "emulator.h"

#include <iomanip>
#include <sstream>

namespace gb {

debugger_t::debugger_t(emulator_t& emulator, const std::size_t history_limit)
    : emulator_(emulator), history_limit_(history_limit) {}

void debugger_t::add_breakpoint(const std::uint16_t address) {
    breakpoints_.insert(address);
}

void debugger_t::remove_breakpoint(const std::uint16_t address) {
    breakpoints_.erase(address);
}

bool debugger_t::breakpoint(const std::uint16_t address) const {
    return breakpoints_.contains(address);
}

void debugger_t::record() {
    const auto state = emulator_.cpu().snapshot();
    std::ostringstream line;
    line << "CYC " << state.cycles << " PC " << std::hex << std::uppercase << std::setw(4)
         << std::setfill('0') << state.pc << " OP " << std::setw(2)
         << static_cast<unsigned>(emulator_.bus().read(state.pc)) << " AF " << std::setw(4)
         << static_cast<unsigned>((state.a << 8) | state.f) << " BC " << std::setw(4)
         << static_cast<unsigned>((state.b << 8) | state.c) << " DE " << std::setw(4)
         << static_cast<unsigned>((state.d << 8) | state.e) << " HL " << std::setw(4)
         << static_cast<unsigned>((state.h << 8) | state.l) << " SP " << std::setw(4) << state.sp;
    history_.push_back(line.str());
    while (history_.size() > history_limit_)
        history_.pop_front();
}

void debugger_t::step() {
    if (breakpoint(emulator_.cpu().program_counter())) {
        stopped_ = true;
        return;
    }
    record();
    emulator_.run_cycles(1);
}

void debugger_t::continue_run(const std::uint64_t cycles) {
    stopped_ = false;
    for (std::uint64_t i = 0; i < cycles && !stopped_; ++i)
        step();
}

std::string debugger_t::registers() const {
    const auto state = emulator_.cpu().snapshot();
    std::ostringstream out;
    out << std::hex << std::uppercase << "AF=" << ((state.a << 8) | state.f)
        << " BC=" << ((state.b << 8) | state.c) << " DE=" << ((state.d << 8) | state.e)
        << " HL=" << ((state.h << 8) | state.l) << " SP=" << state.sp << " PC=" << state.pc
        << " IME=" << state.ime << " HALT=" << state.halted;
    return out.str();
}

std::string debugger_t::disassemble(const std::uint16_t address) const {
    const auto opcode = emulator_.bus().read(address);
    std::ostringstream out;
    out << std::hex << std::uppercase << std::setw(4) << std::setfill('0') << address << ": "
        << std::setw(2) << static_cast<unsigned>(opcode);
    switch (opcode) {
    case 0x00:
        out << " NOP";
        break;
    case 0x76:
        out << " HALT";
        break;
    case 0xC3:
        out << " JP $" << std::setw(4) << emulator_.bus().read_u16(address + 1);
        break;
    case 0xCD:
        out << " CALL $" << std::setw(4) << emulator_.bus().read_u16(address + 1);
        break;
    case 0xCB:
        out << " CB " << std::setw(2) << static_cast<unsigned>(emulator_.bus().read(address + 1));
        break;
    default:
        out << " DB";
        break;
    }
    return out.str();
}
} // namespace gb
