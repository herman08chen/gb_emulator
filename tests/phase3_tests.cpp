#include <cassert>
#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "../implementation/emulator.h"

namespace {
using gb::cpu_t;
using gb::memory_bus_t;

static_assert(noexcept(std::declval<const memory_bus_t&>().read(std::uint16_t{})));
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

void test_interrupt_priority_and_stack() {
    memory_bus_t bus;
    bus.write(0x0100, 0xFB); // EI
    bus.write(0x0101, 0x00); // IME is enabled after this instruction
    bus.write(0x0040, 0x00);
    bus.write(0xFFFF, 0x1F);
    bus.write(0xFF0F, 0x14); // joypad and timer; timer has priority
    cpu_t cpu(bus);
    finish(cpu);
    finish(cpu);
    finish(cpu);
    assert(cpu.snapshot().pc == 0x0050);
    assert((static_cast<unsigned>(bus.read(0xFF0F)) & 0x04u) == 0);
    assert(bus.read_u16(cpu.snapshot().sp) == 0x0102);
}

void test_interrupt_stack_transactions_are_cycle_visible() {
    memory_bus_t bus;
    bus.write(0x0100, 0xFB); // EI
    bus.write(0x0101, 0x00); // IME becomes active after this instruction
    bus.write(0xFFFF, 0x01);
    bus.write(0xFF0F, 0x01);
    cpu_t cpu(bus);
    finish(cpu);
    finish(cpu);
    assert(cpu.snapshot().pc == 0x0102);
    assert(cpu.snapshot().sp == 0xFFFE);

    cpu.step(); // Interrupt acknowledge begins.
    assert(cpu.snapshot().pc == 0x0102 && cpu.snapshot().sp == 0xFFFE);
    cpu.step(); // First internal cycle.
    cpu.step(); // Second internal cycle.
    assert(bus.read(0xFFFD) == 0 && bus.read(0xFFFC) == 0);
    cpu.step(); // Return-address high byte.
    assert(bus.read(0xFFFD) == 0x01 && bus.read(0xFFFC) == 0);
    cpu.step(); // Return-address low byte and vector dispatch.
    assert(bus.read(0xFFFC) == 0x02);
    assert(cpu.snapshot().sp == 0xFFFC && cpu.snapshot().pc == 0x0040);
}

void test_halt_bug() {
    memory_bus_t bus;
    bus.write(0x0100, 0x76); // HALT with IME clear and a pending interrupt
    bus.write(0x0101, 0x04); // INC B
    bus.write(0xFFFF, 0x01);
    bus.write(0xFF0F, 0x01);
    cpu_t cpu(bus);
    finish(cpu);
    finish(cpu);
    assert(cpu.snapshot().b == 1);
    assert(cpu.snapshot().pc == 0x0101);
    assert(!cpu.snapshot().halted);
}

void test_consecutive_ei_enables_interrupts() {
    memory_bus_t bus;
    bus.write(0x0100, 0xFB); // EI
    bus.write(0x0101, 0xFB); // EI
    bus.write(0x0102, 0x00); // Must not execute before the pending interrupt.
    bus.write(0xFFFF, 0x01);
    bus.write(0xFF0F, 0x01);
    cpu_t cpu(bus);

    finish(cpu);
    assert(!cpu.snapshot().ime);
    finish(cpu);
    assert(cpu.snapshot().ime);
    finish(cpu);
    assert(cpu.snapshot().pc == 0x0040);
}

void test_timer_and_divider() {
    memory_bus_t bus;
    bus.write(0xFF06, 0x42);
    bus.write(0xFF05, 0xFF);
    bus.write(0xFF07, 0x05); // enabled, 16-cycle input
    for (unsigned i = 0; i < 20; ++i) {
        bus.tick();
    }
    assert(bus.read(0xFF05) == 0x42);
    assert((static_cast<unsigned>(bus.read(0xFF0F)) & 0x04u) != 0);
    bus.write(0xFF04, 0xFF);
    assert(bus.read(0xFF04) == 0);

    bus.write(0xFF05, 0);
    bus.write(0xFF07, 0x05);
    for (unsigned i = 0; i < 8; ++i) {
        bus.tick();
    }
    const auto before_tac = bus.read(0xFF05);
    bus.write(0xFF07, 0);
    assert(bus.read(0xFF05) == static_cast<std::uint8_t>(before_tac + 1));
}

void test_timer_overflow_reload_phase() {
    memory_bus_t bus;
    bus.write(0xFF06, 0x42);
    bus.write(0xFF05, 0xFF);
    bus.write(0xFF07, 0x05); // Enabled, falling edge of divider bit 3 every 16 T-cycles.
    for (unsigned cycle = 0; cycle < 16; ++cycle) {
        bus.tick();
    }
    assert(bus.read(0xFF05) == 0x00);
    assert((static_cast<unsigned>(bus.read(0xFF0F)) & 0x04u) == 0);

    // The interrupt request reaches IF two T-cycles before TMA is reloaded
    // (four T-cycles after the overflow). A running CPU samples IF only at
    // the end of the machine cycle and cannot tell the difference; a halted
    // CPU samples it two T-cycles into the machine cycle.
    bus.tick();
    assert((static_cast<unsigned>(bus.read(0xFF0F)) & 0x04u) == 0);
    bus.tick();
    assert(bus.read(0xFF05) == 0x00);
    assert((static_cast<unsigned>(bus.read(0xFF0F)) & 0x04u) != 0);

    bus.tick();
    assert(bus.read(0xFF05) == 0x00);
    bus.tick();
    assert(bus.read(0xFF05) == 0x42);
    assert((static_cast<unsigned>(bus.read(0xFF0F)) & 0x04u) != 0);
}

void test_timer_writes_during_reload_cycle() {
    memory_bus_t tima_bus;
    tima_bus.write(0xFF06, 0x42);
    tima_bus.write(0xFF05, 0xFF);
    tima_bus.write(0xFF07, 0x05);
    tima_bus.tick(19); // Overflow occurred; reload is the next T-cycle.
    assert(tima_bus.read(0xFF05) == 0);
    tima_bus.tick();
    tima_bus.write(0xFF05, 0x7F); // TIMA write is ignored on the reload cycle.
    assert(tima_bus.read(0xFF05) == 0x42);

    memory_bus_t tma_bus;
    tma_bus.write(0xFF06, 0x42);
    tma_bus.write(0xFF05, 0xFF);
    tma_bus.write(0xFF07, 0x05);
    tma_bus.tick(19);
    tma_bus.tick();
    tma_bus.write(0xFF06, 0x7F); // Reload-cycle TMA write also updates TIMA.
    assert(tma_bus.read(0xFF05) == 0x7F);
    tma_bus.tick();
    tma_bus.write(0xFF06, 0x55); // After the reload cycle only TMA changes.
    assert(tma_bus.read(0xFF05) == 0x7F);
}

void test_dma_and_cpu_restriction() {
    memory_bus_t bus;
    for (unsigned i = 0; i < 0xA0; ++i) {
        bus.write(static_cast<std::uint16_t>(0xC000 + i), static_cast<std::uint8_t>(i));
    }
    bus.write(0xFF46, 0xC0);
    assert(!bus.dma_active()); // DMA has a two-M-cycle startup delay.
    assert(bus.read(0xC000) == 0);
    bus.write(0xFF80, 0x5A);
    bus.tick(4);
    assert(!bus.dma_active());
    assert(bus.read(0xC000) == 0);
    bus.tick(4);
    assert(bus.dma_active());
    assert(bus.read(0xC000) == 0xFF);
    for (unsigned i = 0; i < (0xA0 * 4) - 1; ++i) {
        bus.tick();
    }
    assert(bus.dma_active());
    bus.tick();
    assert(!bus.dma_active());
    assert(bus.read(0xFE00) == 0);
    assert(bus.read(0xFE9F) == 0x9F);
    assert(bus.read(0xFF80) == 0x5A);
}

void test_dma_restart_waits_for_startup_phase() {
    memory_bus_t bus;
    bus.write(0xC000, 0x11);
    bus.write(0xC100, 0x22);
    bus.write(0xFF46, 0xC0);
    bus.tick(8);
    assert(bus.dma_active());
    bus.tick(100);

    bus.write(0xFF46, 0xC1);
    assert(bus.dma_active());
    bus.tick(7);
    assert(bus.dma_active());
    bus.tick(); // The replacement transfer starts at the two-M-cycle boundary.
    assert(bus.dma_active());
    bus.tick((0xA0 * 4) - 1);
    assert(bus.dma_active());
    bus.tick();
    assert(!bus.dma_active());
    assert(bus.read(0xFE00) == 0x22);
}

void test_dma_locks_only_its_source_bus_and_oam() {
    memory_bus_t bus;
    bus.write(0x8000, 0x81);
    bus.write(0xC000, 0xC1);
    bus.write(0xFF46, 0x80);
    bus.tick(8);
    assert(bus.dma_active());
    assert(bus.read(0x8000) == 0xFF);
    assert(bus.read(0xFE00) == 0xFF);
    assert(bus.read(0xC000) == 0xC1);
    bus.write(0xC000, 0xC2);
    assert(bus.read(0xC000) == 0xC2);

    bus.reset();
    bus.write(0x8000, 0x81);
    bus.write(0xC000, 0xC1);
    bus.write(0xFF46, 0xC0);
    bus.tick(8);
    assert(bus.dma_active());
    assert(bus.read(0xC000) == 0xFF);
    assert(bus.read(0x8000) == 0x81);
    assert(bus.read(0xFE00) == 0xFF);
}

void test_joypad_and_serial() {
    memory_bus_t bus;
    bus.write(0xFF00, 0x10); // select button keys
    bus.set_button(memory_bus_t::button::a, true);
    assert((static_cast<unsigned>(bus.read(0xFF00)) & 0x01u) == 0);
    assert((static_cast<unsigned>(bus.read(0xFF0F)) & 0x10u) != 0);
    bus.write(0xFF01, 'X');
    bus.write(0xFF02, 0x81);
    assert(bus.take_serial_output().empty());
    for (unsigned i = 0; i < 4095; ++i) {
        bus.tick();
    }
    assert(bus.take_serial_output().empty());
    bus.tick();
    assert(bus.take_serial_output() == "X");
    assert((static_cast<unsigned>(bus.read(0xFF0F)) & 0x08u) != 0);
}
} // namespace

int main() {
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
}
