#ifndef GB_EMULATOR_DEBUGGER_H
#define GB_EMULATOR_DEBUGGER_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "disassembler.h"

namespace gb {
class emulator_t;

// Instruction-level debugger. It inspects the live emulator only: there is
// no shadow CPU/memory state, and the emulator executes only while step() or
// run_for() is called, so nothing runs in the background while paused.
class debugger_t {
  public:
    // Live CPU state snapshot (hex display values are formatted by the UI).
    struct cpu_state {
        std::uint8_t a{}, f{}, b{}, c{}, d{}, e{}, h{}, l{};
        std::uint16_t af{}, bc{}, de{}, hl{}, pc{}, sp{};
        bool zero{}, subtract{}, half_carry{}, carry{};
        bool ime{}, halted{}, stopped{};
    };

    // Live hardware state snapshot for the state panel.
    struct hardware_state {
        std::uint8_t ly{}, lyc{}, ppu_mode{}, lcdc{}, stat{}, div{}, tima{}, if_{}, ie{};
        unsigned ppu_dot{};
        unsigned rom_bank{}, ram_bank{};
    };

    // One logged instruction: PC, raw bytes, disassembly, and the register
    // state as it was *before* the instruction executed.
    struct log_entry {
        std::uint16_t pc{};
        std::array<std::uint8_t, 3> bytes{};
        std::uint8_t length{1};
        std::string text;
        std::uint16_t af{}, bc{}, de{}, hl{}, sp{};
    };

    // Instructions kept in the execution log by default.
    static constexpr std::size_t default_log_limit = 1024;
    explicit debugger_t(emulator_t& emulator, std::size_t log_limit = default_log_limit);
    debugger_t(const debugger_t&) = delete;
    debugger_t& operator=(const debugger_t&) = delete;
    debugger_t(debugger_t&&) = delete;
    debugger_t& operator=(debugger_t&&) = delete;
    ~debugger_t() = default;

    // --- execution control -------------------------------------------------
    void step(); // execute exactly one instruction, then pause
    // Run up to max_cycles of emulation, checking breakpoints between
    // instructions. Returns true if a breakpoint stopped execution.
    bool run_for(std::uint64_t max_cycles);
    void pause() noexcept {
        paused_ = true;
    }
    void resume() noexcept {
        paused_ = false;
        skip_breakpoint_ = true;
    }
    [[nodiscard]] bool paused() const noexcept {
        return paused_;
    }
    // Resets the emulator (through the boot ROM when `boot_rom` is set and
    // one is loaded) and clears the instruction log; breakpoints are kept.
    void reset(bool boot_rom = false);

    // --- breakpoints -------------------------------------------------------
    void add_breakpoint(std::uint16_t address);
    void remove_breakpoint(std::uint16_t address);
    void toggle_breakpoint(std::uint16_t address);
    void clear_breakpoints();
    [[nodiscard]] bool has_breakpoint(std::uint16_t address) const;
    [[nodiscard]] const std::vector<std::uint16_t>& breakpoints() const noexcept {
        return breakpoints_;
    }

    // --- inspection (all read live emulator state) -------------------------
    [[nodiscard]] cpu_state cpu() const;
    [[nodiscard]] hardware_state state() const;
    [[nodiscard]] disassembly_t disassemble(std::uint16_t address) const;
    // `count` sequential instructions decoded starting at `start`.
    [[nodiscard]] std::vector<disassembly_t> disassemble_block(std::uint16_t start,
                                                               std::size_t count) const;
    // Up to `before` instructions leading into `pc`, then `pc` itself, then
    // the following instructions, `total` lines in total. Prefers an aligned
    // window slightly before `pc`; falls back to starting at `pc`.
    [[nodiscard]] std::vector<disassembly_t>
    disassemble_around(std::uint16_t pc, std::size_t before, std::size_t total) const;
    // Reads memory as stored, bypassing PPU/OAM/DMA access restrictions.
    [[nodiscard]] std::uint8_t read_memory(std::uint16_t address) const noexcept;
    [[nodiscard]] const std::deque<log_entry>& log() const noexcept {
        return log_;
    }
    [[nodiscard]] std::size_t log_limit() const noexcept {
        return log_limit_;
    }

  private:
    emulator_t& emulator_;
    std::size_t log_limit_;
    std::vector<std::uint16_t> breakpoints_;
    std::deque<log_entry> log_;
    bool paused_{}; // the emulator starts running
    bool skip_breakpoint_{};

    [[nodiscard]] log_entry capture(std::uint16_t pc) const;
    void record(log_entry entry);
};
} // namespace gb

#endif
