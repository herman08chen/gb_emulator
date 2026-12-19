// Consolidated test suites. Pass one suite name to run a group in isolation.
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <print>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "../implementation/cpu.h"
#include "../implementation/emulator.h"
#include "../implementation/hardware.h"

namespace cpu {
namespace {
using gb::cpu_t;
using gb::memory_bus_t;
namespace io = gb::io;
namespace flag = gb::cpu_flag;
namespace op = gb::opcodes;

// Test programs start at the cartridge entry point, where the CPU starts
// after the boot ROM.
constexpr std::uint16_t program_start = gb::cart_header::entry_point;

// Opcodes the test programs use that gb::opcodes does not name (Pan Docs
// opcode table).
constexpr std::uint8_t ld_bc_n16 = op::ld_rr_n16; // LD BC,n16
constexpr std::uint8_t ld_de_n16 = 0x11;          // LD DE,n16
constexpr std::uint8_t ld_hl_n16 = 0x21;          // LD HL,n16
constexpr std::uint8_t ld_sp_n16 = 0x31;          // LD SP,n16
constexpr std::uint8_t inc_a = 0x3C;              // INC A
constexpr std::uint8_t ld_a_hl_ind = 0x7E;        // LD A,(HL)
constexpr std::uint8_t xor_a = 0xAF;              // XOR A
constexpr std::uint8_t push_bc = op::push_rr;     // PUSH BC
constexpr std::uint8_t pop_bc = op::pop_rr;       // POP BC
constexpr std::uint8_t illegal_d3 = 0xD3;         // one of the unused opcodes that lock the CPU
// CB-prefixed operations.
constexpr std::uint8_t cb_rlc_hl_ind = 0x06;  // RLC (HL)
constexpr std::uint8_t cb_bit0_hl_ind = 0x46; // BIT 0,(HL)

// Writes `program` to the bus from `start` on.
void load_program(memory_bus_t& bus, const std::span<const std::uint8_t> program,
                  std::uint16_t start = program_start) {
    for (const auto byte : program) {
        bus.write(start++, byte);
    }
}

void finish_instruction(cpu_t& cpu) {
    cpu.step();
    while (cpu.remaining_cycles() != 0) {
        cpu.step();
    }
}

unsigned execute_instruction(cpu_t& cpu) {
    unsigned cycles = 0;
    cpu.step();
    ++cycles;
    while (cpu.remaining_cycles() != 0) {
        cpu.step();
        ++cycles;
    }
    return cycles;
}

cpu_t::state run(memory_bus_t& bus, const std::initializer_list<std::uint8_t> bytes,
                 const unsigned instruction_count) {
    load_program(bus, std::span<const std::uint8_t>(bytes.begin(), bytes.size()));
    cpu_t cpu(bus);
    for (unsigned instruction = 0; instruction < instruction_count; ++instruction) {
        finish_instruction(cpu);
    }
    return cpu.snapshot();
}

void test_reset_states() {
    memory_bus_t bus;
    cpu_t cpu(bus);
    auto state = cpu.snapshot();
    assert(state.a == 0x01 && state.f == 0xB0);
    assert(state.c == 0x13 && state.e == 0xD8);
    assert(state.sp == 0xFFFE && state.pc == 0x0100);
    assert(!state.ime && !state.halted && state.cycles == 0);
    assert(!state.stopped);

    cpu.reset(cpu_t::reset_mode::boot_rom);
    state = cpu.snapshot();
    assert(state.a == 0 && state.f == 0 && state.pc == 0 && state.sp == 0);
}

void test_stop_wake() {
    memory_bus_t bus;
    constexpr std::array<std::uint8_t, 2> program{op::stop, 0x00}; // STOP and its padding byte
    load_program(bus, program);
    bus.write(io::p1, gb::joyp::select_dpad); // select the action buttons (active low)
    cpu_t cpu(bus);
    finish_instruction(cpu);
    const auto stopped = cpu.snapshot();
    assert(stopped.stopped);
    bus.set_button(memory_bus_t::button::a, true);
    cpu.step();
    assert(!cpu.snapshot().stopped);
}

void test_loads_and_arithmetic() {
    memory_bus_t bus;
    const auto state = run(bus, {0x3E, 0x0F, 0x06, 0x01, 0x80}, 3);
    assert(state.a == 0x10);
    assert((static_cast<unsigned>(state.f) & flag::h) != 0);
    assert((static_cast<unsigned>(state.f) & flag::z) == 0);
}

void test_add_adc_operand_timing() {
    constexpr std::uint8_t add_a_hl_ind = 0x86; // ADD A,(HL)
    constexpr std::uint8_t adc_a_hl_ind = 0x8E; // ADC A,(HL)
    for (const std::uint8_t opcode : {add_a_hl_ind, adc_a_hl_ind}) {
        memory_bus_t bus;
        const std::array<std::uint8_t, 4> program{ld_hl_n16, 0x00, 0xC0, opcode}; // LD HL,$C000
        load_program(bus, program);
        bus.write(gb::memory_map::wram_start, 0x01);
        cpu_t cpu(bus);
        finish_instruction(cpu);
        assert(execute_instruction(cpu) == 2);
    }

    for (const std::uint8_t opcode : {op::add_a_n8, op::adc_a_n8}) {
        memory_bus_t bus;
        const std::array<std::uint8_t, 2> program{opcode, 0x01};
        load_program(bus, program);
        cpu_t cpu(bus);
        assert(execute_instruction(cpu) == 2);
    }
}

void test_memory_and_cb_operations() {
    // LD HL,$C000; LD (HL),$01; RLC (HL). The stale byte is overwritten
    // before the rotate, so the result depends only on the program.
    constexpr std::uint8_t stale_byte = 0x80;
    memory_bus_t bus;
    bus.write(gb::memory_map::wram_start, stale_byte);
    const auto state = run(bus, {0x21, 0x00, 0xC0, 0x36, 0x01, 0xCB, 0x06}, 3);
    assert(bus.read(0xC000) == 0x02);
    assert(state.pc == 0x0107);
}

void test_cycle_visible_memory_transactions() {
    constexpr std::uint16_t data = gb::memory_map::wram_start;
    constexpr std::uint8_t initial = 0x5A;
    constexpr std::uint8_t stored = 0xA5;
    constexpr std::array<std::uint8_t, 10> program{
        ld_hl_n16,       0x00, 0xC0,     // LD HL,$C000
        op::ld_hl_ind_n8, stored,         // LD (HL),$A5
        ld_a_hl_ind,                      // LD A,(HL)
        op::prefix_cb,   cb_bit0_hl_ind, // BIT 0,(HL)
        op::prefix_cb,   cb_rlc_hl_ind,  // RLC (HL)
    };
    memory_bus_t bus;
    load_program(bus, program);
    bus.write(data, initial);
    cpu_t cpu(bus);
    finish_instruction(cpu);

    cpu.step(); // opcode fetch
    assert(bus.read(data) == initial);
    cpu.step(); // immediate operand fetch
    assert(bus.read(data) == initial);
    cpu.step(); // memory write
    assert(bus.read(data) == stored);

    cpu.step(); // opcode fetch for LD A,(HL)
    assert(cpu.snapshot().a == 0x01);
    cpu.step(); // memory read
    assert(cpu.snapshot().a == stored);

    cpu.step(); // CB prefix fetch
    cpu.step(); // BIT opcode fetch
    assert((cpu.snapshot().f & flag::z) == flag::z);
    cpu.step(); // memory read and flags
    assert((cpu.snapshot().f & flag::z) == 0);

    cpu.step(); // CB prefix fetch
    cpu.step(); // RLC opcode fetch
    assert(bus.read(data) == stored);
    cpu.step(); // memory read
    assert(bus.read(data) == stored);
    cpu.step(); // memory write
    assert(bus.read(data) == 0x4B); // $A5 rotated left
}

void test_immediate_fetch_machine_cycles() {
    constexpr std::array<std::uint8_t, 5> program{
        ld_bc_n16,    0x34, 0x12, // LD BC,$1234
        op::add_a_n8, 0x01,       // ADD A,$01
    };
    memory_bus_t bus;
    load_program(bus, program);
    cpu_t cpu(bus);

    cpu.step();
    assert(cpu.snapshot().b == 0x00 && cpu.snapshot().c == 0x13);
    cpu.step();
    assert(cpu.snapshot().b == 0x00 && cpu.snapshot().c == 0x13);
    cpu.step();
    assert(cpu.snapshot().b == 0x12 && cpu.snapshot().c == 0x34);

    cpu.step();
    assert(cpu.snapshot().a == 0x01);
    cpu.step();
    assert(cpu.snapshot().a == 0x02);
}

void test_cycle_visible_stack_transactions() {
    constexpr std::array<std::uint8_t, 8> program{
        ld_sp_n16, 0x00, 0xC1, // LD SP,$C100
        ld_bc_n16, 0x34, 0x12, // LD BC,$1234
        push_bc,               // PUSH BC
        pop_bc,                // POP BC
    };
    memory_bus_t bus;
    load_program(bus, program);
    cpu_t cpu(bus);
    finish_instruction(cpu);
    finish_instruction(cpu);

    cpu.step(); // PUSH opcode fetch
    cpu.step(); // internal cycle
    assert(bus.read(0xC0FF) == 0);
    cpu.step(); // high byte write
    assert(bus.read(0xC0FF) == 0x12 && bus.read(0xC0FE) == 0);
    cpu.step(); // low byte write
    assert(bus.read(0xC0FE) == 0x34);
    assert(cpu.snapshot().sp == 0xC0FE);

    finish_instruction(cpu);
    assert(cpu.snapshot().b == 0x12 && cpu.snapshot().c == 0x34);
    assert(cpu.snapshot().sp == 0xC100);
}

void test_cycle_visible_instruction_durations() {
    const auto cycles_for = [](const std::uint8_t opcode, const std::uint8_t operand = 0) {
        memory_bus_t bus;
        const std::array<std::uint8_t, 2> program{opcode, operand};
        load_program(bus, program);
        cpu_t cpu(bus);
        return execute_instruction(cpu);
    };
    assert(cycles_for(0xF8) == 3); // LD HL,SP+e8
    assert(cycles_for(0xE8) == 4); // ADD SP,e8
    assert(cycles_for(0x10) == 2); // STOP and padding byte
    assert(cycles_for(0xC5) == 4); // PUSH BC
    assert(cycles_for(0xC1) == 3); // POP BC
    assert(cycles_for(0xCD) == 6); // CALL a16
    assert(cycles_for(0xC4) == 3); // CALL NZ,a16; reset Z flag is set
}

void test_branches_and_stack() {
    // LD SP,$C100; CALL $0110; and a RET at $0110 back to the instruction
    // after the CALL.
    constexpr std::uint16_t stack_top = 0xC100;
    constexpr std::uint16_t subroutine = 0x0110;
    constexpr std::array<std::uint8_t, 6> program{
        ld_sp_n16,   0x00, 0xC1, // LD SP,$C100
        op::call_a16, 0x10, 0x01, // CALL $0110
    };
    constexpr std::array<std::uint8_t, 1> subroutine_code{op::ret};
    memory_bus_t bus;
    load_program(bus, program);
    load_program(bus, subroutine_code, subroutine);
    cpu_t cpu(bus);
    finish_instruction(cpu);
    finish_instruction(cpu);
    finish_instruction(cpu);
    assert(cpu.snapshot().sp == stack_top);
    constexpr auto after_call = static_cast<std::uint16_t>(program_start + program.size());
    assert(cpu.snapshot().pc == after_call);
}

void test_decimal_and_flag_operations() {
    memory_bus_t bus;
    const auto state = run(bus, {0x3E, 0x09, 0xC6, 0x01, 0x27, 0x37, 0x3F}, 5);
    assert(state.a == 0x10);
    assert((static_cast<unsigned>(state.f) & 0x10u) == 0);
    assert((static_cast<unsigned>(state.f) & 0x40u) == 0 &&
           (static_cast<unsigned>(state.f) & 0x20u) == 0);
}

void test_ei_delay_and_halt() {
    constexpr std::array<std::uint8_t, 2> program{op::ei, op::nop};
    memory_bus_t bus;
    load_program(bus, program);
    cpu_t cpu(bus);
    finish_instruction(cpu);
    assert(!cpu.snapshot().ime);
    finish_instruction(cpu);
    assert(cpu.snapshot().ime);

    bus.write(static_cast<std::uint16_t>(program_start + program.size()), op::halt);
    finish_instruction(cpu);
    assert(cpu.snapshot().halted);
}

// HALT ends only when an *enabled* interrupt is requested (IE & IF != 0),
// whatever IME is (Pan Docs "HALT"). A request whose IE bit is clear must not
// wake the CPU: Mooneye madness/mgb_oam_dma_halt_sprites halts with IE = 0
// while VBlank requests keep arriving, and relies on staying halted.
void test_halt_wakes_only_on_enabled_interrupt() {
    constexpr std::array<std::uint8_t, 3> program{op::di, op::halt, inc_a};
    constexpr std::uint16_t after_halt = program_start + 2; // DI and HALT are one byte each
    constexpr std::uint16_t after_inc = after_halt + 1;
    // Machine cycles the halted CPU is given to (wrongly) wake up, and the
    // limit for waking and executing the INC A.
    constexpr int halted_steps = 16;
    constexpr int wake_step_limit = 8;
    memory_bus_t bus;
    load_program(bus, program);
    bus.write(io::ie, 0x00); // IE = 0
    cpu_t cpu(bus);
    finish_instruction(cpu); // DI
    finish_instruction(cpu); // HALT (nothing pending: no HALT bug)
    assert(cpu.snapshot().halted);

    bus.request_interrupt(gb::irq::vblank); // VBlank requested, but not enabled
    for (int i = 0; i < halted_steps; ++i) {
        cpu.step();
    }
    assert(cpu.snapshot().halted);
    assert(cpu.snapshot().pc == after_halt);

    bus.write(io::ie, gb::irq::vblank); // enable it: IE & IF != 0 -> wake, IME = 0 -> no dispatch
    const auto a_before = cpu.snapshot().a;
    for (int i = 0; i < wake_step_limit && cpu.snapshot().pc != after_inc; ++i) {
        cpu.step();
    }
    assert(!cpu.snapshot().halted);
    assert(cpu.snapshot().pc == after_inc);
    assert(cpu.snapshot().a == static_cast<std::uint8_t>(a_before + 1));
    assert((bus.interrupt_flags() & gb::irq::vblank) != 0); // not serviced
}

void test_invalid_opcode_diagnostic() {
    memory_bus_t bus;
    bus.write(program_start, illegal_d3);
    cpu_t cpu(bus);
    bool reported = false;
    try {
        cpu.step();
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        reported =
            message.contains("0xD3") && message.contains("0x0100") && message.contains("AF=0x01B0");
    }
    assert(reported);
}
} // namespace


// The hardware timing of every opcode.
//
// The number of machine cycles comes from the opcode timing table of the
// "Game Boy Instruction Set" (gbz80(7)), the table that the Pandocs and the
// gbdev optables reproduce. The machine cycle of every bus access comes from
// Blargg's `mem_timing` test ROM, which measures the access cycles on real
// DMG hardware, and from SameBoy's `Core/sm83_cpu.c`, whose CPU performs one
// bus access per machine cycle.
//
// The machine cycle is counted from the opcode fetch, which is the first
// machine cycle of the instruction. The access masks hold the machine cycles
// of the accesses that the instruction performs outside its own instruction
// stream: the data access of a load or a store, the read and the write of a
// read-modify-write instruction and the stack accesses of a push, a pop, a
// call and a return. Bit N of a mask stands for the machine cycle N+1. The
// accesses of a conditional instruction describe the form in which its
// condition holds; the other form performs no access at all.
struct opcode_timing {
    std::uint8_t opcode;
    std::uint8_t machine_cycles;
    std::uint8_t not_taken_machine_cycles;
    std::uint8_t read_mask;
    std::uint8_t write_mask;
};

constexpr auto opcode_timings = std::to_array<opcode_timing>({
    {0, 1, 1, 0, 0},
    {1, 3, 3, 0, 0},
    {2, 2, 2, 0, 2},
    {3, 2, 2, 0, 0},
    {4, 1, 1, 0, 0},
    {5, 1, 1, 0, 0},
    {6, 2, 2, 0, 0},
    {7, 1, 1, 0, 0},
    {8, 5, 5, 0, 24},
    {9, 2, 2, 0, 0},
    {10, 2, 2, 2, 0},
    {11, 2, 2, 0, 0},
    {12, 1, 1, 0, 0},
    {13, 1, 1, 0, 0},
    {14, 2, 2, 0, 0},
    {15, 1, 1, 0, 0},
    {16, 2, 2, 0, 0},
    {17, 3, 3, 0, 0},
    {18, 2, 2, 0, 2},
    {19, 2, 2, 0, 0},
    {20, 1, 1, 0, 0},
    {21, 1, 1, 0, 0},
    {22, 2, 2, 0, 0},
    {23, 1, 1, 0, 0},
    {24, 3, 3, 0, 0},
    {25, 2, 2, 0, 0},
    {26, 2, 2, 2, 0},
    {27, 2, 2, 0, 0},
    {28, 1, 1, 0, 0},
    {29, 1, 1, 0, 0},
    {30, 2, 2, 0, 0},
    {31, 1, 1, 0, 0},
    {32, 3, 2, 0, 0},
    {33, 3, 3, 0, 0},
    {34, 2, 2, 0, 2},
    {35, 2, 2, 0, 0},
    {36, 1, 1, 0, 0},
    {37, 1, 1, 0, 0},
    {38, 2, 2, 0, 0},
    {39, 1, 1, 0, 0},
    {40, 3, 2, 0, 0},
    {41, 2, 2, 0, 0},
    {42, 2, 2, 2, 0},
    {43, 2, 2, 0, 0},
    {44, 1, 1, 0, 0},
    {45, 1, 1, 0, 0},
    {46, 2, 2, 0, 0},
    {47, 1, 1, 0, 0},
    {48, 3, 2, 0, 0},
    {49, 3, 3, 0, 0},
    {50, 2, 2, 0, 2},
    {51, 2, 2, 0, 0},
    {52, 3, 3, 2, 4},
    {53, 3, 3, 2, 4},
    {54, 3, 3, 0, 4},
    {55, 1, 1, 0, 0},
    {56, 3, 2, 0, 0},
    {57, 2, 2, 0, 0},
    {58, 2, 2, 2, 0},
    {59, 2, 2, 0, 0},
    {60, 1, 1, 0, 0},
    {61, 1, 1, 0, 0},
    {62, 2, 2, 0, 0},
    {63, 1, 1, 0, 0},
    {64, 1, 1, 0, 0},
    {65, 1, 1, 0, 0},
    {66, 1, 1, 0, 0},
    {67, 1, 1, 0, 0},
    {68, 1, 1, 0, 0},
    {69, 1, 1, 0, 0},
    {70, 2, 2, 2, 0},
    {71, 1, 1, 0, 0},
    {72, 1, 1, 0, 0},
    {73, 1, 1, 0, 0},
    {74, 1, 1, 0, 0},
    {75, 1, 1, 0, 0},
    {76, 1, 1, 0, 0},
    {77, 1, 1, 0, 0},
    {78, 2, 2, 2, 0},
    {79, 1, 1, 0, 0},
    {80, 1, 1, 0, 0},
    {81, 1, 1, 0, 0},
    {82, 1, 1, 0, 0},
    {83, 1, 1, 0, 0},
    {84, 1, 1, 0, 0},
    {85, 1, 1, 0, 0},
    {86, 2, 2, 2, 0},
    {87, 1, 1, 0, 0},
    {88, 1, 1, 0, 0},
    {89, 1, 1, 0, 0},
    {90, 1, 1, 0, 0},
    {91, 1, 1, 0, 0},
    {92, 1, 1, 0, 0},
    {93, 1, 1, 0, 0},
    {94, 2, 2, 2, 0},
    {95, 1, 1, 0, 0},
    {96, 1, 1, 0, 0},
    {97, 1, 1, 0, 0},
    {98, 1, 1, 0, 0},
    {99, 1, 1, 0, 0},
    {100, 1, 1, 0, 0},
    {101, 1, 1, 0, 0},
    {102, 2, 2, 2, 0},
    {103, 1, 1, 0, 0},
    {104, 1, 1, 0, 0},
    {105, 1, 1, 0, 0},
    {106, 1, 1, 0, 0},
    {107, 1, 1, 0, 0},
    {108, 1, 1, 0, 0},
    {109, 1, 1, 0, 0},
    {110, 2, 2, 2, 0},
    {111, 1, 1, 0, 0},
    {112, 2, 2, 0, 2},
    {113, 2, 2, 0, 2},
    {114, 2, 2, 0, 2},
    {115, 2, 2, 0, 2},
    {116, 2, 2, 0, 2},
    {117, 2, 2, 0, 2},
    {118, 1, 1, 0, 0},
    {119, 2, 2, 0, 2},
    {120, 1, 1, 0, 0},
    {121, 1, 1, 0, 0},
    {122, 1, 1, 0, 0},
    {123, 1, 1, 0, 0},
    {124, 1, 1, 0, 0},
    {125, 1, 1, 0, 0},
    {126, 2, 2, 2, 0},
    {127, 1, 1, 0, 0},
    {128, 1, 1, 0, 0},
    {129, 1, 1, 0, 0},
    {130, 1, 1, 0, 0},
    {131, 1, 1, 0, 0},
    {132, 1, 1, 0, 0},
    {133, 1, 1, 0, 0},
    {134, 2, 2, 2, 0},
    {135, 1, 1, 0, 0},
    {136, 1, 1, 0, 0},
    {137, 1, 1, 0, 0},
    {138, 1, 1, 0, 0},
    {139, 1, 1, 0, 0},
    {140, 1, 1, 0, 0},
    {141, 1, 1, 0, 0},
    {142, 2, 2, 2, 0},
    {143, 1, 1, 0, 0},
    {144, 1, 1, 0, 0},
    {145, 1, 1, 0, 0},
    {146, 1, 1, 0, 0},
    {147, 1, 1, 0, 0},
    {148, 1, 1, 0, 0},
    {149, 1, 1, 0, 0},
    {150, 2, 2, 2, 0},
    {151, 1, 1, 0, 0},
    {152, 1, 1, 0, 0},
    {153, 1, 1, 0, 0},
    {154, 1, 1, 0, 0},
    {155, 1, 1, 0, 0},
    {156, 1, 1, 0, 0},
    {157, 1, 1, 0, 0},
    {158, 2, 2, 2, 0},
    {159, 1, 1, 0, 0},
    {160, 1, 1, 0, 0},
    {161, 1, 1, 0, 0},
    {162, 1, 1, 0, 0},
    {163, 1, 1, 0, 0},
    {164, 1, 1, 0, 0},
    {165, 1, 1, 0, 0},
    {166, 2, 2, 2, 0},
    {167, 1, 1, 0, 0},
    {168, 1, 1, 0, 0},
    {169, 1, 1, 0, 0},
    {170, 1, 1, 0, 0},
    {171, 1, 1, 0, 0},
    {172, 1, 1, 0, 0},
    {173, 1, 1, 0, 0},
    {174, 2, 2, 2, 0},
    {175, 1, 1, 0, 0},
    {176, 1, 1, 0, 0},
    {177, 1, 1, 0, 0},
    {178, 1, 1, 0, 0},
    {179, 1, 1, 0, 0},
    {180, 1, 1, 0, 0},
    {181, 1, 1, 0, 0},
    {182, 2, 2, 2, 0},
    {183, 1, 1, 0, 0},
    {184, 1, 1, 0, 0},
    {185, 1, 1, 0, 0},
    {186, 1, 1, 0, 0},
    {187, 1, 1, 0, 0},
    {188, 1, 1, 0, 0},
    {189, 1, 1, 0, 0},
    {190, 2, 2, 2, 0},
    {191, 1, 1, 0, 0},
    {192, 5, 2, 12, 0},
    {193, 3, 3, 6, 0},
    {194, 4, 3, 0, 0},
    {195, 4, 4, 0, 0},
    {196, 6, 3, 0, 48},
    {197, 4, 4, 0, 12},
    {198, 2, 2, 0, 0},
    {199, 4, 4, 0, 12},
    {200, 5, 2, 12, 0},
    {201, 4, 4, 6, 0},
    {202, 4, 3, 0, 0},
    {203, 2, 2, 0, 0},
    {204, 6, 3, 0, 48},
    {205, 6, 6, 0, 48},
    {206, 2, 2, 0, 0},
    {207, 4, 4, 0, 12},
    {208, 5, 2, 12, 0},
    {209, 3, 3, 6, 0},
    {210, 4, 3, 0, 0},
    {211, 0, 0, 0, 0},
    {212, 6, 3, 0, 48},
    {213, 4, 4, 0, 12},
    {214, 2, 2, 0, 0},
    {215, 4, 4, 0, 12},
    {216, 5, 2, 12, 0},
    {217, 4, 4, 6, 0},
    {218, 4, 3, 0, 0},
    {219, 0, 0, 0, 0},
    {220, 6, 3, 0, 48},
    {221, 0, 0, 0, 0},
    {222, 2, 2, 0, 0},
    {223, 4, 4, 0, 12},
    {224, 3, 3, 0, 4},
    {225, 3, 3, 6, 0},
    {226, 2, 2, 0, 2},
    {227, 0, 0, 0, 0},
    {228, 0, 0, 0, 0},
    {229, 4, 4, 0, 12},
    {230, 2, 2, 0, 0},
    {231, 4, 4, 0, 12},
    {232, 4, 4, 0, 0},
    {233, 1, 1, 0, 0},
    {234, 4, 4, 0, 8},
    {235, 0, 0, 0, 0},
    {236, 0, 0, 0, 0},
    {237, 0, 0, 0, 0},
    {238, 2, 2, 0, 0},
    {239, 4, 4, 0, 12},
    {240, 3, 3, 4, 0},
    {241, 3, 3, 6, 0},
    {242, 2, 2, 2, 0},
    {243, 1, 1, 0, 0},
    {244, 0, 0, 0, 0},
    {245, 4, 4, 0, 12},
    {246, 2, 2, 0, 0},
    {247, 4, 4, 0, 12},
    {248, 3, 3, 0, 0},
    {249, 2, 2, 0, 0},
    {250, 4, 4, 8, 0},
    {251, 1, 1, 0, 0},
    {252, 0, 0, 0, 0},
    {253, 0, 0, 0, 0},
    {254, 2, 2, 0, 0},
    {255, 4, 4, 0, 12},
});

constexpr auto cb_opcode_timings = std::to_array<opcode_timing>({
    {0, 2, 0, 0, 0},
    {1, 2, 0, 0, 0},
    {2, 2, 0, 0, 0},
    {3, 2, 0, 0, 0},
    {4, 2, 0, 0, 0},
    {5, 2, 0, 0, 0},
    {6, 4, 0, 4, 8},
    {7, 2, 0, 0, 0},
    {8, 2, 0, 0, 0},
    {9, 2, 0, 0, 0},
    {10, 2, 0, 0, 0},
    {11, 2, 0, 0, 0},
    {12, 2, 0, 0, 0},
    {13, 2, 0, 0, 0},
    {14, 4, 0, 4, 8},
    {15, 2, 0, 0, 0},
    {16, 2, 0, 0, 0},
    {17, 2, 0, 0, 0},
    {18, 2, 0, 0, 0},
    {19, 2, 0, 0, 0},
    {20, 2, 0, 0, 0},
    {21, 2, 0, 0, 0},
    {22, 4, 0, 4, 8},
    {23, 2, 0, 0, 0},
    {24, 2, 0, 0, 0},
    {25, 2, 0, 0, 0},
    {26, 2, 0, 0, 0},
    {27, 2, 0, 0, 0},
    {28, 2, 0, 0, 0},
    {29, 2, 0, 0, 0},
    {30, 4, 0, 4, 8},
    {31, 2, 0, 0, 0},
    {32, 2, 0, 0, 0},
    {33, 2, 0, 0, 0},
    {34, 2, 0, 0, 0},
    {35, 2, 0, 0, 0},
    {36, 2, 0, 0, 0},
    {37, 2, 0, 0, 0},
    {38, 4, 0, 4, 8},
    {39, 2, 0, 0, 0},
    {40, 2, 0, 0, 0},
    {41, 2, 0, 0, 0},
    {42, 2, 0, 0, 0},
    {43, 2, 0, 0, 0},
    {44, 2, 0, 0, 0},
    {45, 2, 0, 0, 0},
    {46, 4, 0, 4, 8},
    {47, 2, 0, 0, 0},
    {48, 2, 0, 0, 0},
    {49, 2, 0, 0, 0},
    {50, 2, 0, 0, 0},
    {51, 2, 0, 0, 0},
    {52, 2, 0, 0, 0},
    {53, 2, 0, 0, 0},
    {54, 4, 0, 4, 8},
    {55, 2, 0, 0, 0},
    {56, 2, 0, 0, 0},
    {57, 2, 0, 0, 0},
    {58, 2, 0, 0, 0},
    {59, 2, 0, 0, 0},
    {60, 2, 0, 0, 0},
    {61, 2, 0, 0, 0},
    {62, 4, 0, 4, 8},
    {63, 2, 0, 0, 0},
    {64, 2, 0, 0, 0},
    {65, 2, 0, 0, 0},
    {66, 2, 0, 0, 0},
    {67, 2, 0, 0, 0},
    {68, 2, 0, 0, 0},
    {69, 2, 0, 0, 0},
    {70, 3, 0, 4, 0},
    {71, 2, 0, 0, 0},
    {72, 2, 0, 0, 0},
    {73, 2, 0, 0, 0},
    {74, 2, 0, 0, 0},
    {75, 2, 0, 0, 0},
    {76, 2, 0, 0, 0},
    {77, 2, 0, 0, 0},
    {78, 3, 0, 4, 0},
    {79, 2, 0, 0, 0},
    {80, 2, 0, 0, 0},
    {81, 2, 0, 0, 0},
    {82, 2, 0, 0, 0},
    {83, 2, 0, 0, 0},
    {84, 2, 0, 0, 0},
    {85, 2, 0, 0, 0},
    {86, 3, 0, 4, 0},
    {87, 2, 0, 0, 0},
    {88, 2, 0, 0, 0},
    {89, 2, 0, 0, 0},
    {90, 2, 0, 0, 0},
    {91, 2, 0, 0, 0},
    {92, 2, 0, 0, 0},
    {93, 2, 0, 0, 0},
    {94, 3, 0, 4, 0},
    {95, 2, 0, 0, 0},
    {96, 2, 0, 0, 0},
    {97, 2, 0, 0, 0},
    {98, 2, 0, 0, 0},
    {99, 2, 0, 0, 0},
    {100, 2, 0, 0, 0},
    {101, 2, 0, 0, 0},
    {102, 3, 0, 4, 0},
    {103, 2, 0, 0, 0},
    {104, 2, 0, 0, 0},
    {105, 2, 0, 0, 0},
    {106, 2, 0, 0, 0},
    {107, 2, 0, 0, 0},
    {108, 2, 0, 0, 0},
    {109, 2, 0, 0, 0},
    {110, 3, 0, 4, 0},
    {111, 2, 0, 0, 0},
    {112, 2, 0, 0, 0},
    {113, 2, 0, 0, 0},
    {114, 2, 0, 0, 0},
    {115, 2, 0, 0, 0},
    {116, 2, 0, 0, 0},
    {117, 2, 0, 0, 0},
    {118, 3, 0, 4, 0},
    {119, 2, 0, 0, 0},
    {120, 2, 0, 0, 0},
    {121, 2, 0, 0, 0},
    {122, 2, 0, 0, 0},
    {123, 2, 0, 0, 0},
    {124, 2, 0, 0, 0},
    {125, 2, 0, 0, 0},
    {126, 3, 0, 4, 0},
    {127, 2, 0, 0, 0},
    {128, 2, 0, 0, 0},
    {129, 2, 0, 0, 0},
    {130, 2, 0, 0, 0},
    {131, 2, 0, 0, 0},
    {132, 2, 0, 0, 0},
    {133, 2, 0, 0, 0},
    {134, 4, 0, 4, 8},
    {135, 2, 0, 0, 0},
    {136, 2, 0, 0, 0},
    {137, 2, 0, 0, 0},
    {138, 2, 0, 0, 0},
    {139, 2, 0, 0, 0},
    {140, 2, 0, 0, 0},
    {141, 2, 0, 0, 0},
    {142, 4, 0, 4, 8},
    {143, 2, 0, 0, 0},
    {144, 2, 0, 0, 0},
    {145, 2, 0, 0, 0},
    {146, 2, 0, 0, 0},
    {147, 2, 0, 0, 0},
    {148, 2, 0, 0, 0},
    {149, 2, 0, 0, 0},
    {150, 4, 0, 4, 8},
    {151, 2, 0, 0, 0},
    {152, 2, 0, 0, 0},
    {153, 2, 0, 0, 0},
    {154, 2, 0, 0, 0},
    {155, 2, 0, 0, 0},
    {156, 2, 0, 0, 0},
    {157, 2, 0, 0, 0},
    {158, 4, 0, 4, 8},
    {159, 2, 0, 0, 0},
    {160, 2, 0, 0, 0},
    {161, 2, 0, 0, 0},
    {162, 2, 0, 0, 0},
    {163, 2, 0, 0, 0},
    {164, 2, 0, 0, 0},
    {165, 2, 0, 0, 0},
    {166, 4, 0, 4, 8},
    {167, 2, 0, 0, 0},
    {168, 2, 0, 0, 0},
    {169, 2, 0, 0, 0},
    {170, 2, 0, 0, 0},
    {171, 2, 0, 0, 0},
    {172, 2, 0, 0, 0},
    {173, 2, 0, 0, 0},
    {174, 4, 0, 4, 8},
    {175, 2, 0, 0, 0},
    {176, 2, 0, 0, 0},
    {177, 2, 0, 0, 0},
    {178, 2, 0, 0, 0},
    {179, 2, 0, 0, 0},
    {180, 2, 0, 0, 0},
    {181, 2, 0, 0, 0},
    {182, 4, 0, 4, 8},
    {183, 2, 0, 0, 0},
    {184, 2, 0, 0, 0},
    {185, 2, 0, 0, 0},
    {186, 2, 0, 0, 0},
    {187, 2, 0, 0, 0},
    {188, 2, 0, 0, 0},
    {189, 2, 0, 0, 0},
    {190, 4, 0, 4, 8},
    {191, 2, 0, 0, 0},
    {192, 2, 0, 0, 0},
    {193, 2, 0, 0, 0},
    {194, 2, 0, 0, 0},
    {195, 2, 0, 0, 0},
    {196, 2, 0, 0, 0},
    {197, 2, 0, 0, 0},
    {198, 4, 0, 4, 8},
    {199, 2, 0, 0, 0},
    {200, 2, 0, 0, 0},
    {201, 2, 0, 0, 0},
    {202, 2, 0, 0, 0},
    {203, 2, 0, 0, 0},
    {204, 2, 0, 0, 0},
    {205, 2, 0, 0, 0},
    {206, 4, 0, 4, 8},
    {207, 2, 0, 0, 0},
    {208, 2, 0, 0, 0},
    {209, 2, 0, 0, 0},
    {210, 2, 0, 0, 0},
    {211, 2, 0, 0, 0},
    {212, 2, 0, 0, 0},
    {213, 2, 0, 0, 0},
    {214, 4, 0, 4, 8},
    {215, 2, 0, 0, 0},
    {216, 2, 0, 0, 0},
    {217, 2, 0, 0, 0},
    {218, 2, 0, 0, 0},
    {219, 2, 0, 0, 0},
    {220, 2, 0, 0, 0},
    {221, 2, 0, 0, 0},
    {222, 4, 0, 4, 8},
    {223, 2, 0, 0, 0},
    {224, 2, 0, 0, 0},
    {225, 2, 0, 0, 0},
    {226, 2, 0, 0, 0},
    {227, 2, 0, 0, 0},
    {228, 2, 0, 0, 0},
    {229, 2, 0, 0, 0},
    {230, 4, 0, 4, 8},
    {231, 2, 0, 0, 0},
    {232, 2, 0, 0, 0},
    {233, 2, 0, 0, 0},
    {234, 2, 0, 0, 0},
    {235, 2, 0, 0, 0},
    {236, 2, 0, 0, 0},
    {237, 2, 0, 0, 0},
    {238, 4, 0, 4, 8},
    {239, 2, 0, 0, 0},
    {240, 2, 0, 0, 0},
    {241, 2, 0, 0, 0},
    {242, 2, 0, 0, 0},
    {243, 2, 0, 0, 0},
    {244, 2, 0, 0, 0},
    {245, 2, 0, 0, 0},
    {246, 4, 0, 4, 8},
    {247, 2, 0, 0, 0},
    {248, 2, 0, 0, 0},
    {249, 2, 0, 0, 0},
    {250, 2, 0, 0, 0},
    {251, 2, 0, 0, 0},
    {252, 2, 0, 0, 0},
    {253, 2, 0, 0, 0},
    {254, 4, 0, 4, 8},
    {255, 2, 0, 0, 0},
});

namespace {

// A bus access that the observer of the bus recorded.
struct bus_access {
    std::uint16_t address;
    std::uint8_t value;
    bool write;
};

// The result of running an instruction: the number of machine cycles it took
// and the machine cycles of the bus accesses that it performed outside its
// own instruction stream.
struct instruction_result {
    unsigned machine_cycles{};
    unsigned read_mask{};
    unsigned write_mask{};
};

// The code area of the test program. The accesses to it are the fetches of
// the instruction stream, which the timing table does not describe.
constexpr std::uint16_t code_start = 0x0100;
constexpr std::uint16_t code_end = 0x0200;

// The instructions that prepare the machine for the instruction under test.
//
// The registers that hold an address must point outside the code area, so
// that the accesses of the instruction under test are not mistaken for the
// fetches of its instruction stream. The flags of a conditional instruction
// are prepared as well: the reset state has the zero flag and the carry flag
// set, INC A clears the zero flag, CCF clears the carry flag and XOR A clears
// the carry flag without touching the zero flag.
// The data address that the setup loads into BC, DE or HL: $C000, in WRAM.
constexpr std::uint8_t data_low = 0x00;
constexpr std::uint8_t data_high = 0xC0;
static_assert(gb::make_u16(data_high, data_low) == gb::memory_map::wram_start);

std::vector<std::vector<std::uint8_t>> setup_for(const std::uint8_t opcode, const bool taken) {
    using gb::opcode_y;
    using gb::opcode_z;
    using gb::r8_index::hl_indirect;
    const bool ld_block = opcode >= op::ld_r_r_first && opcode <= op::ld_r_r_last;
    const bool alu_block = opcode >= op::alu_a_r_first && opcode <= op::alu_a_r_last;
    std::vector<std::vector<std::uint8_t>> setup;
    if (opcode == op::ld_bc_ind_a || opcode == op::ld_a_bc_ind) {
        setup = {{ld_bc_n16, data_low, data_high}}; // LD BC,$C000
    } else if (opcode == op::ld_de_ind_a || opcode == op::ld_a_de_ind) {
        setup = {{ld_de_n16, data_low, data_high}}; // LD DE,$C000
    } else if ((opcode >= op::ld_hli_a && opcode <= op::ld_a_hld && !op::in_r16_family(opcode, op::dec_bc)) ||
               (opcode >= op::inc_hl_ind && opcode <= op::ld_hl_ind_n8) ||
               (ld_block && opcode_z(opcode) == hl_indirect) || // LD r,(HL)
               (ld_block && opcode_y(opcode) == hl_indirect) || // LD (HL),r
               (alu_block && opcode_z(opcode) == hl_indirect)) { // ALU A,(HL)
        setup = {{ld_hl_n16, data_low, data_high}}; // LD HL,$C000
    }
    const bool conditional = opcode == 0x20 || opcode == 0x28 || opcode == 0x30 ||
                             opcode == 0x38 || opcode == 0xC0 || opcode == 0xC8 ||
                             opcode == 0xD0 || opcode == 0xD8 || opcode == 0xC2 ||
                             opcode == 0xCA || opcode == 0xD2 || opcode == 0xDA ||
                             opcode == 0xC4 || opcode == 0xCC || opcode == 0xD4 ||
                             opcode == 0xDC;
    if (conditional) {
        switch ((static_cast<unsigned>(opcode) >> 3u) & 3u) {
        case 0: // The condition is "not zero".
            if (taken) {
                setup.push_back({inc_a});
            }
            break;
        case 1: // The condition is "zero".
            if (!taken) {
                setup.push_back({inc_a});
            }
            break;
        case 2: // The condition is "not carry".
            if (taken) {
                setup.push_back({inc_a});
                setup.push_back({op::ccf});
            }
            break;
        case 3: // The condition is "carry".
            if (!taken) {
                setup.push_back({xor_a});
            }
            break;
        default:
            break;
        }
    }
    return setup;
}

// Runs the instruction under test and reports the number of machine cycles it
// took and the machine cycles of its bus accesses.
instruction_result run_instruction(const std::vector<std::uint8_t>& instruction,
                                   const std::vector<std::vector<std::uint8_t>>& setup) {
    memory_bus_t bus;
    std::vector<bus_access> log;
    bus.set_access_observer([&log](const std::uint16_t address, const std::uint8_t value,
                                    const bool write) {
        log.push_back({address, value, write});
    });
    std::uint16_t address = code_start;
    for (const auto& setup_instruction : setup) {
        for (const auto byte : setup_instruction) {
            bus.write(address++, byte);
        }
    }
    for (const auto byte : instruction) {
        bus.write(address++, byte);
    }
    cpu_t cpu(bus);
    for (std::size_t count = setup.size(); count > 0; --count) {
        finish_instruction(cpu);
    }
    instruction_result result;
    unsigned machine_cycle = 0;
    while (true) {
        ++machine_cycle;
        const std::size_t first = log.size();
        cpu.step();
        for (std::size_t index = first; index < log.size(); ++index) {
            if (log.at(index).address >= code_start && log.at(index).address < code_end) {
                continue; // A fetch of the instruction stream.
            }
            if (log.at(index).write) {
                result.write_mask |= 1u << (machine_cycle - 1);
            } else {
                result.read_mask |= 1u << (machine_cycle - 1);
            }
        }
        if (cpu.remaining_cycles() == 0) {
            break;
        }
    }
    result.machine_cycles = machine_cycle;
    return result;
}

// The instruction under test with the operands that its family needs.
std::vector<std::uint8_t> instruction_bytes(const std::uint8_t opcode) {
    switch (opcode) {
    case op::ld_a16_sp:
    case op::ld_a16_a:
    case op::ld_a_a16:
        return {opcode, data_low, data_high}; // The address $C000.
    case op::ldh_a8_a:
    case op::ldh_a_a8:
        return {opcode, 0x00}; // The address $FF00.
    default:
        return {opcode};
    }
}

} // namespace

// Every opcode takes the number of machine cycles of the hardware table.
void test_opcode_machine_cycles() {
    static_assert(std::size(opcode_timings) == gb::opcode_count);
    static_assert(std::size(cb_opcode_timings) == gb::opcode_count);
    for (const auto& timing : opcode_timings) {
        if (timing.machine_cycles == 0) {
            continue; // An opcode that locks the CPU.
        }
        if (timing.opcode == op::prefix_cb) {
            // The prefix takes the duration of the operation that follows it.
            for (const auto& operation : cb_opcode_timings) {
                memory_bus_t bus;
                bus.write(code_start, op::prefix_cb);
                bus.write(code_start + 1, operation.opcode);
                cpu_t cpu(bus);
                unsigned cycles = 0;
                try {
                    cycles = execute_instruction(cpu);
                } catch (const std::exception&) {
                    continue;
                }
                assert(cycles == operation.machine_cycles);
            }
            continue;
        }
        for (const bool taken : {true, false}) {
            const auto setup = setup_for(timing.opcode, taken);
            const auto result = run_instruction(instruction_bytes(timing.opcode), setup);
            const unsigned expected =
                taken ? timing.machine_cycles : timing.not_taken_machine_cycles;
            if (result.machine_cycles != expected) {
                std::println(stderr, "opcode {:02X}: hardware {} M-cycles, measured {}",
                             timing.opcode, expected, result.machine_cycles);
            }
            assert(result.machine_cycles == expected);
        }
    }
}

// Every bus access of every opcode happens in the machine cycle that the
// hardware uses.
void test_memory_access_machine_cycles() {
    for (const auto& timing : opcode_timings) {
        if (timing.read_mask == 0 && timing.write_mask == 0) {
            continue;
        }
        const auto result =
            run_instruction(instruction_bytes(timing.opcode), setup_for(timing.opcode, true));
        if (result.read_mask != timing.read_mask || result.write_mask != timing.write_mask) {
            std::println(stderr, "opcode {:02X}: hardware reads {:02X} writes {:02X}, measured reads {:02X} "
                                 "writes {:02X}",
                         timing.opcode, timing.read_mask, timing.write_mask, result.read_mask,
                         result.write_mask);
        }
        assert(result.read_mask == timing.read_mask);
        assert(result.write_mask == timing.write_mask);
        if (timing.not_taken_machine_cycles != timing.machine_cycles) {
            // The form in which the condition does not hold performs no
            // access at all.
            const auto not_taken =
                run_instruction(instruction_bytes(timing.opcode), setup_for(timing.opcode, false));
            assert(not_taken.read_mask == 0);
            assert(not_taken.write_mask == 0);
        }
    }
    // The CB prefixed operations.
    for (const auto& timing : cb_opcode_timings) {
        if (timing.read_mask == 0 && timing.write_mask == 0) {
            continue;
        }
        const auto result = run_instruction({op::prefix_cb, timing.opcode}, {{ld_hl_n16, data_low, data_high}});
        if (result.read_mask != timing.read_mask || result.write_mask != timing.write_mask) {
            std::println(stderr, "CB opcode {:02X}: hardware reads {:02X} writes {:02X}, measured reads "
                                 "{:02X} writes {:02X}",
                         timing.opcode, timing.read_mask, timing.write_mask, result.read_mask,
                         result.write_mask);
        }
        assert(result.read_mask == timing.read_mask);
        assert(result.write_mask == timing.write_mask);
    }
}

int run() {
    test_reset_states();
    test_loads_and_arithmetic();
    test_add_adc_operand_timing();
    test_memory_and_cb_operations();
    test_cycle_visible_memory_transactions();
    test_immediate_fetch_machine_cycles();
    test_cycle_visible_stack_transactions();
    test_cycle_visible_instruction_durations();
    test_branches_and_stack();
    test_decimal_and_flag_operations();
    test_ei_delay_and_halt();
    test_halt_wakes_only_on_enabled_interrupt();
    test_stop_wake();
    test_opcode_machine_cycles();
    test_memory_access_machine_cycles();
    test_invalid_opcode_diagnostic();
    return 0;
}
} // namespace cpu

namespace hardware {
namespace {
using gb::cpu_t;
using gb::memory_bus_t;

static_assert(noexcept(std::declval<memory_bus_t&>().read(std::uint16_t{})));
static_assert(noexcept(std::declval<memory_bus_t&>().write(std::uint16_t{}, std::uint8_t{})));
static_assert(noexcept(std::declval<memory_bus_t&>().take_serial_output()));
static_assert(noexcept(std::declval<const cpu_t&>().snapshot()));
static_assert(!noexcept(std::declval<cpu_t&>().step()));
static_assert(!noexcept(std::declval<memory_bus_t&>().tick()));
static_assert(noexcept(std::declval<gb::apu_t&>().reset()));
static_assert(noexcept(std::declval<const gb::apu_t&>().read(std::uint16_t{})));
static_assert(!noexcept(std::declval<gb::apu_t&>().tick()));
static_assert(noexcept(std::declval<gb::apu_t&>().take_samples()));
static_assert(noexcept(std::declval<gb::ppu_t&>().tick()));
static_assert(std::is_nothrow_move_constructible_v<std::vector<std::int16_t>>);
static_assert(std::is_nothrow_move_constructible_v<memory_bus_t>);
static_assert(std::is_nothrow_move_constructible_v<gb::apu_t>);
static_assert(!std::is_move_constructible_v<gb::emulator_t>);
static_assert(!std::is_move_assignable_v<gb::emulator_t>);

void finish(cpu_t& cpu) {
    cpu.step();
    while (cpu.remaining_cycles() != 0) {
        cpu.step();
    }
}

namespace io = gb::io;
namespace irq = gb::irq;
namespace op = gb::opcodes;
constexpr std::uint16_t program_start = gb::cart_header::entry_point;
constexpr std::uint16_t initial_sp = 0xFFFE; // SP after the boot ROM (Pan Docs, "Power Up Sequence")
constexpr unsigned m_cycle = gb::timing::t_cycles_per_m_cycle;

// Timer: TAC clock select 01 increments TIMA every 16 T-cycles (on the
// falling edge of divider bit 3); an overflow reloads TIMA from TMA one
// M-cycle later (Pan Docs, "Timer and Divider Registers", "Timer Obscure
// Behaviour").
constexpr unsigned tac_clock_16_cycles = 0x01;
constexpr unsigned timer_period = 16;
constexpr auto tac_enabled_16_cycles = static_cast<std::uint8_t>(gb::tac::enable | tac_clock_16_cycles);
constexpr std::uint8_t tma_value = 0x42;
constexpr std::uint8_t tima_about_to_overflow = 0xFF;

// OAM DMA: a two-M-cycle startup delay, then one byte per M-cycle (Pan
// Docs, "OAM DMA Transfer"). The source page is written to the DMA register.
constexpr unsigned dma_startup = 2 * m_cycle;
constexpr unsigned dma_transfer = gb::memory_map::oam_size * m_cycle;
constexpr std::uint8_t dma_page(const std::uint16_t source) {
    return gb::high_byte(source);
}

// Serial: with the internal clock a transfer shifts 8 bits at 8192 Hz, 512
// T-cycles per bit (Pan Docs, "Serial Data Transfer").
constexpr unsigned serial_transfer_cycles = 8 * 512;

// Loads an EI; NOP program and requests `pending` interrupts with `enabled`
// in IE.
void load_ei_program(memory_bus_t& bus, const unsigned enabled, const unsigned pending) {
    bus.write(program_start, op::ei);
    bus.write(program_start + 1, op::nop); // IME is enabled after this instruction
    bus.write(io::ie, static_cast<std::uint8_t>(enabled));
    bus.write(io::if_, static_cast<std::uint8_t>(pending));
}

void test_interrupt_priority_and_stack() {
    constexpr std::uint16_t timer_vector = irq::vblank_vector + (2 * irq::vector_spacing);
    memory_bus_t bus;
    load_ei_program(bus, irq::all, irq::joypad | irq::timer); // timer has priority
    bus.write(irq::vblank_vector, op::nop);
    cpu_t cpu(bus);
    finish(cpu);
    finish(cpu);
    finish(cpu);
    assert(cpu.snapshot().pc == timer_vector);
    assert((static_cast<unsigned>(bus.read(io::if_)) & irq::timer) == 0);
    assert(bus.read_u16(cpu.snapshot().sp) == program_start + 2);
}

void test_interrupt_stack_transactions_are_cycle_visible() {
    constexpr std::uint16_t return_address = program_start + 2; // after EI; NOP
    constexpr std::uint16_t return_high = initial_sp - 1;
    constexpr std::uint16_t return_low = initial_sp - 2;
    memory_bus_t bus;
    load_ei_program(bus, irq::vblank, irq::vblank);
    cpu_t cpu(bus);
    finish(cpu);
    finish(cpu);
    assert(cpu.snapshot().pc == return_address);
    assert(cpu.snapshot().sp == initial_sp);

    cpu.step(); // Interrupt acknowledge begins.
    assert(cpu.snapshot().pc == return_address && cpu.snapshot().sp == initial_sp);
    cpu.step(); // First internal cycle.
    cpu.step(); // Second internal cycle.
    assert(bus.read(return_high) == 0 && bus.read(return_low) == 0);
    cpu.step(); // Return-address high byte.
    assert(bus.read(return_high) == gb::high_byte(return_address) && bus.read(return_low) == 0);
    cpu.step(); // Return-address low byte and vector dispatch.
    assert(bus.read(return_low) == static_cast<std::uint8_t>(return_address));
    assert(cpu.snapshot().sp == return_low && cpu.snapshot().pc == irq::vblank_vector);
}

void test_halt_bug() {
    constexpr std::uint8_t inc_b = op::inc_r; // INC B
    memory_bus_t bus;
    bus.write(program_start, op::halt); // HALT with IME clear and a pending interrupt
    bus.write(program_start + 1, inc_b);
    bus.write(io::ie, irq::vblank);
    bus.write(io::if_, irq::vblank);
    cpu_t cpu(bus);
    finish(cpu);
    finish(cpu);
    assert(cpu.snapshot().b == 1);
    assert(cpu.snapshot().pc == program_start + 1); // INC B ran without advancing PC
    assert(!cpu.snapshot().halted);
}

void test_consecutive_ei_enables_interrupts() {
    memory_bus_t bus;
    bus.write(program_start, op::ei);
    bus.write(program_start + 1, op::ei);
    bus.write(program_start + 2, op::nop); // Must not execute before the pending interrupt.
    bus.write(io::ie, irq::vblank);
    bus.write(io::if_, irq::vblank);
    cpu_t cpu(bus);

    finish(cpu);
    assert(!cpu.snapshot().ime);
    finish(cpu);
    assert(cpu.snapshot().ime);
    finish(cpu);
    assert(cpu.snapshot().pc == irq::vblank_vector);
}

// Sets TMA, puts TIMA one increment short of overflowing and starts the timer.
void start_timer_near_overflow(memory_bus_t& bus) {
    bus.write(io::tma, tma_value);
    bus.write(io::tima, tima_about_to_overflow);
    bus.write(io::tac, tac_enabled_16_cycles);
}

void test_timer_and_divider() {
    memory_bus_t bus;
    start_timer_near_overflow(bus);
    for (unsigned i = 0; i < timer_period + m_cycle; ++i) { // overflow, then the reload
        bus.tick();
    }
    assert(bus.read(io::tima) == tma_value);
    assert((static_cast<unsigned>(bus.read(io::if_)) & irq::timer) != 0);
    constexpr std::uint8_t any_value = 0xFF; // a DIV write resets it, whatever the value
    bus.write(io::div, any_value);
    assert(bus.read(io::div) == 0);

    bus.write(io::tima, 0);
    bus.write(io::tac, tac_enabled_16_cycles);
    for (unsigned i = 0; i < timer_period / 2; ++i) { // divider bit 3 is now set
        bus.tick();
    }
    const auto before_tac = bus.read(io::tima);
    bus.write(io::tac, 0); // disabling the timer is a falling edge: TIMA increments
    assert(bus.read(io::tima) == static_cast<std::uint8_t>(before_tac + 1));
}

void test_timer_overflow_reload_phase() {
    memory_bus_t bus;
    start_timer_near_overflow(bus); // Falling edge of divider bit 3 every 16 T-cycles.
    for (unsigned cycle = 0; cycle < timer_period; ++cycle) {
        bus.tick();
    }
    assert(bus.read(io::tima) == 0x00);
    assert((static_cast<unsigned>(bus.read(io::if_)) & irq::timer) == 0);

    // The interrupt request reaches IF two T-cycles before TMA is reloaded
    // (four T-cycles after the overflow). A running CPU samples IF only at
    // the end of the machine cycle and cannot tell the difference; a halted
    // CPU samples it two T-cycles into the machine cycle.
    bus.tick();
    assert((static_cast<unsigned>(bus.read(io::if_)) & irq::timer) == 0);
    bus.tick();
    assert(bus.read(io::tima) == 0x00);
    assert((static_cast<unsigned>(bus.read(io::if_)) & irq::timer) != 0);

    bus.tick();
    assert(bus.read(io::tima) == 0x00);
    bus.tick();
    assert(bus.read(io::tima) == tma_value);
    assert((static_cast<unsigned>(bus.read(io::if_)) & irq::timer) != 0);
}

void test_timer_writes_during_reload_cycle() {
    constexpr unsigned before_reload_cycle = timer_period + m_cycle - 1;
    constexpr std::uint8_t written = 0x7F;
    memory_bus_t tima_bus;
    start_timer_near_overflow(tima_bus);
    tima_bus.tick(before_reload_cycle); // Overflow occurred; reload is the next T-cycle.
    assert(tima_bus.read(io::tima) == 0);
    tima_bus.tick();
    tima_bus.write(io::tima, written); // TIMA write is ignored on the reload cycle.
    assert(tima_bus.read(io::tima) == tma_value);

    constexpr std::uint8_t later_tma = 0x55;
    memory_bus_t tma_bus;
    start_timer_near_overflow(tma_bus);
    tma_bus.tick(before_reload_cycle);
    tma_bus.tick();
    tma_bus.write(io::tma, written); // Reload-cycle TMA write also updates TIMA.
    assert(tma_bus.read(io::tima) == written);
    tma_bus.tick();
    tma_bus.write(io::tma, later_tma); // After the reload cycle only TMA changes.
    assert(tma_bus.read(io::tima) == written);
}

void test_dma_and_cpu_restriction() {
    constexpr std::uint16_t source = gb::memory_map::wram_start;
    constexpr std::uint8_t hram_value = 0x5A;
    memory_bus_t bus;
    for (unsigned i = 0; i < gb::memory_map::oam_size; ++i) {
        bus.write(static_cast<std::uint16_t>(source + i), static_cast<std::uint8_t>(i));
    }
    bus.write(io::dma, dma_page(source));
    assert(!bus.dma_active()); // DMA has a two-M-cycle startup delay.
    assert(bus.read(source) == 0);
    bus.write(gb::memory_map::hram_start, hram_value);
    bus.tick(m_cycle);
    assert(!bus.dma_active());
    assert(bus.read(source) == 0);
    bus.tick(m_cycle);
    assert(bus.dma_active());
    assert(bus.read(source) == gb::memory_map::open_bus);
    for (unsigned i = 0; i < dma_transfer - 1; ++i) {
        bus.tick();
    }
    assert(bus.dma_active());
    bus.tick();
    assert(!bus.dma_active());
    assert(bus.read(gb::memory_map::oam_start) == 0);
    assert(bus.read(gb::memory_map::oam_end - 1) == gb::memory_map::oam_size - 1);
    assert(bus.read(gb::memory_map::hram_start) == hram_value);
}

void test_dma_restart_waits_for_startup_phase() {
    constexpr std::uint16_t first_source = gb::memory_map::wram_start;
    constexpr std::uint16_t second_source = first_source + 0x100; // the next DMA source page
    constexpr std::uint8_t first_byte = 0x11;
    constexpr std::uint8_t second_byte = 0x22;
    constexpr unsigned mid_transfer = 100; // T-cycles into the first transfer
    memory_bus_t bus;
    bus.write(first_source, first_byte);
    bus.write(second_source, second_byte);
    bus.write(io::dma, dma_page(first_source));
    bus.tick(dma_startup);
    assert(bus.dma_active());
    bus.tick(mid_transfer);

    bus.write(io::dma, dma_page(second_source));
    assert(bus.dma_active());
    bus.tick(dma_startup - 1);
    assert(bus.dma_active());
    bus.tick(); // The replacement transfer starts at the two-M-cycle boundary.
    assert(bus.dma_active());
    bus.tick(dma_transfer - 1);
    assert(bus.dma_active());
    bus.tick();
    assert(!bus.dma_active());
    assert(bus.read(gb::memory_map::oam_start) == second_byte);
}

void test_dma_locks_only_its_source_bus_and_oam() {
    constexpr std::uint16_t vram = gb::memory_map::vram_start;
    constexpr std::uint16_t wram = gb::memory_map::wram_start;
    constexpr std::uint16_t oam = gb::memory_map::oam_start;
    constexpr std::uint8_t vram_byte = 0x81;
    constexpr std::uint8_t wram_byte = 0xC1;
    constexpr std::uint8_t new_wram_byte = 0xC2;
    constexpr std::uint8_t open_bus = gb::memory_map::open_bus;
    memory_bus_t bus;
    bus.write(vram, vram_byte);
    bus.write(wram, wram_byte);
    bus.write(io::dma, dma_page(vram));
    bus.tick(dma_startup);
    assert(bus.dma_active());
    assert(bus.read(vram) == open_bus);
    assert(bus.read(oam) == open_bus);
    assert(bus.read(wram) == wram_byte);
    bus.write(wram, new_wram_byte);
    assert(bus.read(wram) == new_wram_byte);

    bus.reset();
    bus.write(vram, vram_byte);
    bus.write(wram, wram_byte);
    bus.write(io::dma, dma_page(wram));
    bus.tick(dma_startup);
    assert(bus.dma_active());
    assert(bus.read(wram) == open_bus);
    assert(bus.read(vram) == vram_byte);
    assert(bus.read(oam) == open_bus);
}

void test_joypad_and_serial() {
    constexpr unsigned joyp_a_line = 0x01; // bit 0: A (or Right), active low
    memory_bus_t bus;
    bus.write(io::p1, gb::joyp::select_dpad); // select button keys (active low)
    bus.set_button(memory_bus_t::button::a, true);
    assert((static_cast<unsigned>(bus.read(io::p1)) & joyp_a_line) == 0);
    assert((static_cast<unsigned>(bus.read(io::if_)) & irq::joypad) != 0);
    bus.write(io::sb, 'X');
    bus.write(io::sc, gb::sc::transfer_start | gb::sc::internal_clock);
    assert(bus.take_serial_output().empty());
    for (unsigned i = 0; i < serial_transfer_cycles - 1; ++i) {
        bus.tick();
    }
    assert(bus.take_serial_output().empty());
    bus.tick();
    assert(bus.take_serial_output() == "X");
    assert((static_cast<unsigned>(bus.read(io::if_)) & irq::serial) != 0);
}
} // namespace

int run() {
    test_interrupt_priority_and_stack();
    test_interrupt_stack_transactions_are_cycle_visible();
    test_halt_bug();
    test_consecutive_ei_enables_interrupts();
    test_timer_and_divider();
    test_timer_overflow_reload_phase();
    test_timer_writes_during_reload_cycle();
    test_dma_and_cpu_restriction();
    test_dma_restart_waits_for_startup_phase();
    test_dma_locks_only_its_source_bus_and_oam();
    test_joypad_and_serial();

    return 0;
}
} // namespace hardware

namespace emulator {
namespace {
// Opcodes used by the test programs.
constexpr std::uint8_t ld_a_n8 = 0x3E;  // LD A,n8
constexpr std::uint8_t ldh_n8_a = 0xE0; // LDH (n8),A
constexpr std::uint8_t ld_b_b = 0x40;   // LD B,B: Mooneye result marker
// SC value that starts a transfer on the internal clock (Pan Docs, "Serial").
constexpr auto sc_start_internal_clock = static_cast<std::uint8_t>(gb::sc::transfer_start | gb::sc::internal_clock);
// Generous cycle budgets: the programs finish within a few hundred cycles.
constexpr gb::emulator_t::cycles_t serial_cycle_budget = 5000;
constexpr gb::emulator_t::cycles_t mooneye_cycle_budget = 1000;

// The LDH operand that addresses an I/O register.
constexpr std::uint8_t ldh_operand(const std::uint16_t address) {
    return static_cast<std::uint8_t>(gb::io::offset(address));
}

// Writes `program` at the cartridge entry point.
void write_program(gb::emulator_t& emulator, const std::span<const std::uint8_t> program) {
    std::uint16_t address = gb::cart_header::entry_point;
    for (const std::uint8_t byte : program) {
        emulator.bus().write(address++, byte);
    }
}

// Writes a program that sends `value` through the serial port.
void write_serial_program(gb::emulator_t& emulator, const char value) {
    const std::array<std::uint8_t, 8> program{
        ld_a_n8,  static_cast<std::uint8_t>(value),
        ldh_n8_a, ldh_operand(gb::io::sb),
        ld_a_n8,  sc_start_internal_clock,
        ldh_n8_a, ldh_operand(gb::io::sc),
    };
    write_program(emulator, program);
}

// Mooneye protocol: LD B..L,n8 then LD B,B. The registers B, C, D, E, H, L
// hold 3, 5, 8, 13, 21, 34 on success and 0x42 each on failure.
constexpr auto mooneye_load_opcodes = std::to_array<std::uint8_t>({
    0x06, // LD B,n8
    0x0E, // LD C,n8
    0x16, // LD D,n8
    0x1E, // LD E,n8
    0x26, // LD H,n8
    0x2E, // LD L,n8
});
using mooneye_registers = std::array<std::uint8_t, mooneye_load_opcodes.size()>;
constexpr mooneye_registers mooneye_pass_signature{3, 5, 8, 13, 21, 34};
constexpr mooneye_registers mooneye_fail_signature{0x42, 0x42, 0x42, 0x42, 0x42, 0x42};
} // namespace

int run() {
    gb::emulator_t emulator;
    write_serial_program(emulator, 'P');
    gb::emulator_t::run_options options;
    options.max_cycles = serial_cycle_budget;
    options.pass_marker = "P";
    options.fail_marker = "F";
    const auto result = emulator.run_headless(options);
    assert(result == gb::emulator_t::run_result::pass);
    assert(emulator.headless_serial() == "P");

    // The serial observer registered on the emulator is notified when the
    // serial port completes a byte, and the run-scoped sink receives the same
    // byte from the serial buffer.
    {
        gb::emulator_t observed;
        write_serial_program(observed, 'S');
        std::vector<char> received;
        observed.set_serial_output_callback(
            [&received](const char byte) { received.push_back(byte); });
        assert(observed.bus().serial_output_callback_registered());
        std::vector<char> sunk;
        gb::emulator_t::run_options observed_options;
        observed_options.max_cycles = serial_cycle_budget;
        observed_options.pass_marker = "S";
        observed_options.fail_marker = "F";
        observed_options.serial_sink = [&sunk](const char byte) { sunk.push_back(byte); };
        assert(observed.run_headless(observed_options) == gb::emulator_t::run_result::pass);
        assert((received == std::vector<char>{'S'}));
        assert((sunk == std::vector<char>{'S'}));
        assert(observed.headless_serial() == "S");

        // Clearing the observer stops the notifications, the serial output
        // itself is unchanged.
        observed.clear_serial_output_callback();
        assert(!observed.bus().serial_output_callback_registered());
    }

    const auto mooneye_result = [](const mooneye_registers& registers) {
        gb::emulator_t test_emulator;
        std::uint16_t address = gb::cart_header::entry_point;
        for (std::size_t index = 0; index < registers.size(); ++index) {
            test_emulator.bus().write(address++, mooneye_load_opcodes.at(index));
            test_emulator.bus().write(address++, registers.at(index));
        }
        test_emulator.bus().write(address, ld_b_b);
        gb::emulator_t::run_options test_options;
        test_options.max_cycles = mooneye_cycle_budget;
        test_options.mooneye_protocol = true;
        return test_emulator.run_headless(test_options);
    };
    assert(mooneye_result(mooneye_pass_signature) == gb::emulator_t::run_result::pass);
    assert(mooneye_result(mooneye_fail_signature) == gb::emulator_t::run_result::fail);
    return 0;
}
} // namespace emulator

namespace save_state {
// Save-state tests.
//
// The main check is determinism across emulators: emulator A runs a ROM to
// an arbitrary T-cycle (not frame aligned) and saves; a fresh emulator B
// runs the same ROM to a *different* point, loads the state, and then both
// run on with the same input. Any state member that serialize() misses
// differs between A and B (B's copy comes from its own, different history),
// so the frames, the audio and the complete re-saved states must agree.
//
// The ROM-based cases use the test ROMs fetched by
// tools/fetch_test_assets.sh and are skipped (with a note) when absent.
namespace {
// Failed-check counter, behind a function so it is not a mutable global.
int& failures() {
    static int count = 0;
    return count;
}

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures();
        std::println(stderr, "FAIL: {}", what);
    }
}

using preference = gb::emulator_t::model_preference;

// One phase of the input pattern: which buttons are held.
struct held_buttons {
    bool a;
    bool start;
    bool down;
};

// A fixed, cycle-exact input pattern so that A and B see the same buttons:
// a repeating sequence of phases, each lasting input_phase_cycles.
void run_with_input(gb::emulator_t& emulator, const std::uint64_t cycles, std::uint64_t& clock) {
    using button = gb::memory_bus_t::button;
    constexpr std::uint64_t chunk = 4567;
    constexpr std::uint64_t input_phase_cycles = 50'000;
    constexpr auto input_pattern = std::to_array<held_buttons>({
        {.a = false, .start = false, .down = false},
        {.a = true, .start = false, .down = false},
        {.a = false, .start = false, .down = false},
        {.a = false, .start = true, .down = false},
        {.a = false, .start = false, .down = false},
        {.a = true, .start = false, .down = false},
        {.a = false, .start = false, .down = true},
        {.a = false, .start = false, .down = false},
    });
    for (std::uint64_t done = 0; done < cycles; done += chunk) {
        const auto& held = input_pattern.at((clock / input_phase_cycles) % input_pattern.size());
        emulator.bus().set_button(button::a, held.a);
        emulator.bus().set_button(button::start, held.start);
        emulator.bus().set_button(button::down, held.down);
        emulator.run_cycles(std::min(chunk, cycles - done));
        clock += std::min(chunk, cycles - done);
    }
}

void determinism_case(const std::filesystem::path& rom, const preference model, const std::uint64_t split,
                      const std::uint64_t perturb, const std::uint64_t after) {
    const auto label = rom.filename().string() + (model == preference::cgb ? " [cgb]" : " [dmg]");
    if (!std::filesystem::exists(rom)) {
        std::println("skip: {} (run tools/fetch_test_assets.sh)", rom.string());
        return;
    }
    gb::emulator_t a;
    a.set_model_preference(model);
    a.load_rom(rom);
    std::uint64_t clock_a = 0;
    run_with_input(a, split, clock_a);
    const auto state = a.save_state();
    (void)a.bus().take_audio_samples(); // queued output is not part of a state
    (void)a.take_serial_output();

    gb::emulator_t b;
    b.set_model_preference(model == preference::cgb ? preference::dmg : preference::cgb);
    b.load_rom(rom);
    std::uint64_t clock_b = 0;
    run_with_input(b, perturb, clock_b);
    b.load_state(state);
    (void)b.take_serial_output();
    check(b.save_state() == state, label + ": state differs right after loading");

    // Continue both with the same input timeline.
    clock_b = clock_a;
    std::vector<std::int16_t> audio_a;
    std::vector<std::int16_t> audio_b;
    std::string serial_a;
    std::string serial_b;
    constexpr std::uint64_t frame_cycles = gb::timing::dots_per_frame; // one LCD frame
    for (std::uint64_t done = 0; done < after; done += frame_cycles) {
        run_with_input(a, frame_cycles, clock_a);
        run_with_input(b, frame_cycles, clock_b);
        auto sa = a.bus().take_audio_samples();
        auto sb = b.bus().take_audio_samples();
        audio_a.insert(audio_a.end(), sa.begin(), sa.end());
        audio_b.insert(audio_b.end(), sb.begin(), sb.end());
        serial_a += a.take_serial_output();
        serial_b += b.take_serial_output();
    }
    check(a.frame() == b.frame(), label + ": frames differ after loading the state");
    check(a.ppu().color_frame() == b.ppu().color_frame(), label + ": colour frames differ");
    check(audio_a == audio_b, label + ": audio differs");
    check(serial_a == serial_b, label + ": serial output differs");
    check(a.save_state() == b.save_state(), label + ": machine states diverged");
    std::println("ok: {} (state {} bytes)", label, state.size());
}

void rejection_cases(const std::filesystem::path& rom, const std::filesystem::path& other) {
    if (!std::filesystem::exists(rom) || !std::filesystem::exists(other)) {
        std::println("skip: rejection cases (test ROMs missing)");
        return;
    }
    // Run both machines well past boot so their states hold real content.
    constexpr std::uint64_t warm_up_cycles = 1'000'000;
    gb::emulator_t emulator;
    emulator.load_rom(rom);
    emulator.run_cycles(warm_up_cycles);
    const auto good = emulator.save_state();

    gb::emulator_t foreign;
    foreign.load_rom(other);
    foreign.run_cycles(warm_up_cycles);
    const auto before = foreign.save_state();
    bool threw = false;
    try {
        foreign.load_state(good);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check(threw, "a state of another ROM is rejected");
    check(foreign.save_state() == before, "a rejected state leaves the machine unchanged");

    // Truncated and corrupted states: rejected, machine restored.
    for (const auto cut : {std::size_t{4}, std::size_t{40}, good.size() / 2, good.size() - 1}) {
        const std::vector<std::uint8_t> truncated(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(cut));
        const auto prior = emulator.save_state();
        threw = false;
        try {
            emulator.load_state(truncated);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw, "a truncated state (" + std::to_string(cut) + " bytes) is rejected");
        check(emulator.save_state() == prior, "a truncated state leaves the machine unchanged");
    }
    auto trailing = good;
    trailing.push_back(0);
    threw = false;
    try {
        emulator.load_state(trailing);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check(threw, "a state with trailing bytes is rejected");

    // File round trip.
    const auto path = std::filesystem::temp_directory_path() / "gb_save_state_test.state";
    emulator.save_state_file(path);
    constexpr std::uint64_t diverge_cycles = 500'000; // move away from the saved machine
    emulator.run_cycles(diverge_cycles);
    emulator.load_state_file(path);
    // The rejected loads above restored the machine to `good`, which the
    // file holds, so loading the file must give exactly that machine.
    check(emulator.save_state() == good, "file round trip restores the saved machine");
    const auto reloaded = emulator.save_state();
    emulator.load_state_file(path);
    check(emulator.save_state() == reloaded, "loading the same file twice gives the same machine");
    std::filesystem::remove(path);
    std::println("ok: rejection and file cases");
}
} // namespace

int run() {
    const std::filesystem::path root = GB_SOURCE_DIR;
    const auto external = root / "test-roms" / "external";
    const auto blargg = external / "gb-test-roms";
    const auto mooneye = root / "test-roms" / "mooneye" / "mts-20260714-0944-31510e1";

    // PPU mid-frame, DMG and CGB colour, MBC1 banking, APU, timers, DMA,
    // OAM bug, MBC5 and HDMA-capable CGB code. Split points are odd so the
    // state is taken mid-instruction, mid-line and mid-DMA.
    struct determinism_spec {
        std::filesystem::path rom;
        preference model;
        std::uint64_t split;   // T-cycles emulator A runs before saving
        std::uint64_t perturb; // T-cycles emulator B runs before loading
        std::uint64_t after;   // T-cycles both run after the load
    };
    const auto determinism_cases = std::to_array<determinism_spec>({
        {external / "dmg-acid2.gb", preference::dmg, 1'234'567, 777'777, 2'000'000},
        {external / "cgb-acid2.gbc", preference::cgb, 1'234'567, 777'777, 2'000'000},
        {external / "mealybug-roms" / "m3_scx_low_3_bits.gb", preference::dmg, 2'345'679, 123'457, 1'500'000},
        {external / "mealybug-roms" / "m3_scy_change2.gb", preference::cgb, 2'345'679, 123'457, 1'500'000},
        {blargg / "cpu_instrs" / "cpu_instrs.gb", preference::dmg, 9'876'543, 1'111'111, 6'000'000},
        {blargg / "cpu_instrs" / "cpu_instrs.gb", preference::cgb, 9'876'543, 1'111'111, 6'000'000},
        {blargg / "dmg_sound" / "dmg_sound.gb", preference::dmg, 5'555'557, 2'222'223, 4'000'000},
        {blargg / "cgb_sound" / "cgb_sound.gb", preference::cgb, 5'555'557, 2'222'223, 4'000'000},
        {blargg / "oam_bug" / "oam_bug.gb", preference::dmg, 3'333'331, 1'000'003, 3'000'000},
        {blargg / "interrupt_time" / "interrupt_time.gb", preference::cgb, 1'000'001, 500'001, 2'000'000},
        {mooneye / "acceptance" / "oam_dma_timing.gb", preference::dmg, 400'001, 100'003, 1'000'000},
        {mooneye / "emulator-only" / "mbc5" / "rom_8Mb.gb", preference::cgb, 600'001, 100'003, 1'000'000},
        {mooneye / "emulator-only" / "mbc1" / "ram_256kb.gb", preference::dmg, 600'001, 100'003, 1'000'000},
        {mooneye / "emulator-only" / "mbc2" / "ram.gb", preference::dmg, 600'001, 100'003, 1'000'000},
    });
    for (const auto& spec : determinism_cases) {
        determinism_case(spec.rom, spec.model, spec.split, spec.perturb, spec.after);
    }

    rejection_cases(external / "dmg-acid2.gb", external / "cgb-acid2.gbc");

    if (failures() != 0) {
        std::println(stderr, "{} save-state check(s) failed", failures());
        return 1;
    }
    std::println("all save-state checks passed");
    return 0;
}
} // namespace save_state


int run(const int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    const std::string_view suite{argv[1]};
    if (suite == "cpu") {
        return cpu::run();
    }
    if (suite == "hardware") {
        return hardware::run();
    }
    if (suite == "emulator") {
        return emulator::run();
    }
    if (suite == "save_state") {
        return save_state::run();
    }
    return 2;
}

int main(const int argc, char** argv) {
    return run(argc, argv);
}
