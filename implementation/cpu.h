//
// Created by herman on 9/27/26.
//

#ifndef GB_EMULATOR_CPU_H
#define GB_EMULATOR_CPU_H
#include <algorithm>
#include <array>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "cpu_timing.h"
#include "hardware.h"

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

    explicit cpu_t(memory_bus_t& memory_bus) noexcept : bus_(&memory_bus) {
        reset();
    }

    void reset(const reset_mode mode = reset_mode::post_boot) noexcept {
        if (mode == reset_mode::post_boot) {
            load_registers(dmg_post_boot_registers);
            sp = post_boot_sp;
            pc = cart_header::entry_point;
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
            bus().oam_bug_idu(pending_idu_access_);
            pending_idu_access_ = 0;
        }
        if (interrupt_active_) {
            if (interrupt_stage_ == 2) {
                // The implied decrement of the stack pointer drives the
                // address bus in the cycle before the first push. The DMG OAM
                // corruption bug depends on that access.
                bus().oam_bug_idu(sp);
            } else if (interrupt_stage_ == 3) {
                // The upper PC byte is pushed first. On real hardware IE and
                // IF are re-sampled after this write, so a push that
                // overwrites IE can cancel a dispatch that was already in
                // progress.
                --sp;
                // The write shares its machine cycle with the second
                // decrement of the stack pointer.
                bus().oam_bug_write(sp, high_byte(pc));
                const u8 pending =
                    static_cast<u8>(bus().interrupt_flags() & bus().interrupt_enable());
                if (pending == 0) {
                    // Cancelled dispatch: IF stays untouched and PC is set to
                    // 0x0000 in stage 4. The lower-byte push still happens and
                    // the remaining dispatch cycles are still consumed.
                    interrupt_cancelled_ = true;
                } else {
                    u8 m = irq::vblank;
                    u16 v = irq::vblank_vector;
                    while ((pending & m) == 0) {
                        m = static_cast<u8>(m << 1u);
                        v += irq::vector_spacing;
                    }
                    interrupt_vector_ = v;
                    interrupt_mask_ = m;
                    bus().write(io::if_, static_cast<u8>(bus().interrupt_flags() & ~unsigned{interrupt_mask_}));
                }
            } else if (interrupt_stage_ == 4) {
                --sp;
                bus().write(sp, static_cast<u8>(pc));
                // A cancelled dispatch resumes at 0x0000, not at the vector.
                pc = interrupt_cancelled_ ? 0x0000 : interrupt_vector_;
            }
            ++interrupt_stage_;
            if (cycles_until_next_op != 0) {
                cycles_until_next_op--;
            }
            if (cycles_until_next_op == 0) {
                interrupt_active_ = false;
            }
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
            if ((bus().interrupt_flags() & irq::joypad) == 0) {
                return;
            }
            stopped = false;
        }
        if (halted) {
            // While halted, the DMG samples the interrupt lines for the
            // wake-up two T-cycles into the machine cycle (see
            // latch_halt_wakeup()); without a latched sample (standalone CPU
            // use) the lines are read now.
            const u8 if_reg = halt_sampled ? halt_sample_if_ : bus().interrupt_flags();
            const u8 ie_reg = halt_sampled ? halt_sample_ie_ : bus().interrupt_enable();
            // HALT ends as soon as an enabled interrupt is requested
            // (IE & IF != 0), whatever IME is; with IME=1 it is then
            // serviced, with IME=0 execution simply continues. A request
            // whose IE bit is clear does not wake the CPU (Pan Docs "HALT";
            // Mooneye madness/mgb_oam_dma_halt_sprites halts with IE=0 and
            // relies on staying halted).
            const bool wake = (unsigned{if_reg} & ie_reg & irq::all) != 0;
            if (wake) {
                halted = false;
            } else {
                return;
            }
        }
        const u8 pending =
            static_cast<u8>(bus().interrupt_flags() & bus().interrupt_enable());
        if (pending != 0 && ime) {
            service_interrupt(pending);
            return;
        }
        const u8 opcode = bus().read(pc);
        // A pending VRAM DMA runs between the opcode fetch and the execution.
        bus().cpu_opcode_fetched();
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
        halt_sample_if_ = bus().interrupt_flags();
        halt_sample_ie_ = bus().interrupt_enable();
        halt_sample_valid_ = true;
    }

    // The DMG boot ROM ends its header check with ADD A,[$014D], where A is
    // $19 plus the bytes $0134-$014C, and leaves the flags of that addition
    // in F: Z is set for a valid header, and H and C depend on the checksum
    // byte (Pan Docs' $B0 is the common case).
    void load_dmg_post_boot_flags(const u8 header_sum, const u8 header_checksum) noexcept {
        a = header_sum;
        add_to_a(header_checksum, false);
        a = dmg_post_boot_registers.a;
    }

    // Register values the CGB boot ROM leaves behind (Pan Docs, "Power Up
    // Sequence"): A = $11 identifies a CGB to the cartridge.
    void load_cgb_post_boot_registers(const bool compatibility_mode, const u8 title_checksum) noexcept {
        if (compatibility_mode) {
            // B holds the title checksum, and HL depends on it.
            const bool logo_map = std::ranges::contains(cgb_logo_map_title_checksums, title_checksum);
            r8_values registers = logo_map ? cgb_compat_logo_map_registers : cgb_compat_registers;
            registers.b = title_checksum;
            load_registers(registers);
        } else {
            load_registers(cgb_post_boot_registers);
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
            a, static_cast<u8>(f & flag_register_mask), b, c, d, e, h, l, sp, pc, ime, halted, stopped, total_cycles,
        };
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
    // The 8-bit registers as one value, for the power-up tables below.
    struct r8_values {
        u8 a, f, b, c, d, e, h, l;
    };
    void load_registers(const r8_values& values) noexcept {
        a = values.a;
        f = values.f;
        b = values.b;
        c = values.c;
        d = values.d;
        e = values.e;
        h = values.h;
        l = values.l;
    }
    // Register values the boot ROMs leave behind (Pan Docs, "Power Up
    // Sequence"). A = $01 identifies a DMG and A = $11 a CGB.
    static constexpr r8_values dmg_post_boot_registers{
        .a = 0x01, .f = 0xB0, .b = 0x00, .c = 0x13, .d = 0x00, .e = 0xD8, .h = 0x01, .l = 0x4D,
    };
    static constexpr u16 post_boot_sp = 0xFFFE;
    static constexpr r8_values cgb_post_boot_registers{
        .a = 0x11, .f = 0x80, .b = 0x00, .c = 0x00, .d = 0xFF, .e = 0x56, .h = 0x00, .l = 0x0D,
    };
    // CGB running a DMG cartridge; B is replaced by the title checksum.
    static constexpr r8_values cgb_compat_registers{
        .a = 0x11, .f = 0x80, .b = 0x00, .c = 0x00, .d = 0x00, .e = 0x08, .h = 0x00, .l = 0x7C,
    };
    static constexpr r8_values cgb_compat_logo_map_registers{
        .a = 0x11, .f = 0x80, .b = 0x00, .c = 0x00, .d = 0x00, .e = 0x08, .h = 0x99, .l = 0x1A,
    };
    static constexpr std::array<u8, 2> cgb_logo_map_title_checksums{0x43, 0x58};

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

    // Non-owning; never null. A pointer rather than a reference member so the
    // class stays assignable (Core Guidelines C.12); emulator_t owns both.
    memory_bus_t* bus_;
    [[nodiscard]] memory_bus_t& bus() const noexcept {
        return *bus_;
    }

    void retire_instruction() noexcept {
        ++instructions_retired_;
        if (ime_enable_delay != 0) {
            --ime_enable_delay;
            if (ime_enable_delay == 0) {
                ime = true;
            }
        }
    }

    [[nodiscard]] static constexpr bool is_cycle_visible_instruction(const u8 opcode) noexcept {
        if (opcode >= opcodes::ld_r_r_first && opcode <= opcodes::ld_r_r_last) {
            return opcode != opcodes::halt && (opcode_y(opcode) == r8_index::hl_indirect ||
                                               opcode_z(opcode) == r8_index::hl_indirect);
        }
        if (opcode >= opcodes::alu_a_r_first && opcode <= opcodes::alu_a_r_last) {
            return opcode_z(opcode) == r8_index::hl_indirect;
        }
        if (opcodes::in_r8_family(opcode, opcodes::ld_r_n8) || opcode == opcodes::inc_hl_ind ||
            opcode == opcodes::dec_hl_ind || opcode == opcodes::ld_hl_ind_n8 ||
            opcode == opcodes::ld_bc_ind_a || opcode == opcodes::ld_de_ind_a ||
            opcode == opcodes::ld_a_bc_ind || opcode == opcodes::ld_a_de_ind ||
            opcode == opcodes::ld_hli_a || opcode == opcodes::ld_hld_a ||
            opcode == opcodes::ld_a_hli || opcode == opcodes::ld_a_hld ||
            opcode == opcodes::ldh_a_a8 || opcode == opcodes::ldh_a8_a ||
            opcode == opcodes::ldh_a_c || opcode == opcodes::ldh_c_a ||
            opcode == opcodes::ld_a_a16 || opcode == opcodes::ld_a16_a ||
            opcode == opcodes::ld_a16_sp || opcode == opcodes::prefix_cb ||
            opcodes::in_r16_family(opcode, opcodes::ld_rr_n16) || is_alu_a_n8(opcode) ||
            is_control_flow_micro_opcode(opcode) || is_stack_micro_opcode(opcode) ||
            opcode == opcodes::stop || opcode == opcodes::add_sp_e8 ||
            opcode == opcodes::ld_hl_sp_e8) {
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
        return opcode_timings.at(opcode).machine_cycles;
    }

    // The duration of an instruction of the staged path. A conditional
    // instruction is one machine cycle shorter when its condition is false.
    [[nodiscard]] static constexpr cycles_t staged_machine_cycles(const u8 opcode,
                                                                  const bool taken) noexcept {
        const opcode_timing& timing = opcode_timings.at(opcode);
        if (!taken && timing.not_taken_machine_cycles != 0) {
            return timing.not_taken_machine_cycles;
        }
        return timing.machine_cycles;
    }

    [[nodiscard]] static constexpr bool is_control_flow_micro_opcode(const u8 opcode) noexcept {
        return is_jr(opcode) || is_jp_a16(opcode) || is_call(opcode) || is_ret(opcode) ||
               opcodes::in_r8_family(opcode, opcodes::rst);
    }

    [[nodiscard]] static constexpr bool is_stack_micro_opcode(const u8 opcode) noexcept {
        return opcodes::in_r16_family(opcode, opcodes::push_rr) ||
               opcodes::in_r16_family(opcode, opcodes::pop_rr);
    }

    // ADD/ADC/SUB/SBC/AND/XOR/OR/CP with an 8-bit immediate.
    [[nodiscard]] static constexpr bool is_alu_a_n8(const u8 opcode) noexcept {
        return opcode == opcodes::add_a_n8 || opcode == opcodes::adc_a_n8 ||
               opcode == opcodes::sub_n8 || opcode == opcodes::sbc_a_n8 ||
               opcode == opcodes::and_n8 || opcode == opcodes::xor_n8 ||
               opcode == opcodes::or_n8 || opcode == opcodes::cp_n8;
    }
    // JR e8 and JR cc,e8.
    [[nodiscard]] static constexpr bool is_jr(const u8 opcode) noexcept {
        return opcode == opcodes::jr_e8 || opcode == opcodes::jr_nz_e8 ||
               opcode == opcodes::jr_z_e8 || opcode == opcodes::jr_nc_e8 ||
               opcode == opcodes::jr_c_e8;
    }
    // JP a16 and JP cc,a16.
    [[nodiscard]] static constexpr bool is_jp_a16(const u8 opcode) noexcept {
        return opcode == opcodes::jp_a16 || opcode == opcodes::jp_nz_a16 ||
               opcode == opcodes::jp_z_a16 || opcode == opcodes::jp_nc_a16 ||
               opcode == opcodes::jp_c_a16;
    }
    // CALL a16 and CALL cc,a16.
    [[nodiscard]] static constexpr bool is_call(const u8 opcode) noexcept {
        return opcode == opcodes::call_a16 || opcode == opcodes::call_nz_a16 ||
               opcode == opcodes::call_z_a16 || opcode == opcodes::call_nc_a16 ||
               opcode == opcodes::call_c_a16;
    }
    // RET, RETI and RET cc.
    [[nodiscard]] static constexpr bool is_ret(const u8 opcode) noexcept {
        return opcode == opcodes::ret || opcode == opcodes::reti || opcode == opcodes::ret_nz ||
               opcode == opcodes::ret_z || opcode == opcodes::ret_nc || opcode == opcodes::ret_c;
    }

    [[nodiscard]] bool condition_for_opcode(const u8 opcode) const noexcept {
        switch (opcode) {
        case opcodes::jr_nz_e8:
        case opcodes::jp_nz_a16:
        case opcodes::call_nz_a16:
        case opcodes::ret_nz:
            return !get_flag<flag_bits::z>();
        case opcodes::jr_z_e8:
        case opcodes::jp_z_a16:
        case opcodes::call_z_a16:
        case opcodes::ret_z:
            return get_flag<flag_bits::z>();
        case opcodes::jr_nc_e8:
        case opcodes::jp_nc_a16:
        case opcodes::call_nc_a16:
        case opcodes::ret_nc:
            return !get_flag<flag_bits::c>();
        case opcodes::jr_c_e8:
        case opcodes::jp_c_a16:
        case opcodes::call_c_a16:
        case opcodes::ret_c:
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
        case r8_index::b:
            return b;
        case r8_index::c:
            return c;
        case r8_index::d:
            return d;
        case r8_index::e:
            return e;
        case r8_index::h:
            return h;
        case r8_index::l:
            return l;
        case r8_index::a:
            return a;
        default:
            return 0;
        }
    }

    void write_register_index(const unsigned index, const u8 value) noexcept {
        switch (index) {
        case r8_index::b:
            b = value;
            break;
        case r8_index::c:
            c = value;
            break;
        case r8_index::d:
            d = value;
            break;
        case r8_index::e:
            e = value;
            break;
        case r8_index::h:
            h = value;
            break;
        case r8_index::l:
            l = value;
            break;
        case r8_index::a:
            a = value;
            break;
        default:
            break;
        }
    }

    void apply_alu(const unsigned operation, const u8 value) noexcept {
        switch (operation) {
        case alu_op::add:
            add_to_a(value, false);
            break;
        case alu_op::adc:
            add_to_a(value, true);
            break;
        case alu_op::sub:
            subtract_from_a(value, false, true);
            break;
        case alu_op::sbc:
            subtract_from_a(value, true, true);
            break;
        case alu_op::and_:
            a = static_cast<u8>(a & value);
            set_flag<flag_bits::z>(a == 0);
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(true);
            set_flag<flag_bits::c>(false);
            break;
        case alu_op::xor_:
            a = static_cast<u8>(a ^ value);
            set_flag<flag_bits::z>(a == 0);
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(false);
            set_flag<flag_bits::c>(false);
            break;
        case alu_op::or_:
            a = static_cast<u8>(a | value);
            set_flag<flag_bits::z>(a == 0);
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(false);
            set_flag<flag_bits::c>(false);
            break;
        case alu_op::cp:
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
        set_flag<flag_bits::h>(half_carry(a, value, carry));
        set_flag<flag_bits::c>(carries_out_of_byte(result));
        a = output;
    }

    void subtract_from_a(const u8 value, const bool with_carry, const bool store) noexcept {
        const unsigned carry = with_carry ? static_cast<unsigned>(get_flag<flag_bits::c>()) : 0u;
        const unsigned lhs = a;
        const unsigned rhs = static_cast<unsigned>(value) + carry;
        const u8 output = static_cast<u8>(lhs - rhs);
        set_flag<flag_bits::z>(output == 0);
        set_flag<flag_bits::n>(true);
        set_flag<flag_bits::h>(half_borrow(a, value, carry));
        set_flag<flag_bits::c>(lhs < rhs);
        if (store) {
            a = output;
        }
    }

    void compare_a(const u8 value) noexcept {
        subtract_from_a(value, false, false);
    }

    void execute_micro_stage() noexcept {
        if (execute_cb_micro_stage()) {
            return;
        }
        if (execute_load_alu_micro_stage()) {
            return;
        }
        if (execute_immediate_micro_stage()) {
            return;
        }
        if (execute_address_micro_stage()) {
            return;
        }
        if (execute_stack_micro_stage()) {
            return;
        }
        (void)execute_control_flow_micro_stage();
    }

    [[nodiscard]] bool execute_cb_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        const auto immediate_address = static_cast<u16>(pc + (halt_bug ? 0 : 1));
        if (opcode == opcodes::prefix_cb) {
            if (micro_stage_ == 1) {
                micro_cb_opcode_ = bus().read(immediate_address);
                if (opcode_z(micro_cb_opcode_) == r8_index::hl_indirect) {
                    // The CB prefixed operations with a memory operand take
                    // one machine cycle more than the ones with a register
                    // operand.
                    cycles_until_next_op = cb_opcode_timings.at(micro_cb_opcode_).machine_cycles - 1;
                }
                ++micro_stage_;
                if (opcode_z(micro_cb_opcode_) != r8_index::hl_indirect) {
                    const unsigned target = opcode_z(micro_cb_opcode_);
                    micro_data_ = read_register_index(target);
                    apply_cb_to_value(micro_cb_opcode_);
                    if (opcode_x(micro_cb_opcode_) != cb_group::bit) {
                        write_register_index(target, micro_data_);
                    }
                    advance_pc<>(1);
                    micro_instruction_active_ = false;
                    cycles_until_next_op = 0;
                }
                return true;
            }
            if (micro_stage_ == 2) {
                micro_data_ = bus().read(read<r16::HL>());
                apply_cb_to_value(micro_cb_opcode_);
                if (opcode_x(micro_cb_opcode_) == cb_group::bit) {
                    advance_pc<>(1);
                    micro_instruction_active_ = false;
                    cycles_until_next_op = 0;
                } else {
                    ++micro_stage_;
                }
                return true;
            }
            bus().write(read<r16::HL>(), micro_data_);
            advance_pc<>(1);
            micro_instruction_active_ = false;
            return true;
        }

        return false;
    }

    [[nodiscard]] bool execute_load_alu_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        const auto immediate_address = static_cast<u16>(pc + (halt_bug ? 0 : 1));
        if (opcode >= opcodes::ld_r_r_first && opcode <= opcodes::ld_r_r_last) {
            const unsigned destination = opcode_y(opcode);
            const unsigned source = opcode_z(opcode);
            if (source == r8_index::hl_indirect) {
                write_register_index(destination, bus().read(read<r16::HL>()));
            } else {
                bus().write(read<r16::HL>(), read_register_index(source));
            }
            advance_pc<>();
            return true;
        }
        if (opcode >= opcodes::alu_a_r_first && opcode <= opcodes::alu_a_r_last) {
            apply_alu(opcode_y(opcode), bus().read(read<r16::HL>()));
            advance_pc<>();
            return true;
        }
        if (opcodes::in_r8_family(opcode, opcodes::ld_r_n8)) {
            if (micro_stage_ == 1) {
                micro_data_ = bus().read(immediate_address);
                if (opcode_y(opcode) == r8_index::hl_indirect) {
                    ++micro_stage_;
                    return true;
                }
                write_register_index(opcode_y(opcode), micro_data_);
            } else {
                bus().write(read<r16::HL>(), micro_data_);
            }
            advance_pc<u8_imm::IMM8>();
            return true;
        }
        if (opcode == opcodes::inc_hl_ind || opcode == opcodes::dec_hl_ind) {
            if (micro_stage_ == 1) {
                const u8 value = bus().read(read<r16::HL>());
                micro_data_ = static_cast<u8>(value + (opcode == opcodes::inc_hl_ind ? 1 : -1));
                set_flag<flag_bits::z>(micro_data_ == 0);
                set_flag<flag_bits::n>(opcode == opcodes::dec_hl_ind);
                set_flag<flag_bits::h>(opcode == opcodes::inc_hl_ind ? half_carry(value, 1u)
                                                                     : half_borrow(value, 1u));
                ++micro_stage_;
                return true;
            }
            bus().write(read<r16::HL>(), micro_data_);
            advance_pc<>();
            return true;
        }
        if (opcode == opcodes::ld_hl_ind_n8) {
            if (micro_stage_ == 1) {
                micro_data_ = bus().read(immediate_address);
                ++micro_stage_;
                return true;
            }
            bus().write(read<r16::HL>(), micro_data_);
            advance_pc<u8_imm::IMM8>();
            return true;
        }

        return false;
    }

    [[nodiscard]] bool execute_immediate_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        const auto immediate_address = static_cast<u16>(pc + (halt_bug ? 0 : 1));
        if (opcodes::in_r16_family(opcode, opcodes::ld_rr_n16)) {
            if (micro_stage_ == 1) {
                micro_data_ = bus().read(immediate_address);
                ++micro_stage_;
                return true;
            }
            const u16 value = make_u16(bus().read(static_cast<u16>(immediate_address + 1)), micro_data_);
            write_register_pair_index(opcode_p(opcode), value);
            advance_pc<u16_imm::IMM16>();
            return true;
        }

        if (is_alu_a_n8(opcode)) {
            apply_alu(opcode_y(opcode), bus().read(immediate_address));
            advance_pc<u8_imm::IMM8>();
            return true;
        }

        if (opcode == opcodes::stop) {
            if (micro_stage_ == 1) {
                (void)bus().read(immediate_address);
                enter_stop();
                advance_pc<>(1);
                ++micro_stage_;
            }
            return true;
        }

        if (opcode == opcodes::add_sp_e8 || opcode == opcodes::ld_hl_sp_e8) {
            if (micro_stage_ == 1) {
                micro_data_ = bus().read(immediate_address);
                ++micro_stage_;
                return true;
            }
            if (opcode == opcodes::add_sp_e8 && micro_stage_ == 2) {
                ++micro_stage_; // Internal add cycle for ADD SP,e8.
                return true;
            }
            const auto offset = static_cast<std::int8_t>(micro_data_);
            const u16 base = opcode == opcodes::add_sp_e8 ? sp : read<r16::SP>();
            const u8 low = static_cast<u8>(base);
            const u16 result = static_cast<u16>(static_cast<std::int32_t>(base) + offset);
            set_flag<flag_bits::z>(false);
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(half_carry(low, micro_data_));
            set_flag<flag_bits::c>(carries_out_of_byte(static_cast<unsigned>(low) + micro_data_));
            if (opcode == opcodes::add_sp_e8) {
                sp = result;
            } else {
                write<r16::HL>(result);
            }
            advance_pc<s8_imm::IMM8>();
            return true;
        }

        return false;
    }

    [[nodiscard]] bool execute_address_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        const auto immediate_address = static_cast<u16>(pc + (halt_bug ? 0 : 1));
        if (opcode == opcodes::ld_bc_ind_a || opcode == opcodes::ld_de_ind_a ||
            opcode == opcodes::ld_hli_a || opcode == opcodes::ld_hld_a ||
            opcode == opcodes::ld_a_bc_ind || opcode == opcodes::ld_a_de_ind ||
            opcode == opcodes::ld_a_hli || opcode == opcodes::ld_a_hld ||
            opcode == opcodes::ldh_c_a || opcode == opcodes::ldh_a_c) {
            u16 address{};
            if (opcode == opcodes::ld_bc_ind_a || opcode == opcodes::ld_a_bc_ind) {
                address = read<r16::BC>();
            } else if (opcode == opcodes::ld_de_ind_a || opcode == opcodes::ld_a_de_ind) {
                address = read<r16::DE>();
            } else if (opcode == opcodes::ldh_c_a || opcode == opcodes::ldh_a_c) {
                address = static_cast<u16>(memory_map::io_start + c);
            } else {
                address = read<r16::HL>();
            }
            if (opcode == opcodes::ld_bc_ind_a || opcode == opcodes::ld_de_ind_a ||
                opcode == opcodes::ld_hli_a || opcode == opcodes::ld_hld_a ||
                opcode == opcodes::ldh_c_a) {
                if (opcode == opcodes::ld_hli_a || opcode == opcodes::ld_hld_a) {
                    // The increment/decrement of HL shares the machine cycle
                    // with the memory access, which the DMG OAM corruption bug
                    // depends on.
                    bus().oam_bug_write(address, a);
                } else {
                    bus().write(address, a);
                }
            } else {
                if (opcode == opcodes::ld_a_hli || opcode == opcodes::ld_a_hld) {
                    // The increment/decrement of HL shares the machine cycle
                    // with the memory access, which the DMG OAM corruption bug
                    // depends on.
                    a = bus().oam_bug_read(address);
                } else {
                    a = bus().read(address);
                }
            }
            if (opcode == opcodes::ld_hli_a || opcode == opcodes::ld_a_hli) {
                write<r16::HL>(static_cast<u16>(address + 1));
            }
            if (opcode == opcodes::ld_hld_a || opcode == opcodes::ld_a_hld) {
                write<r16::HL>(static_cast<u16>(address - 1));
            }
            advance_pc<>();
            return true;
        }

        if (opcode == opcodes::ldh_a_a8 || opcode == opcodes::ldh_a8_a) {
            if (micro_stage_ == 1) {
                micro_data_ = bus().read(immediate_address);
                ++micro_stage_;
                return true;
            }
            micro_address_ = static_cast<u16>(memory_map::io_start + micro_data_);
            if (opcode == opcodes::ldh_a_a8) {
                a = bus().read(micro_address_);
            } else {
                bus().write(micro_address_, a);
            }
            advance_pc<u8_imm::IMM8>();
            return true;
        }

        if (opcode == opcodes::ld_a_a16 || opcode == opcodes::ld_a16_a || opcode == opcodes::ld_a16_sp) {
            if (micro_stage_ == 1) {
                micro_data_ = bus().read(immediate_address);
                ++micro_stage_;
                return true;
            }
            if (micro_stage_ == 2) {
                micro_address_ = make_u16(bus().read(static_cast<u16>(immediate_address + 1)), micro_data_);
                ++micro_stage_;
                return true;
            }
            if (opcode == opcodes::ld_a_a16) {
                a = bus().read(micro_address_);
            } else if (opcode == opcodes::ld_a16_a) {
                bus().write(micro_address_, a);
            } else if (micro_stage_ == 3) {
                bus().write(micro_address_, static_cast<u8>(sp));
                ++micro_stage_;
                return true;
            } else {
                bus().write(static_cast<u16>(micro_address_ + 1), high_byte(sp));
            }
            advance_pc<u16_imm::IMM16>();
            return true;
        }

        return false;
    }

    [[nodiscard]] bool execute_stack_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        if (opcodes::in_r16_family(opcode, opcodes::push_rr)) {
            if (micro_stage_ == 1) {
                // The implied decrement of the stack pointer drives the
                // address bus in the internal cycle of the instruction. The
                // DMG OAM corruption bug depends on that access.
                bus().oam_bug_idu(sp);
                ++micro_stage_; // Internal stack preparation cycle.
                return true;
            }
            u16 value{};
            switch (opcode_p(opcode)) {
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
                bus().oam_bug_write(sp, high_byte(value));
                ++micro_stage_;
            } else {
                bus().write(sp, static_cast<u8>(value));
                advance_pc<>();
            }
            return true;
        }

        if (opcodes::in_r16_family(opcode, opcodes::pop_rr)) {
            if (micro_stage_ == 1) {
                // The read shares its machine cycle with the increment of the
                // stack pointer. The DMG OAM corruption bug depends on that
                // access.
                micro_data_ = bus().oam_bug_read(sp);
                ++micro_stage_;
                return true;
            }
            const u16 value = make_u16(bus().read(static_cast<u16>(sp + 1)), micro_data_);
            sp = static_cast<u16>(sp + 2);
            switch (opcode_p(opcode)) {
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

        if (is_ret(opcode)) {
            const bool conditional = opcode != opcodes::ret && opcode != opcodes::reti;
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
                micro_data_ = bus().oam_bug_read(sp);
                ++micro_stage_;
                return true;
            }
            if (micro_stage_ == first_read_stage + 1) {
                micro_address_ = make_u16(bus().read(static_cast<u16>(sp + 1)), micro_data_);
                ++micro_stage_;
                return true;
            }
            ++sp;
            ++sp;
            pc = micro_address_;
            if (opcode == opcodes::reti) {
                ime = true;
            }
            return true;
        }

        return false;
    }

    [[nodiscard]] bool execute_control_flow_micro_stage() noexcept {
        const u8 opcode = micro_opcode_;
        const auto immediate_address = static_cast<u16>(pc + (halt_bug ? 0 : 1));
        if (is_call(opcode)) {
            const bool conditional = opcode != opcodes::call_a16;
            const bool take = !conditional || condition_for_opcode(opcode);
            if (micro_stage_ == 1) {
                micro_data_ = bus().read(immediate_address);
                ++micro_stage_;
                return true;
            }
            if (micro_stage_ == 2) {
                micro_address_ = make_u16(bus().read(static_cast<u16>(immediate_address + 1)), micro_data_);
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
                bus().oam_bug_idu(sp);
                ++micro_stage_; // Internal call cycle.
                return true;
            }
            const u16 return_address = static_cast<u16>(pc + (halt_bug ? 2 : 3));
            --sp;
            if (micro_stage_ == 4) {
                // The write shares its machine cycle with the second
                // decrement of the stack pointer.
                bus().oam_bug_write(sp, high_byte(return_address));
                ++micro_stage_;
            } else {
                bus().write(sp, static_cast<u8>(return_address));
                advance_pc<u16_imm::IMM16>();
                pc = micro_address_;
            }
            return true;
        }

        if (is_jp_a16(opcode)) {
            const bool take = opcode == opcodes::jp_a16 || condition_for_opcode(opcode);
            if (micro_stage_ == 1) {
                micro_data_ = bus().read(immediate_address);
                ++micro_stage_;
                return true;
            }
            if (micro_stage_ == 2) {
                micro_address_ = make_u16(bus().read(static_cast<u16>(immediate_address + 1)), micro_data_);
                if (!take) {
                    advance_pc<u16_imm::IMM16>();
                } else {
                    ++micro_stage_;
                }
                return true;
            }
            advance_pc<u16_imm::IMM16>();
            pc = micro_address_;
            return true;
        }

        if (is_jr(opcode)) {
            const bool take = opcode == opcodes::jr_e8 || condition_for_opcode(opcode);
            if (micro_stage_ == 1) {
                micro_data_ = bus().read(immediate_address);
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

        if (opcodes::in_r8_family(opcode, opcodes::rst)) {
            if (micro_stage_ == 1) {
                // The implied decrement of the stack pointer drives the
                // address bus in the internal cycle of the instruction. The
                // DMG OAM corruption bug depends on that access.
                bus().oam_bug_idu(sp);
                ++micro_stage_; // Internal stack preparation cycle.
                return true;
            }
            const u16 return_address = static_cast<u16>(pc + 1);
            --sp;
            if (micro_stage_ == 2) {
                // The write shares its machine cycle with the second
                // decrement of the stack pointer.
                bus().oam_bug_write(sp, high_byte(return_address));
                ++micro_stage_;
            } else {
                bus().write(sp, static_cast<u8>(return_address));
                pc = static_cast<u16>(opcode & opcodes::rst_vector_mask);
            }
            return true;
        }
        return false;
    }

    void apply_cb_to_value(const u8 opcode) noexcept {
        const unsigned group = opcode_x(opcode);
        const unsigned operation = opcode_y(opcode);
        if (group == 1) {
            set_flag<flag_bits::z>((micro_data_ & (1u << operation)) == 0);
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(true);
            return;
        }
        if (group == 2) {
            micro_data_ = static_cast<u8>(micro_data_ & ~(1u << operation));
            return;
        }
        if (group == 3) {
            micro_data_ = static_cast<u8>(micro_data_ | (1u << operation));
            return;
        }
        const bool carry_in = get_flag<flag_bits::c>();
        bool carry_out{};
        switch (operation) {
        case cb_shift::rlc:
            carry_out = (micro_data_ & byte_msb) != 0;
            micro_data_ = static_cast<u8>((unsigned{micro_data_} << 1u) | (carry_out ? 1u : 0u));
            break;
        case cb_shift::rrc:
            carry_out = (micro_data_ & 0x01u) != 0;
            micro_data_ = static_cast<u8>((unsigned{micro_data_} >> 1u) | (carry_out ? byte_msb : 0u));
            break;
        case cb_shift::rl:
            carry_out = (micro_data_ & byte_msb) != 0;
            micro_data_ = static_cast<u8>((unsigned{micro_data_} << 1u) | (carry_in ? 1u : 0u));
            break;
        case cb_shift::rr:
            carry_out = (micro_data_ & 0x01u) != 0;
            micro_data_ = static_cast<u8>((unsigned{micro_data_} >> 1u) | (carry_in ? byte_msb : 0u));
            break;
        case cb_shift::sla:
            carry_out = (micro_data_ & byte_msb) != 0;
            micro_data_ = static_cast<u8>(unsigned{micro_data_} << 1u);
            break;
        case cb_shift::sra:
            carry_out = (micro_data_ & 0x01u) != 0;
            micro_data_ = static_cast<u8>((unsigned{micro_data_} >> 1u) | (micro_data_ & byte_msb));
            break;
        case cb_shift::swap:
            micro_data_ = static_cast<u8>((unsigned{micro_data_} << 4u) | (unsigned{micro_data_} >> 4u));
            break;
        case cb_shift::srl:
            carry_out = (micro_data_ & 0x01u) != 0;
            micro_data_ = static_cast<u8>(unsigned{micro_data_} >> 1u);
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
        u8 mask = irq::vblank;
        u16 vector = irq::vblank_vector;
        while ((pending & mask) == 0) {
            mask = static_cast<u8>(mask << 1u);
            vector += irq::vector_spacing;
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
                << static_cast<unsigned>(make_u16(a, f)) << ", BC=0x"
                << std::setw(4) << static_cast<unsigned>(make_u16(b, c))
                << ", DE=0x" << std::setw(4)
                << static_cast<unsigned>(make_u16(d, e)) << ", HL=0x"
                << std::setw(4) << static_cast<unsigned>(make_u16(h, l))
                << ", SP=0x" << std::setw(4) << static_cast<unsigned>(sp) << ')';
        throw std::runtime_error(message.str());
    }

    enum class flag_bits : u8 {
        z = 0b1000'0000,
        n = 0b0100'0000,
        h = 0b0010'0000,
        c = 0b0001'0000,
    };
    // The bits of F that hold flags; the low nibble always reads as zero.
    static constexpr unsigned flag_register_mask = cpu_flag::z | cpu_flag::n | cpu_flag::h | cpu_flag::c;

    // H flag of an 8-bit addition: carry out of bit 3.
    [[nodiscard]] static constexpr bool half_carry(const unsigned lhs, const unsigned rhs,
                                                   const unsigned carry = 0) noexcept {
        return low_nibble(lhs) + low_nibble(rhs) + carry > nibble_mask;
    }
    // H flag of an 8-bit subtraction: borrow from bit 4.
    [[nodiscard]] static constexpr bool half_borrow(const unsigned lhs, const unsigned rhs,
                                                    const unsigned borrow = 0) noexcept {
        return low_nibble(lhs) < low_nibble(rhs) + borrow;
    }
    // C flag of an 8-bit addition: the sum does not fit in a byte.
    [[nodiscard]] static constexpr bool carries_out_of_byte(const unsigned sum) noexcept {
        return sum > std::numeric_limits<u8>::max();
    }

    template <flag_bits flag> void set_flag(const bool value) noexcept {
        const u8 mask = std::to_underlying(flag);
        f = static_cast<u8>((unsigned{f} & ~unsigned{mask}) | (value ? unsigned{mask} : 0u));
    }
    template <flag_bits flag> [[nodiscard]] bool get_flag() const noexcept {
        return (f & std::to_underlying(flag)) != 0;
    }

    template <r16 R> [[nodiscard]] u16 read() const noexcept {
        if constexpr (R == r16::AF) {
            return make_u16(a, f);
        } else if constexpr (R == r16::BC) {
            return make_u16(b, c);
        } else if constexpr (R == r16::DE) {
            return make_u16(d, e);
        } else if constexpr (R == r16::HL) {
            return make_u16(h, l);
        } else if constexpr (R == r16::SP) {
            return sp;
        } else {
            static_assert(dependent_false_v<R>);
            return 0;
        }
    }

    template <r16 R> void write(const u16 value) noexcept {
        if constexpr (R == r16::AF) {
            a = high_byte(value);
            f = static_cast<u8>(value & flag_register_mask);
        } else if constexpr (R == r16::BC) {
            b = high_byte(value);
            c = static_cast<u8>(value);
        } else if constexpr (R == r16::DE) {
            d = high_byte(value);
            e = static_cast<u8>(value);
        } else if constexpr (R == r16::HL) {
            h = high_byte(value);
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
        if (bus().speed_switch_armed()) {
            bus().perform_speed_switch();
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
        if (opcode >= opcodes::ld_r_r_first && opcode <= opcodes::ld_r_r_last && opcode != opcodes::halt) { // LD r,r
            write_register_index(opcode_y(opcode), read_register_index(opcode_z(opcode)));
            advance_pc<>();
            return;
        }
        if (opcode >= opcodes::alu_a_r_first && opcode <= opcodes::alu_a_r_last) { // ADD/ADC/SUB/SBC/AND/XOR/OR/CP A,r
            apply_alu(opcode_y(opcode), read_register_index(opcode_z(opcode)));
            advance_pc<>();
            return;
        }
        if (opcodes::in_r8_family(opcode, opcodes::inc_r) || opcodes::in_r8_family(opcode, opcodes::dec_r)) {
            const unsigned target = opcode_y(opcode);
            const bool increment = (opcode & 1u) == 0;
            const u8 value = read_register_index(target);
            const u8 result = static_cast<u8>(increment ? value + 1 : value - 1);
            set_flag<flag_bits::z>(result == 0);
            set_flag<flag_bits::n>(!increment);
            set_flag<flag_bits::h>(increment ? half_carry(value, 1u) : half_borrow(value, 1u));
            write_register_index(target, result);
            advance_pc<>();
            return;
        }
        switch (opcode) {
        case opcodes::nop:
            advance_pc<>();
            break;
        case opcodes::inc_bc:
        case opcodes::inc_de:
        case opcodes::inc_hl:
        case opcodes::inc_sp:
        case opcodes::dec_bc:
        case opcodes::dec_de:
        case opcodes::dec_hl:
        case opcodes::dec_sp: {
            const unsigned pair = opcode_p(opcode);
            const u16 before = read_register_pair_index(pair);
            write_register_pair_index(
                pair, static_cast<u16>(opcode_q(opcode) == 0 ? before + 1 : before - 1));
            // The 16-bit increment/decrement unit of the CPU drives the
            // address bus during the second machine cycle of the instruction,
            // even though the instruction performs no memory access of its
            // own. The DMG OAM corruption bug depends on that access.
            pending_idu_access_ = before;
            advance_pc<>();
            break;
        }
        case opcodes::add_hl_bc:
        case opcodes::add_hl_de:
        case opcodes::add_hl_hl:
        case opcodes::add_hl_sp: {
            // H is the carry out of bit 11.
            constexpr unsigned low_12_bits = 0x0FFFu;
            const u16 lhs = read<r16::HL>();
            const u16 rhs = read_register_pair_index(opcode_p(opcode));
            const std::uint32_t result =
                static_cast<std::uint32_t>(lhs) + static_cast<std::uint32_t>(rhs);
            // Z is unaffected.
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(((lhs & low_12_bits) + (rhs & low_12_bits)) > low_12_bits);
            set_flag<flag_bits::c>(result > std::numeric_limits<u16>::max());
            write<r16::HL>(static_cast<u16>(result));
            advance_pc<>();
            break;
        }
        case opcodes::rlca:
            rotate_accumulator(false, true);
            break;
        case opcodes::rrca:
            rotate_accumulator(false, false);
            break;
        case opcodes::rla:
            rotate_accumulator(true, true);
            break;
        case opcodes::rra:
            rotate_accumulator(true, false);
            break;
        case opcodes::daa:
            decimal_adjust_accumulator();
            break;
        case opcodes::cpl:
            a = static_cast<u8>(~a);
            set_flag<flag_bits::n>(true);
            set_flag<flag_bits::h>(true);
            advance_pc<>();
            break;
        case opcodes::scf:
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(false);
            set_flag<flag_bits::c>(true);
            advance_pc<>();
            break;
        case opcodes::ccf:
            set_flag<flag_bits::n>(false);
            set_flag<flag_bits::h>(false);
            set_flag<flag_bits::c>(!get_flag<flag_bits::c>());
            advance_pc<>();
            break;
        case opcodes::halt:
            halt();
            break;
        case opcodes::jp_hl: {
            const u16 target = read<r16::HL>();
            advance_pc<>();
            pc = target;
            break;
        }
        case opcodes::di:
            ime = false;
            ime_enable_delay = 0;
            advance_pc<>();
            break;
        case opcodes::ld_sp_hl:
            sp = read<r16::HL>();
            advance_pc<>();
            break;
        case opcodes::ei:
            // IME becomes enabled after the instruction following EI.
            // Do not postpone an already pending EI when EI instructions are
            // consecutive: the first EI takes effect after the second
            // instruction.
            if (!ime && ime_enable_delay == 0) {
                ime_enable_delay = 2;
            }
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
        const bool outgoing = left ? (value & byte_msb) != 0 : (value & 1u) != 0;
        const u8 incoming =
            static_cast<u8>(through_carry ? get_flag<flag_bits::c>() : outgoing);
        a = left ? static_cast<u8>((unsigned{value} << 1u) | incoming)
                 : static_cast<u8>((unsigned{value} >> 1u) | (incoming != 0 ? byte_msb : 0u));
        // Unlike the CB prefixed rotates, the accumulator rotates always
        // clear Z.
        set_flag<flag_bits::z>(false);
        set_flag<flag_bits::n>(false);
        set_flag<flag_bits::h>(false);
        set_flag<flag_bits::c>(outgoing);
        advance_pc<>();
    }

    void decimal_adjust_accumulator() noexcept {
        // A BCD digit above 9, or a carry out of it, is corrected by adding
        // (or subtracting) 6 to that digit.
        constexpr unsigned low_digit_adjust = 0x06u;
        constexpr unsigned high_digit_adjust = 0x60u;
        constexpr unsigned max_bcd_digit = 0x09u;
        constexpr unsigned max_bcd_byte = 0x99u;
        u8 value = a;
        unsigned adjustment = 0;

        if (get_flag<flag_bits::n>()) {
            // Previous operation was subtraction.
            if (get_flag<flag_bits::h>()) {
                adjustment |= low_digit_adjust;
            }

            if (get_flag<flag_bits::c>()) {
                adjustment |= high_digit_adjust;
            }

            value = static_cast<u8>(value - adjustment);
        } else {
            // Previous operation was addition.
            if (get_flag<flag_bits::h>() || low_nibble(value) > max_bcd_digit) {
                adjustment |= low_digit_adjust;
            }

            if (get_flag<flag_bits::c>() || value > max_bcd_byte) {
                adjustment |= high_digit_adjust;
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
        const bool pending = (bus().interrupt_flags() & bus().interrupt_enable()) != 0;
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
