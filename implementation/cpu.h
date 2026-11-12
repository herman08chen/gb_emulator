//
// Created by herman on 9/27/26.
//

#ifndef GB_EMULATOR_CPU_H
#define GB_EMULATOR_CPU_H
#include <array>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <type_traits>

#include "memory_bus.h"
#include "operands.h"

namespace gb {
template <auto> inline constexpr bool dependent_false_v = false;

class cpu_t {
  public:
    using u8 = std::uint8_t;
    using u16 = std::uint16_t;
    using cycles_t = std::uint64_t;
    using instruction_fn = void (cpu_t::*)();

    struct state {
        u8 a, f, b, c, d, e, h, l;
        u16 sp, pc;
        bool ime;
        bool halted;
        bool stopped;
        cycles_t cycles;
    };

    enum class reset_mode { post_boot, boot_rom };

    explicit cpu_t(memory_bus_t& memory_bus) noexcept : bus(memory_bus) {
        reset();
    }

    void reset(const reset_mode mode = reset_mode::post_boot) noexcept {
        if (mode == reset_mode::post_boot) {
            a = 0x01;
            f = 0xB0;
            b = 0x00;
            c = 0x13;
            d = 0x00;
            e = 0xD8;
            h = 0x01;
            l = 0x4D;
            sp = 0xFFFE;
            pc = 0x0100;
        } else {
            a = b = c = d = e = f = h = l = 0;
            sp = 0;
            pc = 0;
        }
        cycles_until_next_op = 0;
        micro_instruction_active_ = false;
        micro_stage_ = 0;
        pending_idu_access_ = 0;
        interrupt_active_ = false;
        interrupt_stage_ = 0;
        interrupt_cancelled_ = false;
        total_cycles = 0;
        ime = false;
        ime_enable_delay = 0;
        halted = false;
        stopped = false;
        halt_bug = false;
    }

    void step() {
        ++total_cycles;
        if (pending_idu_access_ != 0) {
            // The increment/decrement unit access of the previous instruction
            // reaches the bus in this machine cycle.
            bus.oam_bug_idu(pending_idu_access_);
            pending_idu_access_ = 0;
        }
        if (interrupt_active_) {
            if (interrupt_stage_ == 2) {
                // The implied decrement of the stack pointer drives the
                // address bus in the cycle before the first push. The DMG OAM
                // corruption bug depends on that access.
                bus.oam_bug_idu(sp);
            } else if (interrupt_stage_ == 3) {
                // The upper PC byte is pushed first. On real hardware IE and
                // IF are re-sampled after this write, so a push that
                // overwrites IE can cancel a dispatch that was already in
                // progress.
                --sp;
                // The write shares its machine cycle with the second
                // decrement of the stack pointer.
                bus.oam_bug_write(sp, static_cast<u8>(pc >> 8));
                const u8 pending =
                    static_cast<u8>(bus.interrupt_flags() & bus.interrupt_enable());
                if (pending == 0) {
                    // Cancelled dispatch: IF stays untouched and PC is set to
                    // 0x0000 in stage 4. The lower-byte push still happens and
                    // the remaining dispatch cycles are still consumed.
                    interrupt_cancelled_ = true;
                } else {
                    u8 m = 0x01;
                    u16 v = 0x0040;
                    while ((pending & m) == 0) {
                        m = static_cast<u8>(m << 1);
                        v += 8;
                    }
                    interrupt_vector_ = v;
                    interrupt_mask_ = m;
                    bus.write(0xFF0F, static_cast<u8>(bus.interrupt_flags() & ~interrupt_mask_));
                }
            } else if (interrupt_stage_ == 4) {
                --sp;
                bus.write(sp, static_cast<u8>(pc));
                // A cancelled dispatch resumes at 0x0000, not at the vector.
                pc = interrupt_cancelled_ ? 0x0000 : interrupt_vector_;
            }
            ++interrupt_stage_;
            if (cycles_until_next_op != 0) {
                cycles_until_next_op--;
            }
            if (cycles_until_next_op == 0)
                interrupt_active_ = false;
            return;
        }
        if (micro_instruction_active_) {
            execute_micro_stage();
            if (cycles_until_next_op != 0) {
                cycles_until_next_op--;
            }
            if (cycles_until_next_op == 0) {
                micro_instruction_active_ = false;
                retire_instruction();
            }
            return;
        }
        if (cycles_until_next_op != 0) {
            --cycles_until_next_op;
            return;
        }
        if (stopped) {
            if ((bus.interrupt_flags() & 0x10u) == 0)
                return;
            stopped = false;
        }
        if (halted) {
            const u8 if_reg = bus.interrupt_flags();
            const u8 ie_reg = bus.interrupt_enable();
            // On real DMG, HALT wakes up when:
            // - IME=1 and IE&IF != 0 (interrupt will be serviced)
            // - IME=0 and IF != 0 (any interrupt request wakes HALT, but not serviced)
            const bool wake = (ime && (if_reg & ie_reg) != 0) || (!ime && if_reg != 0);
            if (wake) {
                halted = false;
            } else {
                return;
            }
        }
        const u8 pending =
            static_cast<u8>(bus.interrupt_flags() & bus.interrupt_enable());
        if (pending != 0 && ime) {
            service_interrupt(pending);
            return;
        }
        const u8 opcode = bus.read(pc);
        if (begin_cycle_visible_instruction(opcode)) {
            return;
        }
        const instruction_fn current = opcode_table[opcode];
        if (current == nullptr) {
            throw_unimplemented(opcode);
        }
        (this->*current)();
        // The duration of every instruction comes from the timing table, so
        // that the legacy opcode path and the staged path cannot disagree
        // about it.
        cycles_until_next_op = instruction_machine_cycles(opcode);
        retire_instruction();
        if (cycles_until_next_op != 0) {
            --cycles_until_next_op;
        }
    }

    [[nodiscard]] u16 program_counter() const noexcept {
        return pc;
    }
    [[nodiscard]] cycles_t cycles() const noexcept {
        return total_cycles;
    }
    [[nodiscard]] cycles_t instructions_retired() const noexcept {
        return instructions_retired_;
    }
    [[nodiscard]] cycles_t remaining_cycles() const noexcept {
        return cycles_until_next_op;
    }
    [[nodiscard]] state snapshot() const noexcept {
        return {
            a,           static_cast<u8>(f & 0xF0u), b, c, d, e, h, l, sp, pc, ime, halted, stopped,
            total_cycles};
    }

  private:
    u8 a{}, b{}, c{}, d{}, e{}, f{}, h{}, l{};
    u16 sp{}, pc{};
    cycles_t cycles_until_next_op{};
    cycles_t total_cycles{};
    cycles_t instructions_retired_{};
    bool ime{};
    cycles_t ime_enable_delay{};
    bool halted{};
    bool stopped{};
    bool halt_bug{};

    // Instructions in this path make their external bus transaction during
    // the corresponding machine cycle instead of during opcode dispatch.
    bool micro_instruction_active_{};
    u8 micro_opcode_{};
    u8 micro_stage_{};
    u8 micro_data_{};
    u8 micro_cb_opcode_{};
    u16 micro_address_{};
    // Address the 16-bit increment/decrement unit of the CPU drives onto the
    // bus in the next machine cycle (0 when there is none).
    u16 pending_idu_access_{};
    bool interrupt_active_{};
    bool interrupt_cancelled_{};
    u8 interrupt_stage_{};
    u16 interrupt_vector_{};
    u8 interrupt_mask_{};

    memory_bus_t& bus;

    void retire_instruction() noexcept {
        ++instructions_retired_;
        if (ime_enable_delay != 0) {
            --ime_enable_delay;
            if (ime_enable_delay == 0)
                ime = true;
        }
    }

    [[nodiscard]] static constexpr bool is_cycle_visible_instruction(const u8 opcode) noexcept {
        if (opcode >= 0x40 && opcode <= 0x7F) {
            return opcode != 0x76 && (((opcode >> 3) & 7) == 6 || (opcode & 7) == 6);
        }
        if (opcode >= 0x80 && opcode <= 0xBF) {
            return (opcode & 7) == 6;
        }
        if ((opcode & 0xC7) == 0x06 || opcode == 0x34 || opcode == 0x35 || opcode == 0x36 ||
            opcode == 0x02 || opcode == 0x12 || opcode == 0x0A || opcode == 0x1A ||
            opcode == 0x22 || opcode == 0x32 || opcode == 0x2A || opcode == 0x3A ||
            opcode == 0xF0 || opcode == 0xE0 || opcode == 0xF2 || opcode == 0xE2 ||
            opcode == 0xFA || opcode == 0xEA || opcode == 0x08 || opcode == 0xCB ||
            (opcode & 0xCF) == 0x01 || opcode == 0xC6 || opcode == 0xCE || opcode == 0xD6 ||
            opcode == 0xDE || opcode == 0xE6 || opcode == 0xEE || opcode == 0xF6 ||
            opcode == 0xFE || is_control_flow_micro_opcode(opcode) ||
            is_stack_micro_opcode(opcode) || opcode == 0x10 || opcode == 0xE8 || opcode == 0xF8) {
            return true;
        }
        return false;
    }

    [[nodiscard]] bool begin_cycle_visible_instruction(const u8 opcode) noexcept {
        if (!is_cycle_visible_instruction(opcode)) {
            return false;
        }
        micro_instruction_active_ = true;
        micro_opcode_ = opcode;
        micro_stage_ = 1;
        cycles_until_next_op = cycle_visible_instruction_cycles(opcode) - 1;
        return true;
    }

    // The timing of an opcode.
    //
    // `machine_cycles` is the number of machine cycles the instruction takes
    // and `not_taken_machine_cycles` the number of machine cycles a
    // conditional instruction takes when its condition is false (zero when the
    // instruction is not conditional).
    //
    // `read_mask` and `write_mask` hold the machine cycles of the bus
    // accesses of the instruction that are not part of its own instruction
    // stream: the data access of a load or a store, the read and the write of
    // a read-modify-write instruction and the stack accesses of a push, a pop,
    // a call and a return. Bit N of a mask stands for the machine cycle N+1.
    // A zero mask means that the instruction performs no such access. The
    // accesses of a conditional instruction describe the form in which its
    // condition holds; the other form performs no access at all.
    struct opcode_timing {
        u8 machine_cycles;
        u8 not_taken_machine_cycles;
        u8 read_mask;
        u8 write_mask;
    };

    // The timing of every opcode of the CPU.
    //
    // The number of machine cycles comes from the opcode timing table of the
    // "Game Boy Instruction Set" (gbz80(7)), the table that the Pandocs and
    // the gbdev optables reproduce. The machine cycle of every bus access
    // comes from Blargg's `mem_timing` test ROM, which measures the access
    // cycles on real DMG hardware, cross-checked against SameBoy's
    // `Core/sm83_cpu.c`, whose CPU performs one bus access per machine cycle.
    //
    // The machine cycle is counted from the opcode fetch, which is the first
    // machine cycle of the instruction.
    static constexpr std::array<opcode_timing, 256> opcode_timings{{
        {1, 1, 0, 0},
        {3, 3, 0, 0},
        {2, 2, 0, 2},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {5, 5, 0, 24},
        {2, 2, 0, 0},
        {2, 2, 2, 0},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 0, 0},
        {3, 3, 0, 0},
        {2, 2, 0, 2},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {3, 3, 0, 0},
        {2, 2, 0, 0},
        {2, 2, 2, 0},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {3, 2, 0, 0},
        {3, 3, 0, 0},
        {2, 2, 0, 2},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {3, 2, 0, 0},
        {2, 2, 0, 0},
        {2, 2, 2, 0},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {3, 2, 0, 0},
        {3, 3, 0, 0},
        {2, 2, 0, 2},
        {2, 2, 0, 0},
        {3, 3, 2, 4},
        {3, 3, 2, 4},
        {3, 3, 0, 4},
        {1, 1, 0, 0},
        {3, 2, 0, 0},
        {2, 2, 0, 0},
        {2, 2, 2, 0},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {2, 2, 0, 2},
        {2, 2, 0, 2},
        {2, 2, 0, 2},
        {2, 2, 0, 2},
        {2, 2, 0, 2},
        {2, 2, 0, 2},
        {1, 1, 0, 0},
        {2, 2, 0, 2},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {1, 1, 0, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {5, 2, 12, 0},
        {3, 3, 6, 0},
        {4, 3, 0, 0},
        {4, 4, 0, 0},
        {6, 3, 0, 48},
        {4, 4, 0, 12},
        {2, 2, 0, 0},
        {4, 4, 0, 12},
        {5, 2, 12, 0},
        {4, 4, 6, 0},
        {4, 3, 0, 0},
        {2, 2, 0, 0},
        {6, 3, 0, 48},
        {6, 6, 0, 48},
        {2, 2, 0, 0},
        {4, 4, 0, 12},
        {5, 2, 12, 0},
        {3, 3, 6, 0},
        {4, 3, 0, 0},
        {0, 0, 0, 0},
        {6, 3, 0, 48},
        {4, 4, 0, 12},
        {2, 2, 0, 0},
        {4, 4, 0, 12},
        {5, 2, 12, 0},
        {4, 4, 6, 0},
        {4, 3, 0, 0},
        {0, 0, 0, 0},
        {6, 3, 0, 48},
        {0, 0, 0, 0},
        {2, 2, 0, 0},
        {4, 4, 0, 12},
        {3, 3, 0, 4},
        {3, 3, 6, 0},
        {2, 2, 0, 2},
        {0, 0, 0, 0},
        {0, 0, 0, 0},
        {4, 4, 0, 12},
        {2, 2, 0, 0},
        {4, 4, 0, 12},
        {4, 4, 0, 0},
        {1, 1, 0, 0},
        {4, 4, 0, 8},
        {0, 0, 0, 0},
        {0, 0, 0, 0},
        {0, 0, 0, 0},
        {2, 2, 0, 0},
        {4, 4, 0, 12},
        {3, 3, 4, 0},
        {3, 3, 6, 0},
        {2, 2, 2, 0},
        {1, 1, 0, 0},
        {0, 0, 0, 0},
        {4, 4, 0, 12},
        {2, 2, 0, 0},
        {4, 4, 0, 12},
        {3, 3, 0, 0},
        {2, 2, 0, 0},
        {4, 4, 8, 0},
        {1, 1, 0, 0},
        {0, 0, 0, 0},
        {0, 0, 0, 0},
        {2, 2, 0, 0},
        {4, 4, 0, 12},
    }};

    // The timing of the operations of the CB prefix, indexed by the operation
    // opcode. The prefix itself is the first machine cycle of the
    // instruction, so the entry holds the duration of the whole instruction.
    static constexpr std::array<opcode_timing, 256> cb_opcode_timings{{
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {3, 0, 4, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {3, 0, 4, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {3, 0, 4, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {3, 0, 4, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {3, 0, 4, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {3, 0, 4, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {3, 0, 4, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {3, 0, 4, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {2, 0, 0, 0},
        {4, 0, 4, 8},
        {2, 0, 0, 0},
    }};

    // The duration of an instruction. The CB prefix takes the duration of the
    // operation that follows it, which the CB path reads from
    // `cb_opcode_timings`.
    [[nodiscard]] static constexpr cycles_t instruction_machine_cycles(const u8 opcode) noexcept {
        return opcode_timings[opcode].machine_cycles;
    }

    // The duration of an instruction of the staged path. A conditional
    // instruction is one machine cycle shorter when its condition is false.
    [[nodiscard]] static constexpr cycles_t staged_machine_cycles(const u8 opcode,
                                                                  const bool taken) noexcept {
        const opcode_timing& timing = opcode_timings[opcode];
        if (!taken && timing.not_taken_machine_cycles != 0) {
            return timing.not_taken_machine_cycles;
        }
        return timing.machine_cycles;
    }

    [[nodiscard]] static constexpr bool is_control_flow_micro_opcode(const u8 opcode) noexcept {
        return opcode == 0x18 || opcode == 0x20 || opcode == 0x28 || opcode == 0x30 ||
               opcode == 0x38 || opcode == 0xC2 || opcode == 0xCA || opcode == 0xD2 ||
               opcode == 0xDA || opcode == 0xC3 || opcode == 0xC4 || opcode == 0xCC ||
               opcode == 0xCD || opcode == 0xD4 || opcode == 0xDC || opcode == 0xC0 ||
               opcode == 0xC8 || opcode == 0xD0 || opcode == 0xD8 || opcode == 0xC9 ||
               opcode == 0xD9 || (opcode & 0xC7u) == 0xC7;
    }

    [[nodiscard]] static constexpr bool is_stack_micro_opcode(const u8 opcode) noexcept {
        return (opcode & 0xCFu) == 0xC5 || (opcode & 0xCFu) == 0xC1;
    }

    [[nodiscard]] bool condition_for_opcode(const u8 opcode) const noexcept {
        switch (opcode) {
        case 0x20:
        case 0xC2:
        case 0xC4:
        case 0xC0:
            return !get_flag<flag_bits::z>();
        case 0x28:
        case 0xCA:
        case 0xCC:
        case 0xC8:
            return get_flag<flag_bits::z>();
        case 0x30:
        case 0xD2:
        case 0xD4:
        case 0xD0:
            return !get_flag<flag_bits::c>();
        case 0x38:
        case 0xDA:
        case 0xDC:
        case 0xD8:
            return get_flag<flag_bits::c>();
        default:
            return true;
        }
    }

    // The duration of an instruction of the staged path. The conditional
    // instructions take one machine cycle less when their condition is false.
    [[nodiscard]] cycles_t cycle_visible_instruction_cycles(const u8 opcode) const noexcept {
        return staged_machine_cycles(opcode, condition_for_opcode(opcode));
    }

    [[nodiscard]] u8 read_register_index(const unsigned index) const noexcept {
        switch (index) {
        case 0:
            return b;
        case 1:
            return c;
        case 2:
            return d;
        case 3:
            return e;
        case 4:
            return h;
        case 5:
            return l;
        case 7:
            return a;
        default:
            return 0;
        }
    }

    void write_register_index(const unsigned index, const u8 value) noexcept {
        switch (index) {
        case 0:
            b = value;
            break;
        case 1:
            c = value;
            break;
        case 2:
            d = value;
            break;
        case 3:
            e = value;
            break;
        case 4:
            h = value;
            break;
        case 5:
            l = value;
            break;
        case 7:
            a = value;
            break;
        default:
            break;
        }
    }

    void apply_alu(const unsigned operation, const u8 value) noexcept {
        switch (operation) {
        case 0:
            add_to_a(value, false);
            break;
        case 1:
            add_to_a(value, true);
            break;
        case 2:
            subtract_from_a(value, false, true);
            break;
        case 3:
            subtract_from_a(value, true, true);
            break;
        case 4:
            a = static_cast<u8>(a & value);
            set_flag<flag_bits::z>(a == 0);
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(true);
            set_flag<flag_bits::c>(false);
            break;
        case 5:
            a = static_cast<u8>(a ^ value);
            set_flag<flag_bits::z>(a == 0);
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(false);
            set_flag<flag_bits::c>(false);
            break;
        case 6:
            a = static_cast<u8>(a | value);
            set_flag<flag_bits::z>(a == 0);
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(false);
            set_flag<flag_bits::c>(false);
            break;
        case 7:
            compare_a(value);
            break;
        default:
            break;
        }
    }

    void add_to_a(const u8 value, const bool with_carry) noexcept {
        const u8 carry = with_carry ? static_cast<u8>(get_flag<flag_bits::c>()) : u8{0};
        const unsigned result = static_cast<unsigned>(a) + value + carry;
        const u8 output = static_cast<u8>(result);
        set_flag<flag_bits::z>(output == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(((a & 0x0Fu) + (value & 0x0Fu) + carry) > 0x0F);
        set_flag<flag_bits::c>(result > 0xFF);
        a = output;
    }

    void subtract_from_a(const u8 value, const bool with_carry, const bool store) noexcept {
        const unsigned carry = with_carry ? static_cast<unsigned>(get_flag<flag_bits::c>()) : 0u;
        const unsigned lhs = a;
        const unsigned rhs = static_cast<unsigned>(value) + carry;
        const u8 output = static_cast<u8>(lhs - rhs);
        set_flag<flag_bits::z>(output == 0);
        set_flag<flag_bits::n>(true);
        set_flag<flag_bits::h>((a & 0x0Fu) < ((value & 0x0Fu) + carry));
        set_flag<flag_bits::c>(lhs < rhs);
        if (store)
            a = output;
    }

    void compare_a(const u8 value) noexcept {
        subtract_from_a(value, false, false);
    }

    void execute_micro_stage() noexcept {
        if (execute_cb_micro_stage())
            return;
        if (execute_load_alu_micro_stage())
            return;
        if (execute_immediate_micro_stage())
            return;
        if (execute_address_micro_stage())
            return;
        if (execute_stack_micro_stage())
            return;
        (void)execute_control_flow_micro_stage();
    }

    [[nodiscard]] bool execute_cb_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        const auto immediate_address = static_cast<u16>(pc + (halt_bug ? 0 : 1));
        if (opcode == 0xCB) {
            if (micro_stage_ == 1) {
                micro_cb_opcode_ = bus.read(immediate_address);
                if ((micro_cb_opcode_ & 7u) == 6) {
                    // The CB prefixed operations with a memory operand take
                    // one machine cycle more than the ones with a register
                    // operand.
                    cycles_until_next_op = cb_opcode_timings[micro_cb_opcode_].machine_cycles - 1;
                }
                ++micro_stage_;
                if ((micro_cb_opcode_ & 7u) != 6) {
                    const unsigned target = micro_cb_opcode_ & 7u;
                    micro_data_ = read_register_index(target);
                    apply_cb_to_value(micro_cb_opcode_);
                    if ((micro_cb_opcode_ >> 6u) != 1) {
                        write_register_index(target, micro_data_);
                    }
                    advance_pc<>(1);
                    micro_instruction_active_ = false;
                    cycles_until_next_op = 0;
                }
                return true;
            }
            if (micro_stage_ == 2) {
                micro_data_ = bus.read(read<r16::HL>());
                apply_cb_to_value(micro_cb_opcode_);
                if ((micro_cb_opcode_ >> 6u) == 1) {
                    advance_pc<>(1);
                    micro_instruction_active_ = false;
                    cycles_until_next_op = 0;
                } else {
                    ++micro_stage_;
                }
                return true;
            }
            bus.write(read<r16::HL>(), micro_data_);
            advance_pc<>(1);
            micro_instruction_active_ = false;
            return true;
        }

        return false;
    }

    [[nodiscard]] bool execute_load_alu_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        const auto immediate_address = static_cast<u16>(pc + (halt_bug ? 0 : 1));
        if (opcode >= 0x40 && opcode <= 0x7F) {
            const unsigned destination = (opcode >> 3u) & 7;
            const unsigned source = opcode & 7;
            if (source == 6) {
                write_register_index(destination, bus.read(read<r16::HL>()));
            } else {
                bus.write(read<r16::HL>(), read_register_index(source));
            }
            advance_pc<>();
            return true;
        }
        if (opcode >= 0x80 && opcode <= 0xBF) {
            apply_alu((opcode >> 3u) & 7, bus.read(read<r16::HL>()));
            advance_pc<>();
            return true;
        }
        if ((opcode & 0xC7) == 0x06) {
            if (micro_stage_ == 1) {
                micro_data_ = bus.read(immediate_address);
                if (((opcode >> 3) & 7) == 6) {
                    ++micro_stage_;
                    return true;
                }
                write_register_index((opcode >> 3) & 7, micro_data_);
            } else {
                bus.write(read<r16::HL>(), micro_data_);
            }
            advance_pc<u8_imm::IMM8>();
            return true;
        }
        if (opcode == 0x34 || opcode == 0x35) {
            if (micro_stage_ == 1) {
                const u8 value = bus.read(read<r16::HL>());
                micro_data_ = static_cast<u8>(value + (opcode == 0x34 ? 1 : -1));
                set_flag<flag_bits::z>(micro_data_ == 0);
                set_flag<flag_bits::n>(opcode == 0x35);
                set_flag<flag_bits::h>(opcode == 0x34 ? (value & 0x0F) == 0x0F
                                                      : (value & 0x0F) == 0);
                ++micro_stage_;
                return true;
            }
            bus.write(read<r16::HL>(), micro_data_);
            advance_pc<>();
            return true;
        }
        if (opcode == 0x36) {
            if (micro_stage_ == 1) {
                micro_data_ = bus.read(immediate_address);
                ++micro_stage_;
                return true;
            }
            bus.write(read<r16::HL>(), micro_data_);
            advance_pc<u8_imm::IMM8>();
            return true;
        }

        return false;
    }

    [[nodiscard]] bool execute_immediate_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        const auto immediate_address = static_cast<u16>(pc + (halt_bug ? 0 : 1));
        if ((opcode & 0xCF) == 0x01) {
            if (micro_stage_ == 1) {
                micro_data_ = bus.read(immediate_address);
                ++micro_stage_;
                return true;
            }
            const u16 value = static_cast<u16>(
                micro_data_ |
                (static_cast<u16>(bus.read(static_cast<u16>(immediate_address + 1))) << 8));
            switch ((opcode >> 4) & 3) {
            case 0:
                write<r16::BC>(value);
                break;
            case 1:
                write<r16::DE>(value);
                break;
            case 2:
                write<r16::HL>(value);
                break;
            case 3:
                write<r16::SP>(value);
                break;
            default:
                break;
            }
            advance_pc<u16_imm::IMM16>();
            return true;
        }

        if (opcode == 0xC6 || opcode == 0xCE || opcode == 0xD6 || opcode == 0xDE ||
            opcode == 0xE6 || opcode == 0xEE || opcode == 0xF6 || opcode == 0xFE) {
            apply_alu((opcode >> 3) & 7, bus.read(immediate_address));
            advance_pc<u8_imm::IMM8>();
            return true;
        }

        if (opcode == 0x10) {
            if (micro_stage_ == 1) {
                (void)bus.read(immediate_address);
                stopped = true;
                advance_pc<>(1);
                ++micro_stage_;
            }
            return true;
        }

        if (opcode == 0xE8 || opcode == 0xF8) {
            if (micro_stage_ == 1) {
                micro_data_ = bus.read(immediate_address);
                ++micro_stage_;
                return true;
            }
            if (opcode == 0xE8 && micro_stage_ == 2) {
                ++micro_stage_; // Internal add cycle for ADD SP,e8.
                return true;
            }
            const std::int8_t offset = static_cast<std::int8_t>(micro_data_);
            const u16 base = opcode == 0xE8 ? sp : read<r16::SP>();
            const u8 low = static_cast<u8>(base);
            const u16 result = static_cast<u16>(static_cast<std::int32_t>(base) + offset);
            set_flag<flag_bits::z>(false);
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(((low & 0x0F) + (micro_data_ & 0x0F)) > 0x0F);
            set_flag<flag_bits::c>(static_cast<unsigned>(low) + micro_data_ > 0xFF);
            if (opcode == 0xE8)
                sp = result;
            else
                write<r16::HL>(result);
            advance_pc<s8_imm::IMM8>();
            return true;
        }

        return false;
    }

    [[nodiscard]] bool execute_address_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        const auto immediate_address = static_cast<u16>(pc + (halt_bug ? 0 : 1));
        if (opcode == 0x02 || opcode == 0x12 || opcode == 0x22 || opcode == 0x32 ||
            opcode == 0x0A || opcode == 0x1A || opcode == 0x2A || opcode == 0x3A ||
            opcode == 0xE2 || opcode == 0xF2) {
            u16 address{};
            if (opcode == 0x02 || opcode == 0x0A)
                address = read<r16::BC>();
            else if (opcode == 0x12 || opcode == 0x1A)
                address = read<r16::DE>();
            else if (opcode == 0xE2 || opcode == 0xF2)
                address = static_cast<u16>(0xFF00u + c);
            else
                address = read<r16::HL>();
            if (opcode == 0x02 || opcode == 0x12 || opcode == 0x22 || opcode == 0x32 ||
                opcode == 0xE2) {
                if (opcode == 0x22 || opcode == 0x32) {
                    // The increment/decrement of HL shares the machine cycle
                    // with the memory access, which the DMG OAM corruption bug
                    // depends on.
                    bus.oam_bug_write(address, a);
                } else {
                    bus.write(address, a);
                }
            } else {
                if (opcode == 0x2A || opcode == 0x3A) {
                    // The increment/decrement of HL shares the machine cycle
                    // with the memory access, which the DMG OAM corruption bug
                    // depends on.
                    a = bus.oam_bug_read(address);
                } else {
                    a = bus.read(address);
                }
            }
            if (opcode == 0x22 || opcode == 0x2A)
                write<r16::HL>(static_cast<u16>(address + 1));
            if (opcode == 0x32 || opcode == 0x3A)
                write<r16::HL>(static_cast<u16>(address - 1));
            advance_pc<>();
            return true;
        }

        if (opcode == 0xF0 || opcode == 0xE0) {
            if (micro_stage_ == 1) {
                micro_data_ = bus.read(immediate_address);
                ++micro_stage_;
                return true;
            }
            micro_address_ = static_cast<u16>(0xFF00u + micro_data_);
            if (opcode == 0xF0)
                a = bus.read(micro_address_);
            else
                bus.write(micro_address_, a);
            advance_pc<u8_imm::IMM8>();
            return true;
        }

        if (opcode == 0xFA || opcode == 0xEA || opcode == 0x08) {
            if (micro_stage_ == 1) {
                micro_data_ = bus.read(immediate_address);
                ++micro_stage_;
                return true;
            }
            if (micro_stage_ == 2) {
                micro_address_ = static_cast<u16>(
                    micro_data_ |
                    (static_cast<u16>(bus.read(static_cast<u16>(immediate_address + 1))) << 8));
                ++micro_stage_;
                return true;
            }
            if (opcode == 0xFA)
                a = bus.read(micro_address_);
            else if (opcode == 0xEA)
                bus.write(micro_address_, a);
            else if (micro_stage_ == 3) {
                bus.write(micro_address_, static_cast<u8>(sp));
                ++micro_stage_;
                return true;
            } else {
                bus.write(static_cast<u16>(micro_address_ + 1), static_cast<u8>(sp >> 8));
            }
            advance_pc<u16_imm::IMM16>();
            return true;
        }

        return false;
    }

    [[nodiscard]] bool execute_stack_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        if ((opcode & 0xCF) == 0xC5) { // PUSH rr
            if (micro_stage_ == 1) {
                // The implied decrement of the stack pointer drives the
                // address bus in the internal cycle of the instruction. The
                // DMG OAM corruption bug depends on that access.
                bus.oam_bug_idu(sp);
                ++micro_stage_; // Internal stack preparation cycle.
                return true;
            }
            u16 value{};
            switch ((opcode >> 4) & 3) {
            case 0:
                value = read<r16::BC>();
                break;
            case 1:
                value = read<r16::DE>();
                break;
            case 2:
                value = read<r16::HL>();
                break;
            case 3:
                value = read<r16::AF>();
                break;
            default:
                break;
            }
            --sp;
            if (micro_stage_ == 2) {
                // The write shares its machine cycle with the second
                // decrement of the stack pointer.
                bus.oam_bug_write(sp, static_cast<u8>(value >> 8));
                ++micro_stage_;
            } else {
                bus.write(sp, static_cast<u8>(value));
                advance_pc<>();
            }
            return true;
        }

        if ((opcode & 0xCF) == 0xC1) { // POP rr
            if (micro_stage_ == 1) {
                // The read shares its machine cycle with the increment of the
                // stack pointer. The DMG OAM corruption bug depends on that
                // access.
                micro_data_ = bus.oam_bug_read(sp);
                ++micro_stage_;
                return true;
            }
            const u16 value = static_cast<u16>(
                micro_data_ | (static_cast<u16>(bus.read(static_cast<u16>(sp + 1))) << 8));
            sp = static_cast<u16>(sp + 2);
            switch ((opcode >> 4) & 3) {
            case 0:
                write<r16::BC>(value);
                break;
            case 1:
                write<r16::DE>(value);
                break;
            case 2:
                write<r16::HL>(value);
                break;
            case 3:
                write<r16::AF>(value);
                break;
            default:
                break;
            }
            advance_pc<>();
            return true;
        }

        if (opcode == 0xC9 || opcode == 0xD9 || opcode == 0xC0 || opcode == 0xC8 ||
            opcode == 0xD0 || opcode == 0xD8) { // RET/RETI
            const bool conditional = opcode != 0xC9 && opcode != 0xD9;
            const bool take = !conditional || condition_for_opcode(opcode);
            if (conditional && micro_stage_ == 1) {
                if (!take) {
                    advance_pc<>();
                    return true;
                }
                ++micro_stage_; // Condition evaluation cycle.
                return true;
            }
            const u8 first_read_stage = conditional ? 2 : 1;
            if (micro_stage_ == first_read_stage) {
                // The read shares its machine cycle with the increment of the
                // stack pointer. The DMG OAM corruption bug depends on that
                // access.
                micro_data_ = bus.oam_bug_read(sp);
                ++micro_stage_;
                return true;
            }
            if (micro_stage_ == first_read_stage + 1) {
                micro_address_ = static_cast<u16>(
                    micro_data_ | (static_cast<u16>(bus.read(static_cast<u16>(sp + 1))) << 8));
                ++micro_stage_;
                return true;
            }
            ++sp;
            ++sp;
            pc = micro_address_;
            if (opcode == 0xD9)
                ime = true;
            return true;
        }

        return false;
    }

    [[nodiscard]] bool execute_control_flow_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        const auto immediate_address = static_cast<u16>(pc + (halt_bug ? 0 : 1));
        if (opcode == 0xCD || opcode == 0xC4 || opcode == 0xCC || opcode == 0xD4 ||
            opcode == 0xDC) { // CALL cc,a16
            const bool conditional = opcode != 0xCD;
            const bool take = !conditional || condition_for_opcode(opcode);
            if (micro_stage_ == 1) {
                micro_data_ = bus.read(immediate_address);
                ++micro_stage_;
                return true;
            }
            if (micro_stage_ == 2) {
                micro_address_ = static_cast<u16>(
                    micro_data_ |
                    (static_cast<u16>(bus.read(static_cast<u16>(immediate_address + 1))) << 8));
                if (conditional && !take) {
                    advance_pc<u16_imm::IMM16>();
                    return true;
                }
                ++micro_stage_;
                return true;
            }
            if (micro_stage_ == 3) {
                // The implied decrement of the stack pointer drives the
                // address bus in the internal cycle of the instruction. The
                // DMG OAM corruption bug depends on that access.
                bus.oam_bug_idu(sp);
                ++micro_stage_; // Internal call cycle.
                return true;
            }
            const u16 return_address = static_cast<u16>(pc + (halt_bug ? 2 : 3));
            --sp;
            if (micro_stage_ == 4) {
                // The write shares its machine cycle with the second
                // decrement of the stack pointer.
                bus.oam_bug_write(sp, static_cast<u8>(return_address >> 8));
                ++micro_stage_;
            } else {
                bus.write(sp, static_cast<u8>(return_address));
                advance_pc<u16_imm::IMM16>();
                pc = micro_address_;
            }
            return true;
        }

        if (opcode == 0xC3 || opcode == 0xC2 || opcode == 0xCA || opcode == 0xD2 ||
            opcode == 0xDA) { // JP cc,a16
            const bool take = opcode == 0xC3 || condition_for_opcode(opcode);
            if (micro_stage_ == 1) {
                micro_data_ = bus.read(immediate_address);
                ++micro_stage_;
                return true;
            }
            if (micro_stage_ == 2) {
                micro_address_ = static_cast<u16>(
                    micro_data_ |
                    (static_cast<u16>(bus.read(static_cast<u16>(immediate_address + 1))) << 8));
                if (!take)
                    advance_pc<u16_imm::IMM16>();
                else
                    ++micro_stage_;
                return true;
            }
            advance_pc<u16_imm::IMM16>();
            pc = micro_address_;
            return true;
        }

        if (opcode == 0x18 || opcode == 0x20 || opcode == 0x28 || opcode == 0x30 ||
            opcode == 0x38) { // JR cc,e8
            const bool take = opcode == 0x18 || condition_for_opcode(opcode);
            if (micro_stage_ == 1) {
                micro_data_ = bus.read(immediate_address);
                if (!take) {
                    advance_pc<rel8::REL8>();
                    return true;
                }
                ++micro_stage_;
                return true;
            }
            const auto displacement = static_cast<std::int8_t>(micro_data_);
            const u16 next_pc = static_cast<u16>(pc + 2);
            advance_pc<rel8::REL8>();
            pc = static_cast<u16>(static_cast<std::int32_t>(next_pc) + displacement);
            return true;
        }

        if ((opcode & 0xC7) == 0xC7) { // RST vector
            if (micro_stage_ == 1) {
                // The implied decrement of the stack pointer drives the
                // address bus in the internal cycle of the instruction. The
                // DMG OAM corruption bug depends on that access.
                bus.oam_bug_idu(sp);
                ++micro_stage_; // Internal stack preparation cycle.
                return true;
            }
            const u16 return_address = static_cast<u16>(pc + 1);
            --sp;
            if (micro_stage_ == 2) {
                // The write shares its machine cycle with the second
                // decrement of the stack pointer.
                bus.oam_bug_write(sp, static_cast<u8>(return_address >> 8));
                ++micro_stage_;
            } else {
                bus.write(sp, static_cast<u8>(return_address));
                pc = static_cast<u16>(opcode & 0x38);
            }
            return true;
        }
        return false;
    }

    void apply_cb_to_value(const u8 opcode) noexcept {
        const unsigned group = opcode >> 6;
        const unsigned operation = (opcode >> 3) & 7;
        if (group == 1) {
            set_flag<flag_bits::z>((micro_data_ & (u8{1} << operation)) == 0);
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(true);
            return;
        }
        if (group == 2) {
            micro_data_ = static_cast<u8>(micro_data_ & ~(u8{1} << operation));
            return;
        }
        if (group == 3) {
            micro_data_ = static_cast<u8>(micro_data_ | (u8{1} << operation));
            return;
        }
        const bool carry_in = get_flag<flag_bits::c>();
        bool carry_out{};
        switch (operation) {
        case 0:
            carry_out = (micro_data_ & 0x80) != 0;
            micro_data_ = static_cast<u8>((micro_data_ << 1) | (carry_out ? 1 : 0));
            break;
        case 1:
            carry_out = (micro_data_ & 0x01) != 0;
            micro_data_ = static_cast<u8>((micro_data_ >> 1) | (carry_out ? 0x80 : 0));
            break;
        case 2:
            carry_out = (micro_data_ & 0x80) != 0;
            micro_data_ = static_cast<u8>((micro_data_ << 1) | (carry_in ? 1 : 0));
            break;
        case 3:
            carry_out = (micro_data_ & 0x01) != 0;
            micro_data_ = static_cast<u8>((micro_data_ >> 1) | (carry_in ? 0x80 : 0));
            break;
        case 4:
            carry_out = (micro_data_ & 0x80) != 0;
            micro_data_ = static_cast<u8>(micro_data_ << 1);
            break;
        case 5:
            carry_out = (micro_data_ & 0x01) != 0;
            micro_data_ = static_cast<u8>((micro_data_ >> 1) | (micro_data_ & 0x80));
            break;
        case 6:
            micro_data_ = static_cast<u8>((micro_data_ << 4) | (micro_data_ >> 4));
            break;
        case 7:
            carry_out = (micro_data_ & 0x01) != 0;
            micro_data_ = static_cast<u8>(micro_data_ >> 1);
            break;
        default:
            break;
        }
        set_flag<flag_bits::z>(micro_data_ == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>(carry_out);
    }

    void service_interrupt(const u8 pending) noexcept {
        u8 mask = 0x01;
        u16 vector = 0x0040;
        while ((pending & mask) == 0) {
            mask = static_cast<u8>(mask << 1);
            vector += 8;
        }
        interrupt_mask_ = mask;
        ime = false;
        halted = false;
        interrupt_active_ = true;
        interrupt_cancelled_ = false;
        interrupt_stage_ = 1;
        interrupt_vector_ = vector;
        cycles_until_next_op = 4;
    }

    [[noreturn]] void throw_unimplemented(const u8 opcode) const {
        std::ostringstream message;
        message << "unimplemented Game Boy opcode 0x" << std::uppercase << std::hex << std::setw(2)
                << std::setfill('0') << static_cast<unsigned>(opcode) << " at PC 0x" << std::setw(4)
                << static_cast<unsigned>(pc) << " (AF=0x" << std::setw(4)
                << static_cast<unsigned>((static_cast<u16>(a) << 8) | f) << ", BC=0x"
                << std::setw(4) << static_cast<unsigned>((static_cast<u16>(b) << 8) | c)
                << ", DE=0x" << std::setw(4)
                << static_cast<unsigned>((static_cast<u16>(d) << 8) | e) << ", HL=0x"
                << std::setw(4) << static_cast<unsigned>((static_cast<u16>(h) << 8) | l)
                << ", SP=0x" << std::setw(4) << static_cast<unsigned>(sp) << ')';
        throw std::runtime_error(message.str());
    }

    enum class flag_bits : u8 {
        z = 0b1000'0000,
        n = 0b0100'0000,
        h = 0b0010'0000,
        c = 0b0001'0000
    };
    template <flag_bits flag> void set_flag(const bool value) noexcept {
        const u8 mask = static_cast<u8>(flag);
        f = static_cast<u8>((f & static_cast<u8>(~mask)) | (value ? mask : 0));
    }
    template <flag_bits flag> [[nodiscard]] bool get_flag() const noexcept {
        return (f & static_cast<u8>(flag)) != 0;
    }
    template <cc Condition> [[nodiscard]] bool check_condition() const noexcept {
        if constexpr (Condition == cc::Z) {
            return get_flag<flag_bits::z>();
        } else if constexpr (Condition == cc::NZ) {
            return !get_flag<flag_bits::z>();
        } else if constexpr (Condition == cc::C) {
            return get_flag<flag_bits::c>();
        } else if constexpr (Condition == cc::NC) {
            return !get_flag<flag_bits::c>();
        } else {
            static_assert(dependent_false_v<Condition>);
            return false;
        }
    }

    template <r8 R> [[nodiscard]] u8 read() const noexcept {
        if constexpr (R == r8::A) {
            return a;
        } else if constexpr (R == r8::B) {
            return b;
        } else if constexpr (R == r8::C) {
            return c;
        } else if constexpr (R == r8::D) {
            return d;
        } else if constexpr (R == r8::E) {
            return e;
        } else if constexpr (R == r8::H) {
            return h;
        } else if constexpr (R == r8::L) {
            return l;
        } else {
            static_assert(dependent_false_v<R>);
            return 0;
        }
    }

    template <r16 R> [[nodiscard]] u16 read() const noexcept {
        if constexpr (R == r16::AF) {
            return (static_cast<u16>(a) << 8) | f;
        } else if constexpr (R == r16::BC) {
            return (static_cast<u16>(b) << 8) | c;
        } else if constexpr (R == r16::DE) {
            return (static_cast<u16>(d) << 8) | e;
        } else if constexpr (R == r16::HL) {
            return (static_cast<u16>(h) << 8) | l;
        } else if constexpr (R == r16::SP) {
            return sp;
        } else {
            static_assert(dependent_false_v<R>);
            return 0;
        }
    }

    template <u8_imm> [[nodiscard]] u8 read() const noexcept {
        return bus.read(static_cast<u16>(pc + (halt_bug ? 0 : 1)));
    }

    template <u16_imm> [[nodiscard]] u16 read() const noexcept {
        return bus.read_u16(static_cast<u16>(pc + (halt_bug ? 0 : 1)));
    }

    template <s8_imm> [[nodiscard]] std::int8_t read() const noexcept {
        return static_cast<std::int8_t>(bus.read(static_cast<u16>(pc + (halt_bug ? 0 : 1))));
    }

    template <rel8> [[nodiscard]] std::int8_t read() const noexcept {
        return static_cast<std::int8_t>(bus.read(static_cast<u16>(pc + (halt_bug ? 0 : 1))));
    }

    template <mem M> [[nodiscard]] u8 read() noexcept {
        if constexpr (M == mem::IND_HL) {
            return bus.read(read<r16::HL>());
        } else if constexpr (M == mem::IND_BC) {
            return bus.read(read<r16::BC>());
        } else if constexpr (M == mem::IND_DE) {
            return bus.read(read<r16::DE>());
        } else if constexpr (M == mem::IND_C) {
            const u16 address = 0xFF00u + static_cast<u16>(read<r8::C>());

            return bus.read(address);
        } else if constexpr (M == mem::HIGH8) {
            const u8 offset = bus.read(pc + 1);
            const u16 address = 0xFF00u + static_cast<u16>(offset);

            return bus.read(address);
        } else if constexpr (M == mem::ABS16) {
            const u16 address = bus.read_u16(pc + 1);

            return bus.read(address);
        } else if constexpr (M == mem::HLI || M == mem::HLD) {
            const u16 address = read<r16::HL>();
            const u8 value = bus.read(address);
            write<r16::HL>(static_cast<u16>(address + (M == mem::HLI ? 1 : static_cast<u16>(-1))));
            return value;
        } else {
            static_assert(dependent_false_v<M>);
            return 0;
        }
    }

    template <r8 R> void write(const u8 value) noexcept {
        if constexpr (R == r8::A) {
            a = value;
        } else if constexpr (R == r8::B) {
            b = value;
        } else if constexpr (R == r8::C) {
            c = value;
        } else if constexpr (R == r8::D) {
            d = value;
        } else if constexpr (R == r8::E) {
            e = value;
        } else if constexpr (R == r8::H) {
            h = value;
        } else if constexpr (R == r8::L) {
            l = value;
        } else {
            static_assert(dependent_false_v<R>);
        }
    }

    template <r16 R> void write(const u16 value) noexcept {
        if constexpr (R == r16::AF) {
            a = static_cast<u8>(value >> 8);
            f = static_cast<u8>(value & 0xF0);
        } else if constexpr (R == r16::BC) {
            b = static_cast<u8>(value >> 8);
            c = static_cast<u8>(value);
        } else if constexpr (R == r16::DE) {
            d = static_cast<u8>(value >> 8);
            e = static_cast<u8>(value);
        } else if constexpr (R == r16::HL) {
            h = static_cast<u8>(value >> 8);
            l = static_cast<u8>(value);
        } else if constexpr (R == r16::SP) {
            sp = value;
        } else {
            static_assert(dependent_false_v<R>);
        }
    }

    template <mem M> void write(const u8 value) noexcept {
        if constexpr (M == mem::IND_HL) {
            bus.write(read<r16::HL>(), value);
        } else if constexpr (M == mem::IND_BC) {
            bus.write(read<r16::BC>(), value);
        } else if constexpr (M == mem::IND_DE) {
            bus.write(read<r16::DE>(), value);
        } else if constexpr (M == mem::IND_C) {
            const u16 address = 0xFF00u + static_cast<u16>(read<r8::C>());

            bus.write(address, value);
        } else if constexpr (M == mem::HIGH8) {
            const u8 offset = bus.read(pc + 1);
            const u16 address = 0xFF00u + static_cast<u16>(offset);

            bus.write(address, value);
        } else if constexpr (M == mem::ABS16) {
            const u16 address = bus.read_u16(pc + 1);

            bus.write(address, value);
        } else if constexpr (M == mem::HLI || M == mem::HLD) {
            const u16 address = read<r16::HL>();
            bus.write(address, value);
            write<r16::HL>(static_cast<u16>(address + (M == mem::HLI ? 1 : static_cast<u16>(-1))));
        } else {
            static_assert(dependent_false_v<M>);
        }
    }

    template <auto... Operands> void advance_pc(const u16 additional_bytes = 0) noexcept {
        const u16 increment =
            static_cast<u16>(1 + additional_bytes + (0 + ... + operand_size<Operands>()));
        if (halt_bug) {
            halt_bug = false;
            pc = static_cast<u16>(pc + increment - 1);
        } else {
            pc = static_cast<u16>(pc + increment);
        }
    }

    template <auto R> void advance_cb() noexcept {
        advance_pc<R>(1);
    }

    template <auto R> void ADC() noexcept {
        const u8 lhs = read<r8::A>();
        const auto rhs = read<R>();
        const u8 carry = get_flag<flag_bits::c>();

        const std::uint32_t result =
            static_cast<std::uint32_t>(lhs) + static_cast<std::uint32_t>(rhs) + carry;

        const u8 value = static_cast<u8>(result);

        set_flag<flag_bits::z>(value == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(((lhs & 0x0F) + (rhs & 0x0F) + carry) > 0x0F);
        set_flag<flag_bits::c>(result > 0xFF);

        write<r8::A>(value);

        if constexpr (std::is_same_v<decltype(R), mem> || std::is_same_v<decltype(R), u8_imm>) {
            cycles_until_next_op += 2;
        } else {
            cycles_until_next_op += 1;
        }

        advance_pc<R>();
    }

    template <auto R>
        requires(std::is_same_v<decltype(R), r8> || std::is_same_v<decltype(R), mem> ||
                 std::is_same_v<decltype(R), u8_imm>)
    void ADD() noexcept {
        const u8 lhs = read<r8::A>();
        const u8 rhs = read<R>();

        const u16 result = static_cast<u16>(lhs) + static_cast<u16>(rhs);

        const u8 value = static_cast<u8>(result);

        set_flag<flag_bits::z>(value == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(((lhs & 0x0F) + (rhs & 0x0F)) > 0x0F);
        set_flag<flag_bits::c>(result > 0xFF);

        write<r8::A>(value);

        if constexpr (std::is_same_v<decltype(R), mem> || std::is_same_v<decltype(R), u8_imm>) {
            cycles_until_next_op += 2;
        } else {
            cycles_until_next_op += 1;
        }

        advance_pc<R>();
    }
    template <r16 R> void ADD() noexcept {
        const u16 lhs = read<r16::HL>();
        const u16 rhs = read<R>();

        const std::uint32_t result =
            static_cast<std::uint32_t>(lhs) + static_cast<std::uint32_t>(rhs);

        const u16 value = static_cast<u16>(result);

        // Z is unaffected.
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(((lhs & 0x0FFF) + (rhs & 0x0FFF)) > 0x0FFF);
        set_flag<flag_bits::c>(result > 0xFFFF);

        write<r16::HL>(value);

        cycles_until_next_op += 2;

        advance_pc<R>();
    }

    template <s8_imm I> void ADD() noexcept {
        const u16 lhs = read<r16::SP>();
        const std::int8_t rhs = read<I>();

        const u8 low_sp = static_cast<u8>(lhs);
        const u8 value = static_cast<u8>(rhs);

        const u16 result =
            static_cast<u16>(static_cast<std::int32_t>(lhs) + static_cast<std::int32_t>(rhs));

        set_flag<flag_bits::z>(false);
        set_flag<flag_bits::n>(false);

        set_flag<flag_bits::h>(((low_sp & 0x0F) + (value & 0x0F)) > 0x0F);

        set_flag<flag_bits::c>(static_cast<u16>(low_sp) + static_cast<u16>(value) > 0xFF);

        write<r16::SP>(result);

        cycles_until_next_op += 4;
        advance_pc<I>();
    }

    template <auto R> void AND() noexcept {
        const u8 lhs = read<r8::A>();
        const u8 rhs = read<R>();

        const u8 value = lhs & rhs;

        set_flag<flag_bits::z>(value == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(true);
        set_flag<flag_bits::c>(false);

        write<r8::A>(value);

        if constexpr (std::is_same_v<decltype(R), mem> || std::is_same_v<decltype(R), u8_imm>) {
            cycles_until_next_op += 2;
        } else {
            cycles_until_next_op += 1;
        }

        advance_pc<R>();
    }

    template <unsigned Bit, auto R> void BIT() noexcept {
        const u8 value = read<R>();
        set_flag<flag_bits::z>((value & (u8{1} << Bit)) == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(true);
        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 3 : 2;
        advance_cb<R>();
    }

    template <unsigned Bit, auto R> void RES() noexcept {
        write<R>(static_cast<u8>(read<R>() & ~(u8{1} << Bit)));
        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 4 : 2;
        advance_cb<R>();
    }

    template <unsigned Bit, auto R> void SET() noexcept {
        write<R>(static_cast<u8>(read<R>() | (u8{1} << Bit)));
        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 4 : 2;
        advance_cb<R>();
    }

    template <u16_imm I> void CALL() {
        const u16 target = read<I>();

        // Address of the instruction following CALL n16.
        const u16 return_address = static_cast<u16>(pc + 1 + operand_size<I>());

        // CALL pushes the high byte first, then the low byte.
        sp -= 2;
        bus.write_u16(sp, return_address);

        cycles_until_next_op += 6;
        advance_pc<I>();
        pc = target;
    }

    template <cc Condition, u16_imm I> void CALL() {
        if (!check_condition<Condition>()) {
            cycles_until_next_op += 3;
            advance_pc<I>();
            return;
        }

        const u16 target = read<I>();

        const u16 return_address = static_cast<u16>(pc + 1 + operand_size<I>());

        sp -= 2;
        bus.write_u16(sp, return_address);

        cycles_until_next_op += 6;
        advance_pc<I>();
        pc = target;
    }

    void CCF() noexcept {
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>(!get_flag<flag_bits::c>());

        cycles_until_next_op += 1;

        advance_pc<>();
    }

    template <auto R> void CP() noexcept {
        const u8 lhs = read<r8::A>();
        const u8 rhs = read<R>();

        const u8 result = static_cast<u8>(lhs - rhs);

        set_flag<flag_bits::z>(result == 0);
        set_flag<flag_bits::n>(true);
        set_flag<flag_bits::h>((lhs & 0x0F) < (rhs & 0x0F));
        set_flag<flag_bits::c>(lhs < rhs);

        if constexpr (std::is_same_v<decltype(R), mem> || std::is_same_v<decltype(R), u8_imm>) {
            cycles_until_next_op += 2;
        } else {
            cycles_until_next_op += 1;
        }
        advance_pc<R>();
    }

    void CPL() noexcept {
        write<r8::A>(~read<r8::A>());

        set_flag<flag_bits::n>(true);
        set_flag<flag_bits::h>(true);

        cycles_until_next_op += 1;

        advance_pc<>();
    }

    void DAA() noexcept {
        u8 value = read<r8::A>();
        u8 adjustment = 0;

        if (get_flag<flag_bits::n>()) {
            // Previous operation was subtraction.
            if (get_flag<flag_bits::h>()) {
                adjustment |= 0x06;
            }

            if (get_flag<flag_bits::c>()) {
                adjustment |= 0x60;
            }

            value = static_cast<u8>(value - adjustment);
        } else {
            // Previous operation was addition.
            if (get_flag<flag_bits::h>() || (value & 0x0F) > 0x09) {
                adjustment |= 0x06;
            }

            if (get_flag<flag_bits::c>() || value > 0x99) {
                adjustment |= 0x60;
                set_flag<flag_bits::c>(true);
            }

            value = static_cast<u8>(value + adjustment);
        }

        write<r8::A>(value);

        set_flag<flag_bits::z>(value == 0);
        set_flag<flag_bits::h>(false);

        cycles_until_next_op += 1;

        advance_pc<>();
    }

    template <auto R>
        requires(!std::is_same_v<decltype(R), r16>)
    void DEC() noexcept {
        const u8 value = read<R>();
        const u8 result = static_cast<u8>(value - 1);

        set_flag<flag_bits::z>(result == 0);
        set_flag<flag_bits::n>(true);
        set_flag<flag_bits::h>((value & 0x0F) == 0);

        write<R>(result);

        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 3 : 1;

        advance_pc<R>();
    }

    template <r16 R> void DEC() noexcept {
        const u16 before = read<R>();
        write<R>(static_cast<u16>(before - 1));
        // The 16-bit increment/decrement unit of the CPU drives the address
        // bus during the second machine cycle of the instruction, even though
        // the instruction performs no memory access of its own. The DMG OAM
        // corruption bug depends on that access.
        pending_idu_access_ = before;

        cycles_until_next_op += 2;

        advance_pc<R>();
    }

    void DI() noexcept {
        ime = false;
        ime_enable_delay = 0;
        cycles_until_next_op += 1;
        advance_pc<>();
    }

    void EI() noexcept {
        // IME becomes enabled after the instruction following EI.
        // Do not postpone an already pending EI when EI instructions are
        // consecutive: the first EI takes effect after the second instruction.
        if (!ime && ime_enable_delay == 0)
            ime_enable_delay = 2;
        cycles_until_next_op += 1;
        advance_pc<>();
    }

    void HALT() {
        const bool pending = (bus.interrupt_flags() & bus.interrupt_enable()) != 0;
        const bool trigger_halt_bug = !ime && pending;
        if (!trigger_halt_bug) {
            halted = true;
        }
        cycles_until_next_op += 1;
        advance_pc<>();
        halt_bug = trigger_halt_bug;
    }

    void STOP() {
        stopped = true;
        cycles_until_next_op += 1;
        advance_pc<>(1);
    }

    void SCF() {
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>(true);
        cycles_until_next_op += 1;
        advance_pc<>();
    }

    template <r16 R> void LD16() {
        write<R>(read<u16_imm::IMM16>());
        cycles_until_next_op += 3;
        advance_pc<R, u16_imm::IMM16>();
    }

    void LD_ABS_SP() {
        bus.write_u16(bus.read_u16(pc + 1), sp);
        cycles_until_next_op += 5;
        advance_pc<u16_imm::IMM16>();
    }

    void LD_HL_SP_OFFSET() {
        const u16 lhs = sp;
        const u8 rhs = bus.read(pc + 1);
        const u16 result =
            static_cast<u16>(static_cast<std::int32_t>(lhs) + static_cast<std::int8_t>(rhs));
        set_flag<flag_bits::z>(false);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(((lhs & 0x0F) + (rhs & 0x0F)) > 0x0F);
        set_flag<flag_bits::c>((lhs & 0xFF) + rhs > 0xFF);
        write<r16::HL>(result);
        cycles_until_next_op += 3;
        advance_pc<s8_imm::IMM8>();
    }

    void LD_SP_HL() {
        sp = read<r16::HL>();
        cycles_until_next_op += 2;
        advance_pc<>();
    }

    template <r16 R> void PUSH() {
        sp -= 2;
        bus.write_u16(sp, read<R>());
        cycles_until_next_op += 4;
        advance_pc<>();
    }

    template <r16 R> void POP() {
        write<R>(bus.read_u16(sp));
        sp += 2;
        cycles_until_next_op += 3;
        advance_pc<>();
    }

    void RET() {
        const u16 target = bus.read_u16(sp);
        sp += 2;
        cycles_until_next_op += 4;
        pc = target;
    }

    template <cc Condition> void RET() {
        if (!check_condition<Condition>()) {
            cycles_until_next_op += 2;
            advance_pc<>();
            return;
        }
        const u16 target = bus.read_u16(sp);
        sp += 2;
        cycles_until_next_op += 5;
        pc = target;
    }

    void RETI() {
        ime = true;
        const u16 target = bus.read_u16(sp);
        sp += 2;
        cycles_until_next_op += 4;
        pc = target;
    }

    template <u16 Address> void RST() {
        sp -= 2;
        bus.write_u16(sp, static_cast<u16>(pc + 1));
        cycles_until_next_op += 4;
        pc = Address;
    }

    template <bool ThroughCarry, bool Left> void rotate_accumulator() noexcept {
        const u8 value = read<r8::A>();
        const bool carry = get_flag<flag_bits::c>();
        const bool outgoing = Left ? (value & 0x80) != 0 : (value & 1) != 0;
        u8 result;
        if constexpr (Left) {
            result = static_cast<u8>(
                (value << 1) | (ThroughCarry ? static_cast<u8>(carry) : static_cast<u8>(outgoing)));
        } else {
            result = static_cast<u8>(
                (value >> 1) |
                ((ThroughCarry ? static_cast<u8>(carry) : static_cast<u8>(outgoing)) << 7));
        }
        write<r8::A>(result);
        set_flag<flag_bits::z>(false);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>(outgoing);
        cycles_until_next_op += 1;
        advance_pc<>();
    }

    template <auto R>
        requires(std::is_same_v<decltype(R), r8> || std::is_same_v<decltype(R), mem>)
    void INC() noexcept {
        const u8 value = read<R>();
        const u8 result = static_cast<u8>(value + 1);

        set_flag<flag_bits::z>(result == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>((value & 0x0F) == 0x0F);

        write<R>(result);

        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 3 : 1;

        advance_pc<R>();
    }

    template <r16 R> void INC() noexcept {
        const u16 before = read<R>();
        write<R>(static_cast<u16>(before + 1));
        // The 16-bit increment/decrement unit of the CPU drives the address
        // bus during the second machine cycle of the instruction, even though
        // the instruction performs no memory access of its own. The DMG OAM
        // corruption bug depends on that access.
        pending_idu_access_ = before;

        cycles_until_next_op += 2;

        advance_pc<R>();
    }

    template <u16_imm I> void JP() {
        const u16 target = read<I>();
        cycles_until_next_op += 4;
        advance_pc<I>();
        pc = target;
    }

    template <cc Condition, u16_imm I> void JP() {
        if (!check_condition<Condition>()) {
            cycles_until_next_op += 3;
            advance_pc<I>();
            return;
        }

        const u16 target = read<I>();
        cycles_until_next_op += 4;
        advance_pc<I>();
        pc = target;
    }

    template <r16 R> void JP() {
        const u16 target = read<R>();
        cycles_until_next_op += 1;
        advance_pc<R>();
        pc = target;
    }

    template <s8_imm I> void JR() {
        const auto offset = read<I>();

        const u16 next_pc = static_cast<u16>(pc + 1 + operand_size<I>());

        cycles_until_next_op += 3;
        advance_pc<I>();
        pc =
            static_cast<u16>(static_cast<std::int32_t>(next_pc) + static_cast<std::int8_t>(offset));
    }

    template <cc Condition, s8_imm I> void JR() {
        if (!check_condition<Condition>()) {
            cycles_until_next_op += 2;
            advance_pc<I>();
            return;
        }

        const auto offset = read<I>();

        const u16 next_pc = static_cast<u16>(pc + 1 + operand_size<I>());

        cycles_until_next_op += 3;
        advance_pc<I>();
        pc =
            static_cast<u16>(static_cast<std::int32_t>(next_pc) + static_cast<std::int8_t>(offset));
    }

    template <auto Dst, auto Src> void LD() {
        write<Dst>(read<Src>());
        if constexpr (std::is_same_v<decltype(Dst), mem>) {
            if constexpr (Dst == mem::ABS16) {
                cycles_until_next_op += 4;
            } else if constexpr (Dst == mem::HIGH8) {
                cycles_until_next_op += 3;
            } else if constexpr (std::is_same_v<decltype(Src), u8_imm>) {
                cycles_until_next_op += 3;
            } else {
                cycles_until_next_op += 2;
            }
        } else if constexpr (std::is_same_v<decltype(Src), mem>) {
            if constexpr (Src == mem::ABS16) {
                cycles_until_next_op += 4;
            } else if constexpr (Src == mem::HIGH8) {
                cycles_until_next_op += 3;
            } else {
                cycles_until_next_op += 2;
            }
        } else if constexpr (std::is_same_v<decltype(Src), u8_imm>) {
            cycles_until_next_op += 2;
        } else {
            cycles_until_next_op += 1;
        }
        advance_pc<Dst, Src>();
    }

    void NOP() {
        cycles_until_next_op += 1;
        advance_pc<>();
    }

    template <auto R> void OR() noexcept {
        const u8 value = read<r8::A>() | read<R>();
        write<r8::A>(value);
        set_flag<flag_bits::z>(value == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>(false);
        cycles_until_next_op +=
            std::is_same_v<decltype(R), mem> || std::is_same_v<decltype(R), u8_imm> ? 2 : 1;
        advance_pc<R>();
    }

    template <auto R> void XOR() noexcept {
        const u8 value = read<r8::A>() ^ read<R>();
        write<r8::A>(value);
        set_flag<flag_bits::z>(value == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>(false);
        cycles_until_next_op +=
            std::is_same_v<decltype(R), mem> || std::is_same_v<decltype(R), u8_imm> ? 2 : 1;
        advance_pc<R>();
    }

    template <auto R> void SUB() noexcept {
        const u8 lhs = read<r8::A>();
        const u8 rhs = read<R>();
        const u8 value = static_cast<u8>(lhs - rhs);
        write<r8::A>(value);
        set_flag<flag_bits::z>(value == 0);
        set_flag<flag_bits::n>(true);
        set_flag<flag_bits::h>((lhs & 0x0F) < (rhs & 0x0F));
        set_flag<flag_bits::c>(lhs < rhs);
        cycles_until_next_op +=
            std::is_same_v<decltype(R), mem> || std::is_same_v<decltype(R), u8_imm> ? 2 : 1;
        advance_pc<R>();
    }

    template <auto R> void SBC() noexcept {
        const u8 lhs = read<r8::A>();
        const u8 rhs = read<R>();
        const u8 carry = get_flag<flag_bits::c>();
        const u16 subtrahend = static_cast<u16>(rhs) + carry;
        const u8 value = static_cast<u8>(lhs - subtrahend);
        write<r8::A>(value);
        set_flag<flag_bits::z>(value == 0);
        set_flag<flag_bits::n>(true);
        set_flag<flag_bits::h>((lhs & 0x0F) < ((rhs & 0x0F) + carry));
        set_flag<flag_bits::c>(static_cast<u16>(lhs) < subtrahend);
        cycles_until_next_op +=
            std::is_same_v<decltype(R), mem> || std::is_same_v<decltype(R), u8_imm> ? 2 : 1;
        advance_pc<R>();
    }

    template <auto R> void RLC() noexcept {
        const u8 value = read<R>();
        const u8 result = static_cast<u8>((value << 1) | (value >> 7));
        write<R>(result);
        set_flag<flag_bits::z>(result == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>((value & 0x80) != 0);
        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 4 : 2;
        advance_cb<R>();
    }

    template <auto R> void RL() noexcept {
        const u8 value = read<R>();
        const u8 result = static_cast<u8>((value << 1) | static_cast<u8>(get_flag<flag_bits::c>()));
        write<R>(result);
        set_flag<flag_bits::z>(result == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>((value & 0x80) != 0);
        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 4 : 2;
        advance_cb<R>();
    }

    template <auto R> void RRC() noexcept {
        const u8 value = read<R>();
        const u8 result = static_cast<u8>((value >> 1) | (value << 7));
        write<R>(result);
        set_flag<flag_bits::z>(result == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>((value & 1) != 0);
        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 4 : 2;
        advance_cb<R>();
    }

    template <auto R> void RR() noexcept {
        const u8 value = read<R>();
        const u8 result =
            static_cast<u8>((value >> 1) | (static_cast<u8>(get_flag<flag_bits::c>()) << 7));
        write<R>(result);
        set_flag<flag_bits::z>(result == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>((value & 1) != 0);
        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 4 : 2;
        advance_cb<R>();
    }

    template <auto R> void SLA() noexcept {
        const u8 value = read<R>();
        const u8 result = static_cast<u8>(value << 1);
        write<R>(result);
        set_flag<flag_bits::z>(result == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>((value & 0x80) != 0);
        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 4 : 2;
        advance_cb<R>();
    }

    template <auto R> void SRA() noexcept {
        const u8 value = read<R>();
        const u8 result = static_cast<u8>((value >> 1) | (value & 0x80));
        write<R>(result);
        set_flag<flag_bits::z>(result == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>((value & 1) != 0);
        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 4 : 2;
        advance_cb<R>();
    }

    template <auto R> void SRL() noexcept {
        const u8 value = read<R>();
        const u8 result = static_cast<u8>(value >> 1);
        write<R>(result);
        set_flag<flag_bits::z>(result == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>((value & 1) != 0);
        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 4 : 2;
        advance_cb<R>();
    }

    template <auto R> void SWAP() noexcept {
        const u8 value = read<R>();
        const u8 result = static_cast<u8>((value << 4) | (value >> 4));
        write<R>(result);
        set_flag<flag_bits::z>(result == 0);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>(false);
        cycles_until_next_op += std::is_same_v<decltype(R), mem> ? 4 : 2;
        advance_cb<R>();
    }

    enum class cb_operation { RLC, RRC, RL, RR, SLA, SRA, SWAP, SRL, BIT, RES, SET };

    template <cb_operation Operation, unsigned Target> void execute_cb_rotate_target() {
        if constexpr (Target == 0) {
            if constexpr (Operation == cb_operation::RLC)
                RLC<r8::B>();
            else if constexpr (Operation == cb_operation::RRC)
                RRC<r8::B>();
            else if constexpr (Operation == cb_operation::RL)
                RL<r8::B>();
            else if constexpr (Operation == cb_operation::RR)
                RR<r8::B>();
            else if constexpr (Operation == cb_operation::SLA)
                SLA<r8::B>();
            else if constexpr (Operation == cb_operation::SRA)
                SRA<r8::B>();
            else if constexpr (Operation == cb_operation::SWAP)
                SWAP<r8::B>();
            else
                SRL<r8::B>();
        } else if constexpr (Target == 1) {
            if constexpr (Operation == cb_operation::RLC)
                RLC<r8::C>();
            else if constexpr (Operation == cb_operation::RRC)
                RRC<r8::C>();
            else if constexpr (Operation == cb_operation::RL)
                RL<r8::C>();
            else if constexpr (Operation == cb_operation::RR)
                RR<r8::C>();
            else if constexpr (Operation == cb_operation::SLA)
                SLA<r8::C>();
            else if constexpr (Operation == cb_operation::SRA)
                SRA<r8::C>();
            else if constexpr (Operation == cb_operation::SWAP)
                SWAP<r8::C>();
            else
                SRL<r8::C>();
        } else if constexpr (Target == 2) {
            if constexpr (Operation == cb_operation::RLC)
                RLC<r8::D>();
            else if constexpr (Operation == cb_operation::RRC)
                RRC<r8::D>();
            else if constexpr (Operation == cb_operation::RL)
                RL<r8::D>();
            else if constexpr (Operation == cb_operation::RR)
                RR<r8::D>();
            else if constexpr (Operation == cb_operation::SLA)
                SLA<r8::D>();
            else if constexpr (Operation == cb_operation::SRA)
                SRA<r8::D>();
            else if constexpr (Operation == cb_operation::SWAP)
                SWAP<r8::D>();
            else
                SRL<r8::D>();
        } else if constexpr (Target == 3) {
            if constexpr (Operation == cb_operation::RLC)
                RLC<r8::E>();
            else if constexpr (Operation == cb_operation::RRC)
                RRC<r8::E>();
            else if constexpr (Operation == cb_operation::RL)
                RL<r8::E>();
            else if constexpr (Operation == cb_operation::RR)
                RR<r8::E>();
            else if constexpr (Operation == cb_operation::SLA)
                SLA<r8::E>();
            else if constexpr (Operation == cb_operation::SRA)
                SRA<r8::E>();
            else if constexpr (Operation == cb_operation::SWAP)
                SWAP<r8::E>();
            else
                SRL<r8::E>();
        } else if constexpr (Target == 4) {
            if constexpr (Operation == cb_operation::RLC)
                RLC<r8::H>();
            else if constexpr (Operation == cb_operation::RRC)
                RRC<r8::H>();
            else if constexpr (Operation == cb_operation::RL)
                RL<r8::H>();
            else if constexpr (Operation == cb_operation::RR)
                RR<r8::H>();
            else if constexpr (Operation == cb_operation::SLA)
                SLA<r8::H>();
            else if constexpr (Operation == cb_operation::SRA)
                SRA<r8::H>();
            else if constexpr (Operation == cb_operation::SWAP)
                SWAP<r8::H>();
            else
                SRL<r8::H>();
        } else if constexpr (Target == 5) {
            if constexpr (Operation == cb_operation::RLC)
                RLC<r8::L>();
            else if constexpr (Operation == cb_operation::RRC)
                RRC<r8::L>();
            else if constexpr (Operation == cb_operation::RL)
                RL<r8::L>();
            else if constexpr (Operation == cb_operation::RR)
                RR<r8::L>();
            else if constexpr (Operation == cb_operation::SLA)
                SLA<r8::L>();
            else if constexpr (Operation == cb_operation::SRA)
                SRA<r8::L>();
            else if constexpr (Operation == cb_operation::SWAP)
                SWAP<r8::L>();
            else
                SRL<r8::L>();
        } else if constexpr (Target == 6) {
            if constexpr (Operation == cb_operation::RLC)
                RLC<mem::IND_HL>();
            else if constexpr (Operation == cb_operation::RRC)
                RRC<mem::IND_HL>();
            else if constexpr (Operation == cb_operation::RL)
                RL<mem::IND_HL>();
            else if constexpr (Operation == cb_operation::RR)
                RR<mem::IND_HL>();
            else if constexpr (Operation == cb_operation::SLA)
                SLA<mem::IND_HL>();
            else if constexpr (Operation == cb_operation::SRA)
                SRA<mem::IND_HL>();
            else if constexpr (Operation == cb_operation::SWAP)
                SWAP<mem::IND_HL>();
            else
                SRL<mem::IND_HL>();
        } else {
            if constexpr (Operation == cb_operation::RLC)
                RLC<r8::A>();
            else if constexpr (Operation == cb_operation::RRC)
                RRC<r8::A>();
            else if constexpr (Operation == cb_operation::RL)
                RL<r8::A>();
            else if constexpr (Operation == cb_operation::RR)
                RR<r8::A>();
            else if constexpr (Operation == cb_operation::SLA)
                SLA<r8::A>();
            else if constexpr (Operation == cb_operation::SRA)
                SRA<r8::A>();
            else if constexpr (Operation == cb_operation::SWAP)
                SWAP<r8::A>();
            else
                SRL<r8::A>();
        }
    }

    template <cb_operation Operation, unsigned Bit, unsigned Target> void execute_cb_bit_target() {
        if constexpr (Target == 0) {
            if constexpr (Operation == cb_operation::BIT)
                BIT<Bit, r8::B>();
            else if constexpr (Operation == cb_operation::RES)
                RES<Bit, r8::B>();
            else
                SET<Bit, r8::B>();
        } else if constexpr (Target == 1) {
            if constexpr (Operation == cb_operation::BIT)
                BIT<Bit, r8::C>();
            else if constexpr (Operation == cb_operation::RES)
                RES<Bit, r8::C>();
            else
                SET<Bit, r8::C>();
        } else if constexpr (Target == 2) {
            if constexpr (Operation == cb_operation::BIT)
                BIT<Bit, r8::D>();
            else if constexpr (Operation == cb_operation::RES)
                RES<Bit, r8::D>();
            else
                SET<Bit, r8::D>();
        } else if constexpr (Target == 3) {
            if constexpr (Operation == cb_operation::BIT)
                BIT<Bit, r8::E>();
            else if constexpr (Operation == cb_operation::RES)
                RES<Bit, r8::E>();
            else
                SET<Bit, r8::E>();
        } else if constexpr (Target == 4) {
            if constexpr (Operation == cb_operation::BIT)
                BIT<Bit, r8::H>();
            else if constexpr (Operation == cb_operation::RES)
                RES<Bit, r8::H>();
            else
                SET<Bit, r8::H>();
        } else if constexpr (Target == 5) {
            if constexpr (Operation == cb_operation::BIT)
                BIT<Bit, r8::L>();
            else if constexpr (Operation == cb_operation::RES)
                RES<Bit, r8::L>();
            else
                SET<Bit, r8::L>();
        } else if constexpr (Target == 6) {
            if constexpr (Operation == cb_operation::BIT)
                BIT<Bit, mem::IND_HL>();
            else if constexpr (Operation == cb_operation::RES)
                RES<Bit, mem::IND_HL>();
            else
                SET<Bit, mem::IND_HL>();
        } else {
            if constexpr (Operation == cb_operation::BIT)
                BIT<Bit, r8::A>();
            else if constexpr (Operation == cb_operation::RES)
                RES<Bit, r8::A>();
            else
                SET<Bit, r8::A>();
        }
    }

    template <unsigned Opcode> void CBInstruction() {
        constexpr unsigned group = Opcode >> 6;
        constexpr unsigned operation = (Opcode >> 3) & 7;
        constexpr unsigned target = Opcode & 7;
        if constexpr (group == 0) {
            execute_cb_rotate_target<static_cast<cb_operation>(operation), target>();
        } else if constexpr (group == 1) {
            execute_cb_bit_target<cb_operation::BIT, operation, target>();
        } else if constexpr (group == 2) {
            execute_cb_bit_target<cb_operation::RES, operation, target>();
        } else {
            execute_cb_bit_target<cb_operation::SET, operation, target>();
        }
    }

    void CB() {
        const u8 opcode = bus.read(static_cast<u16>(pc + 1));
        const instruction_fn current = cb_opcode_table[opcode];
        if (current == nullptr) {
            throw_unimplemented(static_cast<u8>(0xCB));
        }
        (this->*current)();
    }

    static constexpr std::array<instruction_fn, 256> cb_opcode_table = [] {
        std::array<instruction_fn, 256> table{};
        table[0x00] = &cpu_t::CBInstruction<0x00>;
        table[0x01] = &cpu_t::CBInstruction<0x01>;
        table[0x02] = &cpu_t::CBInstruction<0x02>;
        table[0x03] = &cpu_t::CBInstruction<0x03>;
        table[0x04] = &cpu_t::CBInstruction<0x04>;
        table[0x05] = &cpu_t::CBInstruction<0x05>;
        table[0x06] = &cpu_t::CBInstruction<0x06>;
        table[0x07] = &cpu_t::CBInstruction<0x07>;
        table[0x08] = &cpu_t::CBInstruction<0x08>;
        table[0x09] = &cpu_t::CBInstruction<0x09>;
        table[0x0A] = &cpu_t::CBInstruction<0x0A>;
        table[0x0B] = &cpu_t::CBInstruction<0x0B>;
        table[0x0C] = &cpu_t::CBInstruction<0x0C>;
        table[0x0D] = &cpu_t::CBInstruction<0x0D>;
        table[0x0E] = &cpu_t::CBInstruction<0x0E>;
        table[0x0F] = &cpu_t::CBInstruction<0x0F>;
        table[0x10] = &cpu_t::CBInstruction<0x10>;
        table[0x11] = &cpu_t::CBInstruction<0x11>;
        table[0x12] = &cpu_t::CBInstruction<0x12>;
        table[0x13] = &cpu_t::CBInstruction<0x13>;
        table[0x14] = &cpu_t::CBInstruction<0x14>;
        table[0x15] = &cpu_t::CBInstruction<0x15>;
        table[0x16] = &cpu_t::CBInstruction<0x16>;
        table[0x17] = &cpu_t::CBInstruction<0x17>;
        table[0x18] = &cpu_t::CBInstruction<0x18>;
        table[0x19] = &cpu_t::CBInstruction<0x19>;
        table[0x1A] = &cpu_t::CBInstruction<0x1A>;
        table[0x1B] = &cpu_t::CBInstruction<0x1B>;
        table[0x1C] = &cpu_t::CBInstruction<0x1C>;
        table[0x1D] = &cpu_t::CBInstruction<0x1D>;
        table[0x1E] = &cpu_t::CBInstruction<0x1E>;
        table[0x1F] = &cpu_t::CBInstruction<0x1F>;
        table[0x20] = &cpu_t::CBInstruction<0x20>;
        table[0x21] = &cpu_t::CBInstruction<0x21>;
        table[0x22] = &cpu_t::CBInstruction<0x22>;
        table[0x23] = &cpu_t::CBInstruction<0x23>;
        table[0x24] = &cpu_t::CBInstruction<0x24>;
        table[0x25] = &cpu_t::CBInstruction<0x25>;
        table[0x26] = &cpu_t::CBInstruction<0x26>;
        table[0x27] = &cpu_t::CBInstruction<0x27>;
        table[0x28] = &cpu_t::CBInstruction<0x28>;
        table[0x29] = &cpu_t::CBInstruction<0x29>;
        table[0x2A] = &cpu_t::CBInstruction<0x2A>;
        table[0x2B] = &cpu_t::CBInstruction<0x2B>;
        table[0x2C] = &cpu_t::CBInstruction<0x2C>;
        table[0x2D] = &cpu_t::CBInstruction<0x2D>;
        table[0x2E] = &cpu_t::CBInstruction<0x2E>;
        table[0x2F] = &cpu_t::CBInstruction<0x2F>;
        table[0x30] = &cpu_t::CBInstruction<0x30>;
        table[0x31] = &cpu_t::CBInstruction<0x31>;
        table[0x32] = &cpu_t::CBInstruction<0x32>;
        table[0x33] = &cpu_t::CBInstruction<0x33>;
        table[0x34] = &cpu_t::CBInstruction<0x34>;
        table[0x35] = &cpu_t::CBInstruction<0x35>;
        table[0x36] = &cpu_t::CBInstruction<0x36>;
        table[0x37] = &cpu_t::CBInstruction<0x37>;
        table[0x38] = &cpu_t::CBInstruction<0x38>;
        table[0x39] = &cpu_t::CBInstruction<0x39>;
        table[0x3A] = &cpu_t::CBInstruction<0x3A>;
        table[0x3B] = &cpu_t::CBInstruction<0x3B>;
        table[0x3C] = &cpu_t::CBInstruction<0x3C>;
        table[0x3D] = &cpu_t::CBInstruction<0x3D>;
        table[0x3E] = &cpu_t::CBInstruction<0x3E>;
        table[0x3F] = &cpu_t::CBInstruction<0x3F>;
        table[0x40] = &cpu_t::CBInstruction<0x40>;
        table[0x41] = &cpu_t::CBInstruction<0x41>;
        table[0x42] = &cpu_t::CBInstruction<0x42>;
        table[0x43] = &cpu_t::CBInstruction<0x43>;
        table[0x44] = &cpu_t::CBInstruction<0x44>;
        table[0x45] = &cpu_t::CBInstruction<0x45>;
        table[0x46] = &cpu_t::CBInstruction<0x46>;
        table[0x47] = &cpu_t::CBInstruction<0x47>;
        table[0x48] = &cpu_t::CBInstruction<0x48>;
        table[0x49] = &cpu_t::CBInstruction<0x49>;
        table[0x4A] = &cpu_t::CBInstruction<0x4A>;
        table[0x4B] = &cpu_t::CBInstruction<0x4B>;
        table[0x4C] = &cpu_t::CBInstruction<0x4C>;
        table[0x4D] = &cpu_t::CBInstruction<0x4D>;
        table[0x4E] = &cpu_t::CBInstruction<0x4E>;
        table[0x4F] = &cpu_t::CBInstruction<0x4F>;
        table[0x50] = &cpu_t::CBInstruction<0x50>;
        table[0x51] = &cpu_t::CBInstruction<0x51>;
        table[0x52] = &cpu_t::CBInstruction<0x52>;
        table[0x53] = &cpu_t::CBInstruction<0x53>;
        table[0x54] = &cpu_t::CBInstruction<0x54>;
        table[0x55] = &cpu_t::CBInstruction<0x55>;
        table[0x56] = &cpu_t::CBInstruction<0x56>;
        table[0x57] = &cpu_t::CBInstruction<0x57>;
        table[0x58] = &cpu_t::CBInstruction<0x58>;
        table[0x59] = &cpu_t::CBInstruction<0x59>;
        table[0x5A] = &cpu_t::CBInstruction<0x5A>;
        table[0x5B] = &cpu_t::CBInstruction<0x5B>;
        table[0x5C] = &cpu_t::CBInstruction<0x5C>;
        table[0x5D] = &cpu_t::CBInstruction<0x5D>;
        table[0x5E] = &cpu_t::CBInstruction<0x5E>;
        table[0x5F] = &cpu_t::CBInstruction<0x5F>;
        table[0x60] = &cpu_t::CBInstruction<0x60>;
        table[0x61] = &cpu_t::CBInstruction<0x61>;
        table[0x62] = &cpu_t::CBInstruction<0x62>;
        table[0x63] = &cpu_t::CBInstruction<0x63>;
        table[0x64] = &cpu_t::CBInstruction<0x64>;
        table[0x65] = &cpu_t::CBInstruction<0x65>;
        table[0x66] = &cpu_t::CBInstruction<0x66>;
        table[0x67] = &cpu_t::CBInstruction<0x67>;
        table[0x68] = &cpu_t::CBInstruction<0x68>;
        table[0x69] = &cpu_t::CBInstruction<0x69>;
        table[0x6A] = &cpu_t::CBInstruction<0x6A>;
        table[0x6B] = &cpu_t::CBInstruction<0x6B>;
        table[0x6C] = &cpu_t::CBInstruction<0x6C>;
        table[0x6D] = &cpu_t::CBInstruction<0x6D>;
        table[0x6E] = &cpu_t::CBInstruction<0x6E>;
        table[0x6F] = &cpu_t::CBInstruction<0x6F>;
        table[0x70] = &cpu_t::CBInstruction<0x70>;
        table[0x71] = &cpu_t::CBInstruction<0x71>;
        table[0x72] = &cpu_t::CBInstruction<0x72>;
        table[0x73] = &cpu_t::CBInstruction<0x73>;
        table[0x74] = &cpu_t::CBInstruction<0x74>;
        table[0x75] = &cpu_t::CBInstruction<0x75>;
        table[0x76] = &cpu_t::CBInstruction<0x76>;
        table[0x77] = &cpu_t::CBInstruction<0x77>;
        table[0x78] = &cpu_t::CBInstruction<0x78>;
        table[0x79] = &cpu_t::CBInstruction<0x79>;
        table[0x7A] = &cpu_t::CBInstruction<0x7A>;
        table[0x7B] = &cpu_t::CBInstruction<0x7B>;
        table[0x7C] = &cpu_t::CBInstruction<0x7C>;
        table[0x7D] = &cpu_t::CBInstruction<0x7D>;
        table[0x7E] = &cpu_t::CBInstruction<0x7E>;
        table[0x7F] = &cpu_t::CBInstruction<0x7F>;
        table[0x80] = &cpu_t::CBInstruction<0x80>;
        table[0x81] = &cpu_t::CBInstruction<0x81>;
        table[0x82] = &cpu_t::CBInstruction<0x82>;
        table[0x83] = &cpu_t::CBInstruction<0x83>;
        table[0x84] = &cpu_t::CBInstruction<0x84>;
        table[0x85] = &cpu_t::CBInstruction<0x85>;
        table[0x86] = &cpu_t::CBInstruction<0x86>;
        table[0x87] = &cpu_t::CBInstruction<0x87>;
        table[0x88] = &cpu_t::CBInstruction<0x88>;
        table[0x89] = &cpu_t::CBInstruction<0x89>;
        table[0x8A] = &cpu_t::CBInstruction<0x8A>;
        table[0x8B] = &cpu_t::CBInstruction<0x8B>;
        table[0x8C] = &cpu_t::CBInstruction<0x8C>;
        table[0x8D] = &cpu_t::CBInstruction<0x8D>;
        table[0x8E] = &cpu_t::CBInstruction<0x8E>;
        table[0x8F] = &cpu_t::CBInstruction<0x8F>;
        table[0x90] = &cpu_t::CBInstruction<0x90>;
        table[0x91] = &cpu_t::CBInstruction<0x91>;
        table[0x92] = &cpu_t::CBInstruction<0x92>;
        table[0x93] = &cpu_t::CBInstruction<0x93>;
        table[0x94] = &cpu_t::CBInstruction<0x94>;
        table[0x95] = &cpu_t::CBInstruction<0x95>;
        table[0x96] = &cpu_t::CBInstruction<0x96>;
        table[0x97] = &cpu_t::CBInstruction<0x97>;
        table[0x98] = &cpu_t::CBInstruction<0x98>;
        table[0x99] = &cpu_t::CBInstruction<0x99>;
        table[0x9A] = &cpu_t::CBInstruction<0x9A>;
        table[0x9B] = &cpu_t::CBInstruction<0x9B>;
        table[0x9C] = &cpu_t::CBInstruction<0x9C>;
        table[0x9D] = &cpu_t::CBInstruction<0x9D>;
        table[0x9E] = &cpu_t::CBInstruction<0x9E>;
        table[0x9F] = &cpu_t::CBInstruction<0x9F>;
        table[0xA0] = &cpu_t::CBInstruction<0xA0>;
        table[0xA1] = &cpu_t::CBInstruction<0xA1>;
        table[0xA2] = &cpu_t::CBInstruction<0xA2>;
        table[0xA3] = &cpu_t::CBInstruction<0xA3>;
        table[0xA4] = &cpu_t::CBInstruction<0xA4>;
        table[0xA5] = &cpu_t::CBInstruction<0xA5>;
        table[0xA6] = &cpu_t::CBInstruction<0xA6>;
        table[0xA7] = &cpu_t::CBInstruction<0xA7>;
        table[0xA8] = &cpu_t::CBInstruction<0xA8>;
        table[0xA9] = &cpu_t::CBInstruction<0xA9>;
        table[0xAA] = &cpu_t::CBInstruction<0xAA>;
        table[0xAB] = &cpu_t::CBInstruction<0xAB>;
        table[0xAC] = &cpu_t::CBInstruction<0xAC>;
        table[0xAD] = &cpu_t::CBInstruction<0xAD>;
        table[0xAE] = &cpu_t::CBInstruction<0xAE>;
        table[0xAF] = &cpu_t::CBInstruction<0xAF>;
        table[0xB0] = &cpu_t::CBInstruction<0xB0>;
        table[0xB1] = &cpu_t::CBInstruction<0xB1>;
        table[0xB2] = &cpu_t::CBInstruction<0xB2>;
        table[0xB3] = &cpu_t::CBInstruction<0xB3>;
        table[0xB4] = &cpu_t::CBInstruction<0xB4>;
        table[0xB5] = &cpu_t::CBInstruction<0xB5>;
        table[0xB6] = &cpu_t::CBInstruction<0xB6>;
        table[0xB7] = &cpu_t::CBInstruction<0xB7>;
        table[0xB8] = &cpu_t::CBInstruction<0xB8>;
        table[0xB9] = &cpu_t::CBInstruction<0xB9>;
        table[0xBA] = &cpu_t::CBInstruction<0xBA>;
        table[0xBB] = &cpu_t::CBInstruction<0xBB>;
        table[0xBC] = &cpu_t::CBInstruction<0xBC>;
        table[0xBD] = &cpu_t::CBInstruction<0xBD>;
        table[0xBE] = &cpu_t::CBInstruction<0xBE>;
        table[0xBF] = &cpu_t::CBInstruction<0xBF>;
        table[0xC0] = &cpu_t::CBInstruction<0xC0>;
        table[0xC1] = &cpu_t::CBInstruction<0xC1>;
        table[0xC2] = &cpu_t::CBInstruction<0xC2>;
        table[0xC3] = &cpu_t::CBInstruction<0xC3>;
        table[0xC4] = &cpu_t::CBInstruction<0xC4>;
        table[0xC5] = &cpu_t::CBInstruction<0xC5>;
        table[0xC6] = &cpu_t::CBInstruction<0xC6>;
        table[0xC7] = &cpu_t::CBInstruction<0xC7>;
        table[0xC8] = &cpu_t::CBInstruction<0xC8>;
        table[0xC9] = &cpu_t::CBInstruction<0xC9>;
        table[0xCA] = &cpu_t::CBInstruction<0xCA>;
        table[0xCB] = &cpu_t::CBInstruction<0xCB>;
        table[0xCC] = &cpu_t::CBInstruction<0xCC>;
        table[0xCD] = &cpu_t::CBInstruction<0xCD>;
        table[0xCE] = &cpu_t::CBInstruction<0xCE>;
        table[0xCF] = &cpu_t::CBInstruction<0xCF>;
        table[0xD0] = &cpu_t::CBInstruction<0xD0>;
        table[0xD1] = &cpu_t::CBInstruction<0xD1>;
        table[0xD2] = &cpu_t::CBInstruction<0xD2>;
        table[0xD3] = &cpu_t::CBInstruction<0xD3>;
        table[0xD4] = &cpu_t::CBInstruction<0xD4>;
        table[0xD5] = &cpu_t::CBInstruction<0xD5>;
        table[0xD6] = &cpu_t::CBInstruction<0xD6>;
        table[0xD7] = &cpu_t::CBInstruction<0xD7>;
        table[0xD8] = &cpu_t::CBInstruction<0xD8>;
        table[0xD9] = &cpu_t::CBInstruction<0xD9>;
        table[0xDA] = &cpu_t::CBInstruction<0xDA>;
        table[0xDB] = &cpu_t::CBInstruction<0xDB>;
        table[0xDC] = &cpu_t::CBInstruction<0xDC>;
        table[0xDD] = &cpu_t::CBInstruction<0xDD>;
        table[0xDE] = &cpu_t::CBInstruction<0xDE>;
        table[0xDF] = &cpu_t::CBInstruction<0xDF>;
        table[0xE0] = &cpu_t::CBInstruction<0xE0>;
        table[0xE1] = &cpu_t::CBInstruction<0xE1>;
        table[0xE2] = &cpu_t::CBInstruction<0xE2>;
        table[0xE3] = &cpu_t::CBInstruction<0xE3>;
        table[0xE4] = &cpu_t::CBInstruction<0xE4>;
        table[0xE5] = &cpu_t::CBInstruction<0xE5>;
        table[0xE6] = &cpu_t::CBInstruction<0xE6>;
        table[0xE7] = &cpu_t::CBInstruction<0xE7>;
        table[0xE8] = &cpu_t::CBInstruction<0xE8>;
        table[0xE9] = &cpu_t::CBInstruction<0xE9>;
        table[0xEA] = &cpu_t::CBInstruction<0xEA>;
        table[0xEB] = &cpu_t::CBInstruction<0xEB>;
        table[0xEC] = &cpu_t::CBInstruction<0xEC>;
        table[0xED] = &cpu_t::CBInstruction<0xED>;
        table[0xEE] = &cpu_t::CBInstruction<0xEE>;
        table[0xEF] = &cpu_t::CBInstruction<0xEF>;
        table[0xF0] = &cpu_t::CBInstruction<0xF0>;
        table[0xF1] = &cpu_t::CBInstruction<0xF1>;
        table[0xF2] = &cpu_t::CBInstruction<0xF2>;
        table[0xF3] = &cpu_t::CBInstruction<0xF3>;
        table[0xF4] = &cpu_t::CBInstruction<0xF4>;
        table[0xF5] = &cpu_t::CBInstruction<0xF5>;
        table[0xF6] = &cpu_t::CBInstruction<0xF6>;
        table[0xF7] = &cpu_t::CBInstruction<0xF7>;
        table[0xF8] = &cpu_t::CBInstruction<0xF8>;
        table[0xF9] = &cpu_t::CBInstruction<0xF9>;
        table[0xFA] = &cpu_t::CBInstruction<0xFA>;
        table[0xFB] = &cpu_t::CBInstruction<0xFB>;
        table[0xFC] = &cpu_t::CBInstruction<0xFC>;
        table[0xFD] = &cpu_t::CBInstruction<0xFD>;
        table[0xFE] = &cpu_t::CBInstruction<0xFE>;
        table[0xFF] = &cpu_t::CBInstruction<0xFF>;
        return table;
    }();

    static constexpr std::array<instruction_fn, 256> opcode_table = [] {
        std::array<instruction_fn, 256> table{};
        table[0x00] = &cpu_t::NOP;
        table[0x06] = &cpu_t::LD<r8::B, u8_imm::IMM8>;
        table[0x0E] = &cpu_t::LD<r8::C, u8_imm::IMM8>;
        table[0x16] = &cpu_t::LD<r8::D, u8_imm::IMM8>;
        table[0x1E] = &cpu_t::LD<r8::E, u8_imm::IMM8>;
        table[0x26] = &cpu_t::LD<r8::H, u8_imm::IMM8>;
        table[0x2E] = &cpu_t::LD<r8::L, u8_imm::IMM8>;
        table[0x3E] = &cpu_t::LD<r8::A, u8_imm::IMM8>;
        table[0x40] = &cpu_t::LD<r8::B, r8::B>;
        table[0x41] = &cpu_t::LD<r8::B, r8::C>;
        table[0x42] = &cpu_t::LD<r8::B, r8::D>;
        table[0x43] = &cpu_t::LD<r8::B, r8::E>;
        table[0x44] = &cpu_t::LD<r8::B, r8::H>;
        table[0x45] = &cpu_t::LD<r8::B, r8::L>;
        table[0x47] = &cpu_t::LD<r8::B, r8::A>;
        table[0x48] = &cpu_t::LD<r8::C, r8::B>;
        table[0x49] = &cpu_t::LD<r8::C, r8::C>;
        table[0x4A] = &cpu_t::LD<r8::C, r8::D>;
        table[0x4B] = &cpu_t::LD<r8::C, r8::E>;
        table[0x4C] = &cpu_t::LD<r8::C, r8::H>;
        table[0x4D] = &cpu_t::LD<r8::C, r8::L>;
        table[0x4F] = &cpu_t::LD<r8::C, r8::A>;
        table[0x78] = &cpu_t::LD<r8::A, r8::B>;
        table[0x79] = &cpu_t::LD<r8::A, r8::C>;
        table[0x7A] = &cpu_t::LD<r8::A, r8::D>;
        table[0x7B] = &cpu_t::LD<r8::A, r8::E>;
        table[0x7C] = &cpu_t::LD<r8::A, r8::H>;
        table[0x7D] = &cpu_t::LD<r8::A, r8::L>;
        table[0x7E] = &cpu_t::LD<r8::A, mem::IND_HL>;
        table[0x7F] = &cpu_t::LD<r8::A, r8::A>;
        table[0x36] = &cpu_t::LD<mem::IND_HL, u8_imm::IMM8>;
        table[0x04] = &cpu_t::INC<r8::B>;
        table[0x05] = &cpu_t::DEC<r8::B>;
        table[0x0C] = &cpu_t::INC<r8::C>;
        table[0x0D] = &cpu_t::DEC<r8::C>;
        table[0x14] = &cpu_t::INC<r8::D>;
        table[0x15] = &cpu_t::DEC<r8::D>;
        table[0x1C] = &cpu_t::INC<r8::E>;
        table[0x1D] = &cpu_t::DEC<r8::E>;
        table[0x24] = &cpu_t::INC<r8::H>;
        table[0x25] = &cpu_t::DEC<r8::H>;
        table[0x2C] = &cpu_t::INC<r8::L>;
        table[0x2D] = &cpu_t::DEC<r8::L>;
        table[0x3C] = &cpu_t::INC<r8::A>;
        table[0x3D] = &cpu_t::DEC<r8::A>;
        table[0x80] = &cpu_t::ADD<r8::B>;
        table[0x81] = &cpu_t::ADD<r8::C>;
        table[0x82] = &cpu_t::ADD<r8::D>;
        table[0x83] = &cpu_t::ADD<r8::E>;
        table[0x84] = &cpu_t::ADD<r8::H>;
        table[0x85] = &cpu_t::ADD<r8::L>;
        table[0x86] = &cpu_t::ADD<mem::IND_HL>;
        table[0x87] = &cpu_t::ADD<r8::A>;
        table[0xC6] = &cpu_t::ADD<u8_imm::IMM8>;
        table[0xA0] = &cpu_t::AND<r8::B>;
        table[0xA1] = &cpu_t::AND<r8::C>;
        table[0xA2] = &cpu_t::AND<r8::D>;
        table[0xA3] = &cpu_t::AND<r8::E>;
        table[0xA4] = &cpu_t::AND<r8::H>;
        table[0xA5] = &cpu_t::AND<r8::L>;
        table[0xA6] = &cpu_t::AND<mem::IND_HL>;
        table[0xA7] = &cpu_t::AND<r8::A>;
        table[0xE6] = &cpu_t::AND<u8_imm::IMM8>;
        table[0xB0] = &cpu_t::OR<r8::B>;
        table[0xB1] = &cpu_t::OR<r8::C>;
        table[0xB2] = &cpu_t::OR<r8::D>;
        table[0xB3] = &cpu_t::OR<r8::E>;
        table[0xB4] = &cpu_t::OR<r8::H>;
        table[0xB5] = &cpu_t::OR<r8::L>;
        table[0xB6] = &cpu_t::OR<mem::IND_HL>;
        table[0xB7] = &cpu_t::OR<r8::A>;
        table[0xF6] = &cpu_t::OR<u8_imm::IMM8>;
        table[0xAF] = &cpu_t::XOR<r8::A>;
        table[0xFE] = &cpu_t::CP<u8_imm::IMM8>;
        table[0xF3] = &cpu_t::DI;
        table[0xFB] = &cpu_t::EI;
        table[0x76] = &cpu_t::HALT;
        table[0xCB] = &cpu_t::CB;
        table[0x40] = &cpu_t::LD<r8::B, r8::B>;
        table[0x41] = &cpu_t::LD<r8::B, r8::C>;
        table[0x42] = &cpu_t::LD<r8::B, r8::D>;
        table[0x43] = &cpu_t::LD<r8::B, r8::E>;
        table[0x44] = &cpu_t::LD<r8::B, r8::H>;
        table[0x45] = &cpu_t::LD<r8::B, r8::L>;
        table[0x46] = &cpu_t::LD<r8::B, mem::IND_HL>;
        table[0x47] = &cpu_t::LD<r8::B, r8::A>;
        table[0x48] = &cpu_t::LD<r8::C, r8::B>;
        table[0x49] = &cpu_t::LD<r8::C, r8::C>;
        table[0x4A] = &cpu_t::LD<r8::C, r8::D>;
        table[0x4B] = &cpu_t::LD<r8::C, r8::E>;
        table[0x4C] = &cpu_t::LD<r8::C, r8::H>;
        table[0x4D] = &cpu_t::LD<r8::C, r8::L>;
        table[0x4E] = &cpu_t::LD<r8::C, mem::IND_HL>;
        table[0x4F] = &cpu_t::LD<r8::C, r8::A>;
        table[0x50] = &cpu_t::LD<r8::D, r8::B>;
        table[0x51] = &cpu_t::LD<r8::D, r8::C>;
        table[0x52] = &cpu_t::LD<r8::D, r8::D>;
        table[0x53] = &cpu_t::LD<r8::D, r8::E>;
        table[0x54] = &cpu_t::LD<r8::D, r8::H>;
        table[0x55] = &cpu_t::LD<r8::D, r8::L>;
        table[0x56] = &cpu_t::LD<r8::D, mem::IND_HL>;
        table[0x57] = &cpu_t::LD<r8::D, r8::A>;
        table[0x58] = &cpu_t::LD<r8::E, r8::B>;
        table[0x59] = &cpu_t::LD<r8::E, r8::C>;
        table[0x5A] = &cpu_t::LD<r8::E, r8::D>;
        table[0x5B] = &cpu_t::LD<r8::E, r8::E>;
        table[0x5C] = &cpu_t::LD<r8::E, r8::H>;
        table[0x5D] = &cpu_t::LD<r8::E, r8::L>;
        table[0x5E] = &cpu_t::LD<r8::E, mem::IND_HL>;
        table[0x5F] = &cpu_t::LD<r8::E, r8::A>;
        table[0x60] = &cpu_t::LD<r8::H, r8::B>;
        table[0x61] = &cpu_t::LD<r8::H, r8::C>;
        table[0x62] = &cpu_t::LD<r8::H, r8::D>;
        table[0x63] = &cpu_t::LD<r8::H, r8::E>;
        table[0x64] = &cpu_t::LD<r8::H, r8::H>;
        table[0x65] = &cpu_t::LD<r8::H, r8::L>;
        table[0x66] = &cpu_t::LD<r8::H, mem::IND_HL>;
        table[0x67] = &cpu_t::LD<r8::H, r8::A>;
        table[0x68] = &cpu_t::LD<r8::L, r8::B>;
        table[0x69] = &cpu_t::LD<r8::L, r8::C>;
        table[0x6A] = &cpu_t::LD<r8::L, r8::D>;
        table[0x6B] = &cpu_t::LD<r8::L, r8::E>;
        table[0x6C] = &cpu_t::LD<r8::L, r8::H>;
        table[0x6D] = &cpu_t::LD<r8::L, r8::L>;
        table[0x6E] = &cpu_t::LD<r8::L, mem::IND_HL>;
        table[0x6F] = &cpu_t::LD<r8::L, r8::A>;
        table[0x70] = &cpu_t::LD<mem::IND_HL, r8::B>;
        table[0x71] = &cpu_t::LD<mem::IND_HL, r8::C>;
        table[0x72] = &cpu_t::LD<mem::IND_HL, r8::D>;
        table[0x73] = &cpu_t::LD<mem::IND_HL, r8::E>;
        table[0x74] = &cpu_t::LD<mem::IND_HL, r8::H>;
        table[0x75] = &cpu_t::LD<mem::IND_HL, r8::L>;
        table[0x77] = &cpu_t::LD<mem::IND_HL, r8::A>;
        table[0x78] = &cpu_t::LD<r8::A, r8::B>;
        table[0x79] = &cpu_t::LD<r8::A, r8::C>;
        table[0x7A] = &cpu_t::LD<r8::A, r8::D>;
        table[0x7B] = &cpu_t::LD<r8::A, r8::E>;
        table[0x7C] = &cpu_t::LD<r8::A, r8::H>;
        table[0x7D] = &cpu_t::LD<r8::A, r8::L>;
        table[0x7E] = &cpu_t::LD<r8::A, mem::IND_HL>;
        table[0x7F] = &cpu_t::LD<r8::A, r8::A>;
        table[0x04] = &cpu_t::INC<r8::B>;
        table[0x05] = &cpu_t::DEC<r8::B>;
        table[0x0C] = &cpu_t::INC<r8::C>;
        table[0x0D] = &cpu_t::DEC<r8::C>;
        table[0x14] = &cpu_t::INC<r8::D>;
        table[0x15] = &cpu_t::DEC<r8::D>;
        table[0x1C] = &cpu_t::INC<r8::E>;
        table[0x1D] = &cpu_t::DEC<r8::E>;
        table[0x24] = &cpu_t::INC<r8::H>;
        table[0x25] = &cpu_t::DEC<r8::H>;
        table[0x2C] = &cpu_t::INC<r8::L>;
        table[0x2D] = &cpu_t::DEC<r8::L>;
        table[0x34] = &cpu_t::INC<mem::IND_HL>;
        table[0x35] = &cpu_t::DEC<mem::IND_HL>;
        table[0x3C] = &cpu_t::INC<r8::A>;
        table[0x3D] = &cpu_t::DEC<r8::A>;
        table[0x80] = &cpu_t::ADD<r8::B>;
        table[0x81] = &cpu_t::ADD<r8::C>;
        table[0x82] = &cpu_t::ADD<r8::D>;
        table[0x83] = &cpu_t::ADD<r8::E>;
        table[0x84] = &cpu_t::ADD<r8::H>;
        table[0x85] = &cpu_t::ADD<r8::L>;
        table[0x86] = &cpu_t::ADD<mem::IND_HL>;
        table[0x87] = &cpu_t::ADD<r8::A>;
        table[0x88] = &cpu_t::ADC<r8::B>;
        table[0x89] = &cpu_t::ADC<r8::C>;
        table[0x8A] = &cpu_t::ADC<r8::D>;
        table[0x8B] = &cpu_t::ADC<r8::E>;
        table[0x8C] = &cpu_t::ADC<r8::H>;
        table[0x8D] = &cpu_t::ADC<r8::L>;
        table[0x8E] = &cpu_t::ADC<mem::IND_HL>;
        table[0x8F] = &cpu_t::ADC<r8::A>;
        table[0x90] = &cpu_t::SUB<r8::B>;
        table[0x91] = &cpu_t::SUB<r8::C>;
        table[0x92] = &cpu_t::SUB<r8::D>;
        table[0x93] = &cpu_t::SUB<r8::E>;
        table[0x94] = &cpu_t::SUB<r8::H>;
        table[0x95] = &cpu_t::SUB<r8::L>;
        table[0x96] = &cpu_t::SUB<mem::IND_HL>;
        table[0x97] = &cpu_t::SUB<r8::A>;
        table[0x98] = &cpu_t::SBC<r8::B>;
        table[0x99] = &cpu_t::SBC<r8::C>;
        table[0x9A] = &cpu_t::SBC<r8::D>;
        table[0x9B] = &cpu_t::SBC<r8::E>;
        table[0x9C] = &cpu_t::SBC<r8::H>;
        table[0x9D] = &cpu_t::SBC<r8::L>;
        table[0x9E] = &cpu_t::SBC<mem::IND_HL>;
        table[0x9F] = &cpu_t::SBC<r8::A>;
        table[0xA0] = &cpu_t::AND<r8::B>;
        table[0xA1] = &cpu_t::AND<r8::C>;
        table[0xA2] = &cpu_t::AND<r8::D>;
        table[0xA3] = &cpu_t::AND<r8::E>;
        table[0xA4] = &cpu_t::AND<r8::H>;
        table[0xA5] = &cpu_t::AND<r8::L>;
        table[0xA6] = &cpu_t::AND<mem::IND_HL>;
        table[0xA7] = &cpu_t::AND<r8::A>;
        table[0xA8] = &cpu_t::XOR<r8::B>;
        table[0xA9] = &cpu_t::XOR<r8::C>;
        table[0xAA] = &cpu_t::XOR<r8::D>;
        table[0xAB] = &cpu_t::XOR<r8::E>;
        table[0xAC] = &cpu_t::XOR<r8::H>;
        table[0xAD] = &cpu_t::XOR<r8::L>;
        table[0xAE] = &cpu_t::XOR<mem::IND_HL>;
        table[0xAF] = &cpu_t::XOR<r8::A>;
        table[0xB0] = &cpu_t::OR<r8::B>;
        table[0xB1] = &cpu_t::OR<r8::C>;
        table[0xB2] = &cpu_t::OR<r8::D>;
        table[0xB3] = &cpu_t::OR<r8::E>;
        table[0xB4] = &cpu_t::OR<r8::H>;
        table[0xB5] = &cpu_t::OR<r8::L>;
        table[0xB6] = &cpu_t::OR<mem::IND_HL>;
        table[0xB7] = &cpu_t::OR<r8::A>;
        table[0xB8] = &cpu_t::CP<r8::B>;
        table[0xB9] = &cpu_t::CP<r8::C>;
        table[0xBA] = &cpu_t::CP<r8::D>;
        table[0xBB] = &cpu_t::CP<r8::E>;
        table[0xBC] = &cpu_t::CP<r8::H>;
        table[0xBD] = &cpu_t::CP<r8::L>;
        table[0xBE] = &cpu_t::CP<mem::IND_HL>;
        table[0xBF] = &cpu_t::CP<r8::A>;
        table[0xC6] = &cpu_t::ADD<u8_imm::IMM8>;
        table[0xCE] = &cpu_t::ADC<u8_imm::IMM8>;
        table[0xD6] = &cpu_t::SUB<u8_imm::IMM8>;
        table[0xDE] = &cpu_t::SBC<u8_imm::IMM8>;
        table[0xE6] = &cpu_t::AND<u8_imm::IMM8>;
        table[0xEE] = &cpu_t::XOR<u8_imm::IMM8>;
        table[0xF6] = &cpu_t::OR<u8_imm::IMM8>;
        table[0xFE] = &cpu_t::CP<u8_imm::IMM8>;
        table[0x01] = &cpu_t::LD16<r16::BC>;
        table[0x11] = &cpu_t::LD16<r16::DE>;
        table[0x21] = &cpu_t::LD16<r16::HL>;
        table[0x31] = &cpu_t::LD16<r16::SP>;
        table[0x03] = &cpu_t::INC<r16::BC>;
        table[0x13] = &cpu_t::INC<r16::DE>;
        table[0x23] = &cpu_t::INC<r16::HL>;
        table[0x33] = &cpu_t::INC<r16::SP>;
        table[0x0B] = &cpu_t::DEC<r16::BC>;
        table[0x1B] = &cpu_t::DEC<r16::DE>;
        table[0x2B] = &cpu_t::DEC<r16::HL>;
        table[0x3B] = &cpu_t::DEC<r16::SP>;
        table[0x09] = &cpu_t::ADD<r16::BC>;
        table[0x19] = &cpu_t::ADD<r16::DE>;
        table[0x29] = &cpu_t::ADD<r16::HL>;
        table[0x39] = &cpu_t::ADD<r16::SP>;
        table[0x07] = &cpu_t::rotate_accumulator<false, true>;
        table[0x0F] = &cpu_t::rotate_accumulator<false, false>;
        table[0x17] = &cpu_t::rotate_accumulator<true, true>;
        table[0x1F] = &cpu_t::rotate_accumulator<true, false>;
        table[0x02] = &cpu_t::LD<mem::IND_BC, r8::A>;
        table[0x12] = &cpu_t::LD<mem::IND_DE, r8::A>;
        table[0x0A] = &cpu_t::LD<r8::A, mem::IND_BC>;
        table[0x1A] = &cpu_t::LD<r8::A, mem::IND_DE>;
        table[0x22] = &cpu_t::LD<mem::HLI, r8::A>;
        table[0x32] = &cpu_t::LD<mem::HLD, r8::A>;
        table[0x2A] = &cpu_t::LD<r8::A, mem::HLI>;
        table[0x3A] = &cpu_t::LD<r8::A, mem::HLD>;
        table[0xEA] = &cpu_t::LD<mem::ABS16, r8::A>;
        table[0xFA] = &cpu_t::LD<r8::A, mem::ABS16>;
        table[0xE0] = &cpu_t::LD<mem::HIGH8, r8::A>;
        table[0xF0] = &cpu_t::LD<r8::A, mem::HIGH8>;
        table[0xE2] = &cpu_t::LD<mem::IND_C, r8::A>;
        table[0xF2] = &cpu_t::LD<r8::A, mem::IND_C>;
        table[0x27] = &cpu_t::DAA;
        table[0x2F] = &cpu_t::CPL;
        table[0x37] = &cpu_t::SCF;
        table[0x3F] = &cpu_t::CCF;
        table[0x10] = &cpu_t::STOP;
        table[0xF3] = &cpu_t::DI;
        table[0xFB] = &cpu_t::EI;
        table[0x76] = &cpu_t::HALT;
        table[0xC9] = &cpu_t::RET;
        table[0xD9] = &cpu_t::RETI;
        table[0xC5] = &cpu_t::PUSH<r16::BC>;
        table[0xD5] = &cpu_t::PUSH<r16::DE>;
        table[0xE5] = &cpu_t::PUSH<r16::HL>;
        table[0xF5] = &cpu_t::PUSH<r16::AF>;
        table[0xC1] = &cpu_t::POP<r16::BC>;
        table[0xD1] = &cpu_t::POP<r16::DE>;
        table[0xE1] = &cpu_t::POP<r16::HL>;
        table[0xF1] = &cpu_t::POP<r16::AF>;
        table[0xC7] = &cpu_t::RST<0x00>;
        table[0xCF] = &cpu_t::RST<0x08>;
        table[0xD7] = &cpu_t::RST<0x10>;
        table[0xDF] = &cpu_t::RST<0x18>;
        table[0xE7] = &cpu_t::RST<0x20>;
        table[0xEF] = &cpu_t::RST<0x28>;
        table[0xF7] = &cpu_t::RST<0x30>;
        table[0xFF] = &cpu_t::RST<0x38>;
        table[0x18] = &cpu_t::JR<s8_imm::IMM8>;
        table[0x20] = &cpu_t::JR<cc::NZ, s8_imm::IMM8>;
        table[0x28] = &cpu_t::JR<cc::Z, s8_imm::IMM8>;
        table[0x30] = &cpu_t::JR<cc::NC, s8_imm::IMM8>;
        table[0x38] = &cpu_t::JR<cc::C, s8_imm::IMM8>;
        table[0xC3] = &cpu_t::JP<u16_imm::IMM16>;
        table[0xE9] = &cpu_t::JP<r16::HL>;
        table[0xC2] = &cpu_t::JP<cc::NZ, u16_imm::IMM16>;
        table[0xCA] = &cpu_t::JP<cc::Z, u16_imm::IMM16>;
        table[0xD2] = &cpu_t::JP<cc::NC, u16_imm::IMM16>;
        table[0xDA] = &cpu_t::JP<cc::C, u16_imm::IMM16>;
        table[0xCD] = &cpu_t::CALL<u16_imm::IMM16>;
        table[0xC4] = &cpu_t::CALL<cc::NZ, u16_imm::IMM16>;
        table[0xCC] = &cpu_t::CALL<cc::Z, u16_imm::IMM16>;
        table[0xD4] = &cpu_t::CALL<cc::NC, u16_imm::IMM16>;
        table[0xDC] = &cpu_t::CALL<cc::C, u16_imm::IMM16>;
        table[0xC0] = &cpu_t::RET<cc::NZ>;
        table[0xC8] = &cpu_t::RET<cc::Z>;
        table[0xD0] = &cpu_t::RET<cc::NC>;
        table[0xD8] = &cpu_t::RET<cc::C>;
        table[0x08] = &cpu_t::LD_ABS_SP;
        table[0xE8] = &cpu_t::ADD<s8_imm::IMM8>;
        table[0xF8] = &cpu_t::LD_HL_SP_OFFSET;
        table[0xF9] = &cpu_t::LD_SP_HL;
        return table;
    }();
};
} // namespace gb

#endif // GB_EMULATOR_CPU_H
