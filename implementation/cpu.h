//
// Created by herman on 9/27/26.
//

#ifndef GB_EMULATOR_CPU_H
#define GB_EMULATOR_CPU_H
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <stdexcept>

#include "cpu_timing.h"

#include "memory_bus.h"
#include "operands.h"
#include "save_state.h"

namespace gb {
template <auto> inline constexpr bool dependent_false_v = false;

class cpu_t {
  public:
    using u8 = std::uint8_t;
    using u16 = std::uint16_t;
    using cycles_t = std::uint64_t;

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
        halt_sample_valid_ = false;
    }

    void step() {
        ++total_cycles;
        const bool halt_sampled = halt_sample_valid_;
        halt_sample_valid_ = false;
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
            // While halted, the DMG samples the interrupt lines for the
            // wake-up two T-cycles into the machine cycle (see
            // latch_halt_wakeup()); without a latched sample (standalone CPU
            // use) the lines are read now.
            const u8 if_reg = halt_sampled ? halt_sample_if_ : bus.interrupt_flags();
            const u8 ie_reg = halt_sampled ? halt_sample_ie_ : bus.interrupt_enable();
            // HALT ends as soon as an enabled interrupt is requested
            // (IE & IF != 0), whatever IME is; with IME=1 it is then
            // serviced, with IME=0 execution simply continues. A request
            // whose IE bit is clear does not wake the CPU (Pan Docs "HALT";
            // Mooneye madness/mgb_oam_dma_halt_sprites halts with IE=0 and
            // relies on staying halted).
            const bool wake = (if_reg & ie_reg & 0x1Fu) != 0;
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
        // A pending VRAM DMA runs between the opcode fetch and the execution.
        bus.cpu_opcode_fetched();
        if (begin_cycle_visible_instruction(opcode)) {
            return;
        }
        execute_register_instruction(opcode);
        // The duration of every instruction comes from the timing table, so
        // that the immediate path and the staged path cannot disagree about
        // it.
        cycles_until_next_op = instruction_machine_cycles(opcode);
        retire_instruction();
        if (cycles_until_next_op != 0) {
            --cycles_until_next_op;
        }
    }

    // Samples IE and IF for the HALT wake-up decision of the current
    // machine cycle. The emulator calls this two T-cycles into every machine
    // cycle: on the DMG a halted CPU notices an interrupt request two
    // T-cycles later within the machine cycle than a running CPU, which
    // checks for interrupts at the machine cycle boundary (documented by
    // SameBoy's SM83 core and required by the Mooneye PPU interrupt tests
    // together with the Mealybug Tearoom mode 3 tests).
    void latch_halt_wakeup() noexcept {
        halt_sample_if_ = bus.interrupt_flags();
        halt_sample_ie_ = bus.interrupt_enable();
        halt_sample_valid_ = true;
    }

    // Register values the CGB boot ROM leaves behind (Pan Docs, "Power Up
    // Sequence"): A = $11 identifies a CGB to the cartridge.
    void load_cgb_post_boot_registers(const bool compatibility_mode, const u8 title_checksum) noexcept {
        a = 0x11;
        f = 0x80;
        c = 0x00;
        if (compatibility_mode) {
            b = title_checksum;
            d = 0x00;
            e = 0x08;
            const bool logo_map = title_checksum == 0x43 || title_checksum == 0x58;
            h = logo_map ? 0x99 : 0x00;
            l = logo_map ? 0x1A : 0x7C;
        } else {
            b = 0x00;
            d = 0xFF;
            e = 0x56;
            h = 0x00;
            l = 0x0D;
        }
    }
    [[nodiscard]] bool is_halted() const noexcept {
        return halted;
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

    // Save states: every member except the bus reference.
    void serialize(state_io& io) {
        io.section("CPU ");
        for (u8* reg : {&a, &b, &c, &d, &e, &f, &h, &l}) {
            io.value(*reg);
        }
        io.value(sp);
        io.value(pc);
        io.value(cycles_until_next_op);
        io.value(total_cycles);
        io.value(instructions_retired_);
        io.value(ime);
        io.value(ime_enable_delay);
        io.value(halted);
        io.value(stopped);
        io.value(halt_bug);
        io.value(halt_sample_valid_);
        io.value(halt_sample_if_);
        io.value(halt_sample_ie_);
        io.value(micro_instruction_active_);
        io.value(micro_opcode_);
        io.value(micro_stage_);
        io.value(micro_data_);
        io.value(micro_cb_opcode_);
        io.value(micro_address_);
        io.value(pending_idu_access_);
        io.value(interrupt_active_);
        io.value(interrupt_cancelled_);
        io.value(interrupt_stage_);
        io.value(interrupt_vector_);
        io.value(interrupt_mask_);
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
    bool halt_sample_valid_{};
    u8 halt_sample_if_{};
    u8 halt_sample_ie_{};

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

    // Opcode timing tables are defined in cpu_timing.h and included above.
    // They are namespace-scope constexpr variables (gb::opcode_timings,
    // gb::cb_opcode_timings) used by the CPU execution functions below.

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
            write_register_pair_index((opcode >> 4) & 3, value);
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
                enter_stop();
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

    // STOP either performs an armed CGB speed switch (KEY1 bit 0), after
    // which the bus pauses the CPU, or enters STOP mode.
    void enter_stop() noexcept {
        if (bus.speed_switch_armed()) {
            bus.perform_speed_switch();
        } else {
            stopped = true;
        }
    }

    // The 16-bit register pairs as encoded in bits 4-5 of the opcode of the
    // 16-bit increment, decrement and addition instructions.
    [[nodiscard]] u16 read_register_pair_index(const unsigned index) const noexcept {
        switch (index) {
        case 0:
            return read<r16::BC>();
        case 1:
            return read<r16::DE>();
        case 2:
            return read<r16::HL>();
        default:
            return sp;
        }
    }

    void write_register_pair_index(const unsigned index, const u16 value) noexcept {
        switch (index) {
        case 0:
            write<r16::BC>(value);
            break;
        case 1:
            write<r16::DE>(value);
            break;
        case 2:
            write<r16::HL>(value);
            break;
        default:
            sp = value;
            break;
        }
    }

    // The instructions that make no bus access after their opcode fetch:
    // register loads and arithmetic, the accumulator rotates and flag
    // operations, the 16-bit increments, decrements and additions, HALT,
    // DI/EI, JP HL and LD SP,HL. Their whole effect is applied at dispatch
    // because nothing outside the CPU can observe when within the
    // instruction it happens. Every opcode for which
    // is_cycle_visible_instruction() is true is executed by the staged path
    // instead and never reaches this function.
    void execute_register_instruction(const u8 opcode) {
        if (opcode >= 0x40 && opcode <= 0x7F && opcode != 0x76) { // LD r,r
            write_register_index((opcode >> 3u) & 7, read_register_index(opcode & 7u));
            advance_pc<>();
            return;
        }
        if (opcode >= 0x80 && opcode <= 0xBF) { // ADD/ADC/SUB/SBC/AND/XOR/OR/CP A,r
            apply_alu((opcode >> 3u) & 7, read_register_index(opcode & 7u));
            advance_pc<>();
            return;
        }
        if ((opcode & 0xC7u) == 0x04 || (opcode & 0xC7u) == 0x05) { // INC r / DEC r
            const unsigned target = (opcode >> 3u) & 7;
            const bool increment = (opcode & 1u) == 0;
            const u8 value = read_register_index(target);
            const u8 result = static_cast<u8>(increment ? value + 1 : value - 1);
            set_flag<flag_bits::z>(result == 0);
            set_flag<flag_bits::n>(!increment);
            set_flag<flag_bits::h>(increment ? (value & 0x0F) == 0x0F : (value & 0x0F) == 0);
            write_register_index(target, result);
            advance_pc<>();
            return;
        }
        switch (opcode) {
        case 0x00: // NOP
            advance_pc<>();
            break;
        case 0x03: // INC rr
        case 0x13:
        case 0x23:
        case 0x33:
        case 0x0B: // DEC rr
        case 0x1B:
        case 0x2B:
        case 0x3B: {
            const unsigned pair = (opcode >> 4u) & 3;
            const u16 before = read_register_pair_index(pair);
            write_register_pair_index(
                pair, static_cast<u16>((opcode & 0x08u) == 0 ? before + 1 : before - 1));
            // The 16-bit increment/decrement unit of the CPU drives the
            // address bus during the second machine cycle of the instruction,
            // even though the instruction performs no memory access of its
            // own. The DMG OAM corruption bug depends on that access.
            pending_idu_access_ = before;
            advance_pc<>();
            break;
        }
        case 0x09: // ADD HL,rr
        case 0x19:
        case 0x29:
        case 0x39: {
            const u16 lhs = read<r16::HL>();
            const u16 rhs = read_register_pair_index((opcode >> 4u) & 3);
            const std::uint32_t result =
                static_cast<std::uint32_t>(lhs) + static_cast<std::uint32_t>(rhs);
            // Z is unaffected.
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(((lhs & 0x0FFF) + (rhs & 0x0FFF)) > 0x0FFF);
            set_flag<flag_bits::c>(result > 0xFFFF);
            write<r16::HL>(static_cast<u16>(result));
            advance_pc<>();
            break;
        }
        case 0x07: // RLCA
        case 0x0F: // RRCA
        case 0x17: // RLA
        case 0x1F: // RRA
            rotate_accumulator((opcode & 0x10u) != 0, (opcode & 0x08u) == 0);
            break;
        case 0x27: // DAA
            decimal_adjust_accumulator();
            break;
        case 0x2F: // CPL
            a = static_cast<u8>(~a);
            set_flag<flag_bits::n>(true);
            set_flag<flag_bits::h>(true);
            advance_pc<>();
            break;
        case 0x37: // SCF
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(false);
            set_flag<flag_bits::c>(true);
            advance_pc<>();
            break;
        case 0x3F: // CCF
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(false);
            set_flag<flag_bits::c>(!get_flag<flag_bits::c>());
            advance_pc<>();
            break;
        case 0x76: // HALT
            halt();
            break;
        case 0xE9: { // JP HL
            const u16 target = read<r16::HL>();
            advance_pc<>();
            pc = target;
            break;
        }
        case 0xF3: // DI
            ime = false;
            ime_enable_delay = 0;
            advance_pc<>();
            break;
        case 0xF9: // LD SP,HL
            sp = read<r16::HL>();
            advance_pc<>();
            break;
        case 0xFB: // EI
            // IME becomes enabled after the instruction following EI.
            // Do not postpone an already pending EI when EI instructions are
            // consecutive: the first EI takes effect after the second
            // instruction.
            if (!ime && ime_enable_delay == 0)
                ime_enable_delay = 2;
            advance_pc<>();
            break;
        default:
            // The unused opcodes 0xD3, 0xDB, 0xDD, 0xE3, 0xE4, 0xEB, 0xEC,
            // 0xED, 0xF4, 0xFC and 0xFD lock up the real CPU.
            throw_unimplemented(opcode);
        }
    }

    void rotate_accumulator(const bool through_carry, const bool left) noexcept {
        const u8 value = a;
        const bool outgoing = left ? (value & 0x80) != 0 : (value & 1) != 0;
        const u8 incoming =
            static_cast<u8>(through_carry ? get_flag<flag_bits::c>() : outgoing);
        a = left ? static_cast<u8>((value << 1) | incoming)
                 : static_cast<u8>((value >> 1) | (incoming << 7));
        // Unlike the CB prefixed rotates, the accumulator rotates always
        // clear Z.
        set_flag<flag_bits::z>(false);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>(outgoing);
        advance_pc<>();
    }

    void decimal_adjust_accumulator() noexcept {
        u8 value = a;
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

        a = value;

        set_flag<flag_bits::z>(value == 0);
        set_flag<flag_bits::h>(false);

        advance_pc<>();
    }

    void halt() noexcept {
        // With IME=0 and an interrupt already pending, HALT does not halt
        // the CPU; the byte after HALT is then read twice (HALT bug).
        const bool pending = (bus.interrupt_flags() & bus.interrupt_enable()) != 0;
        const bool trigger_halt_bug = !ime && pending;
        if (!trigger_halt_bug) {
            halted = true;
        }
        advance_pc<>();
        halt_bug = trigger_halt_bug;
    }
};
} // namespace gb

#endif // GB_EMULATOR_CPU_H
