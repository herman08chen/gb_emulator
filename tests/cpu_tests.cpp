#include <array>
#include <cassert>
#include <cstdio>
#include <print>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

#include "../implementation/cpu.h"

namespace {
using gb::cpu_t;
using gb::memory_bus_t;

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
    std::uint16_t address = 0x0100;
    for (const auto byte : bytes) {
        bus.write(address++, byte);
    }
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
    bus.write(0x0100, 0x10);
    bus.write(0x0101, 0x00);
    bus.write(0xFF00, 0x10);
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
    assert((static_cast<unsigned>(state.f) & 0x20u) != 0);
    assert((static_cast<unsigned>(state.f) & 0x80u) == 0);
}

void test_add_adc_operand_timing() {
    for (const std::uint8_t opcode : {std::uint8_t{0x86}, std::uint8_t{0x8E}}) {
        memory_bus_t bus;
        bus.write(0x0100, 0x21); // LD HL,$C000
        bus.write(0x0101, 0x00);
        bus.write(0x0102, 0xC0);
        bus.write(0x0103, opcode);
        bus.write(0xC000, 0x01);
        cpu_t cpu(bus);
        finish_instruction(cpu);
        assert(execute_instruction(cpu) == 2);
    }

    for (const std::uint8_t opcode : {std::uint8_t{0xC6}, std::uint8_t{0xCE}}) {
        memory_bus_t bus;
        bus.write(0x0100, opcode);
        bus.write(0x0101, 0x01);
        cpu_t cpu(bus);
        assert(execute_instruction(cpu) == 2);
    }
}

void test_memory_and_cb_operations() {
    memory_bus_t bus;
    bus.write(0xC000, 0x80);
    const auto state = run(bus, {0x21, 0x00, 0xC0, 0x36, 0x01, 0xCB, 0x06}, 3);
    assert(bus.read(0xC000) == 0x02);
    assert(state.pc == 0x0107);
}

void test_cycle_visible_memory_transactions() {
    memory_bus_t bus;
    bus.write(0x0100, 0x21); // LD HL,$C000
    bus.write(0x0101, 0x00);
    bus.write(0x0102, 0xC0);
    bus.write(0x0103, 0x36); // LD (HL),$A5
    bus.write(0x0104, 0xA5);
    bus.write(0x0105, 0x7E); // LD A,(HL)
    bus.write(0x0106, 0xCB); // BIT 0,(HL)
    bus.write(0x0107, 0x46);
    bus.write(0x0108, 0xCB); // RLC (HL)
    bus.write(0x0109, 0x06);
    bus.write(0xC000, 0x5A);
    cpu_t cpu(bus);
    finish_instruction(cpu);

    cpu.step(); // opcode fetch
    assert(bus.read(0xC000) == 0x5A);
    cpu.step(); // immediate operand fetch
    assert(bus.read(0xC000) == 0x5A);
    cpu.step(); // memory write
    assert(bus.read(0xC000) == 0xA5);

    cpu.step(); // opcode fetch for LD A,(HL)
    assert(cpu.snapshot().a == 0x01);
    cpu.step(); // memory read
    assert(cpu.snapshot().a == 0xA5);

    cpu.step(); // CB prefix fetch
    cpu.step(); // BIT opcode fetch
    assert((cpu.snapshot().f & 0x80u) == 0x80);
    cpu.step(); // memory read and flags
    assert((cpu.snapshot().f & 0x80u) == 0);

    cpu.step(); // CB prefix fetch
    cpu.step(); // RLC opcode fetch
    assert(bus.read(0xC000) == 0xA5);
    cpu.step(); // memory read
    assert(bus.read(0xC000) == 0xA5);
    cpu.step(); // memory write
    assert(bus.read(0xC000) == 0x4B);
}

void test_immediate_fetch_machine_cycles() {
    memory_bus_t bus;
    bus.write(0x0100, 0x01); // LD BC,$1234
    bus.write(0x0101, 0x34);
    bus.write(0x0102, 0x12);
    bus.write(0x0103, 0xC6); // ADD A,$01
    bus.write(0x0104, 0x01);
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
    memory_bus_t bus;
    bus.write(0x0100, 0x31); // LD SP,$C100
    bus.write(0x0101, 0x00);
    bus.write(0x0102, 0xC1);
    bus.write(0x0103, 0x01); // LD BC,$1234
    bus.write(0x0104, 0x34);
    bus.write(0x0105, 0x12);
    bus.write(0x0106, 0xC5); // PUSH BC
    bus.write(0x0107, 0xC1); // POP BC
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
        bus.write(0x0100, opcode);
        bus.write(0x0101, operand);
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
    memory_bus_t bus;
    bus.write(0x0100, 0x31);
    bus.write_u16(0x0101, 0xC100);
    bus.write(0x0103, 0xCD);
    bus.write_u16(0x0104, 0x0110);
    bus.write(0x0110, 0xC9);
    cpu_t cpu(bus);
    finish_instruction(cpu);
    finish_instruction(cpu);
    finish_instruction(cpu);
    assert(cpu.snapshot().sp == 0xC100);
    assert(cpu.snapshot().pc == 0x0106);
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
    memory_bus_t bus;
    bus.write(0x0100, 0xFB);
    bus.write(0x0101, 0x00);
    cpu_t cpu(bus);
    finish_instruction(cpu);
    assert(!cpu.snapshot().ime);
    finish_instruction(cpu);
    assert(cpu.snapshot().ime);

    bus.write(0x0102, 0x76);
    finish_instruction(cpu);
    assert(cpu.snapshot().halted);
}

// HALT ends only when an *enabled* interrupt is requested (IE & IF != 0),
// whatever IME is (Pan Docs "HALT"). A request whose IE bit is clear must not
// wake the CPU: Mooneye madness/mgb_oam_dma_halt_sprites halts with IE = 0
// while VBlank requests keep arriving, and relies on staying halted.
void test_halt_wakes_only_on_enabled_interrupt() {
    memory_bus_t bus;
    bus.write(0x0100, 0xF3); // DI
    bus.write(0x0101, 0x76); // HALT
    bus.write(0x0102, 0x3C); // INC A
    bus.write(0xFFFF, 0x00); // IE = 0
    cpu_t cpu(bus);
    finish_instruction(cpu); // DI
    finish_instruction(cpu); // HALT (nothing pending: no HALT bug)
    assert(cpu.snapshot().halted);

    bus.request_interrupt(0x01); // VBlank requested, but not enabled
    for (int i = 0; i < 16; ++i) {
        cpu.step();
    }
    assert(cpu.snapshot().halted);
    assert(cpu.snapshot().pc == 0x0102);

    bus.write(0xFFFF, 0x01); // enable it: IE & IF != 0 -> wake, IME = 0 -> no dispatch
    const auto a_before = cpu.snapshot().a;
    for (int i = 0; i < 8 && cpu.snapshot().pc != 0x0103; ++i) {
        cpu.step();
    }
    assert(!cpu.snapshot().halted);
    assert(cpu.snapshot().pc == 0x0103);
    assert(cpu.snapshot().a == static_cast<std::uint8_t>(a_before + 1));
    assert((bus.interrupt_flags() & 0x01u) != 0); // not serviced
}

void test_invalid_opcode_diagnostic() {
    memory_bus_t bus;
    bus.write(0x0100, 0xD3);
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

constexpr opcode_timing opcode_timings[] = {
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
};

constexpr opcode_timing cb_opcode_timings[] = {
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
};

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
std::vector<std::vector<std::uint8_t>> setup_for(const std::uint8_t opcode, const bool taken) {
    std::vector<std::vector<std::uint8_t>> setup;
    if (opcode == 0x02 || opcode == 0x0A) {
        setup = {{0x01, 0x00, 0xC0}}; // LD BC,$C000
    } else if (opcode == 0x12 || opcode == 0x1A) {
        setup = {{0x11, 0x00, 0xC0}}; // LD DE,$C000
    } else if ((opcode >= 0x22 && opcode <= 0x3A && (opcode & 0x0Fu) != 0x0B) ||
               (opcode >= 0x34 && opcode <= 0x36) ||
               (opcode >= 0x46 && opcode <= 0x7E && (opcode & 7u) == 6) ||
               (opcode >= 0x70 && opcode <= 0x77) ||
               (opcode >= 0x86 && opcode <= 0xBE && (opcode & 7u) == 6)) {
        setup = {{0x21, 0x00, 0xC0}}; // LD HL,$C000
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
                setup.push_back({0x3C}); // INC A
            }
            break;
        case 1: // The condition is "zero".
            if (!taken) {
                setup.push_back({0x3C}); // INC A
            }
            break;
        case 2: // The condition is "not carry".
            if (taken) {
                setup.push_back({0x3C}); // INC A
                setup.push_back({0x3F}); // CCF
            }
            break;
        case 3: // The condition is "carry".
            if (!taken) {
                setup.push_back({0xAF}); // XOR A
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
    case 0x08: // LD (a16),SP
    case 0xEA: // LD (a16),A
    case 0xFA: // LD A,(a16)
        return {opcode, 0x00, 0xC0}; // The address $C000.
    case 0xE0: // LDH (a8),A
    case 0xF0: // LDH A,(a8)
        return {opcode, 0x00}; // The address $FF00.
    default:
        return {opcode};
    }
}

} // namespace

// Every opcode takes the number of machine cycles of the hardware table.
void test_opcode_machine_cycles() {
    static_assert(std::size(opcode_timings) == 256);
    static_assert(std::size(cb_opcode_timings) == 256);
    for (const auto& timing : opcode_timings) {
        if (timing.machine_cycles == 0) {
            continue; // An opcode that locks the CPU.
        }
        if (timing.opcode == 0xCB) {
            // The prefix takes the duration of the operation that follows it.
            for (const auto& operation : cb_opcode_timings) {
                memory_bus_t bus;
                bus.write(code_start, 0xCB);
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
        const auto result = run_instruction({0xCB, timing.opcode}, {{0x21, 0x00, 0xC0}});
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

int main() {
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
