#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>

#include "../implementation/cpu.h"

namespace {
using gb::cpu_t;
using gb::memory_bus_t;

void finish_instruction(cpu_t& cpu) {
    do {
        cpu.step();
    } while (cpu.remaining_cycles() != 0);
}

unsigned execute_instruction(cpu_t& cpu) {
    unsigned cycles = 0;
    do {
        cpu.step();
        ++cycles;
    } while (cpu.remaining_cycles() != 0);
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
    assert((state.f & 0x20) != 0);
    assert((state.f & 0x80) == 0);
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
    assert((cpu.snapshot().f & 0x80) == 0x80);
    cpu.step(); // memory read and flags
    assert((cpu.snapshot().f & 0x80) == 0);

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
    assert((state.f & 0x10) == 0);
    assert((state.f & 0x40) == 0 && (state.f & 0x20) == 0);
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

void test_invalid_opcode_diagnostic() {
    memory_bus_t bus;
    bus.write(0x0100, 0xD3);
    cpu_t cpu(bus);
    bool reported = false;
    try {
        cpu.step();
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        reported = message.find("0xD3") != std::string::npos &&
                   message.find("0x0100") != std::string::npos &&
                   message.find("AF=0x01B0") != std::string::npos;
    }
    assert(reported);
}
} // namespace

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
    test_stop_wake();
    test_invalid_opcode_diagnostic();
    return 0;
}
