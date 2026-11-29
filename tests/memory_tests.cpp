#include <algorithm>
#include <cassert>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "../implementation/cartridge.h"
#include "../implementation/memory_bus.h"

namespace {
using gb::cartridge_t;
using gb::memory_bus_t;

std::vector<std::uint8_t> make_rom(const std::uint8_t type, const std::uint8_t rom_size_code,
                                   const std::uint8_t ram_size_code, const unsigned banks) {
    std::vector<std::uint8_t> rom(static_cast<std::size_t>(banks) * 0x4000, 0);
    for (unsigned bank = 0; bank < banks; ++bank) {
        std::fill_n(rom.begin() + (static_cast<std::ptrdiff_t>(bank) * 0x4000), 0x4000,
                    static_cast<std::uint8_t>(bank));
    }
    rom.at(0x147) = type;
    rom.at(0x148) = rom_size_code;
    rom.at(0x149) = ram_size_code;
    return rom;
}

void test_address_map() {
    memory_bus_t bus;
    bus.write(0x0100, 0xAB);
    assert(bus.read(0x0100) == 0xAB);
    bus.write_ppu(0x0200, 0xCD);
    assert(bus.read_ppu(0x0200) == 0xCD);
    bus.write(0x8000, 0x12);
    assert(bus.read(0x8000) == 0x12);
    bus.write(0xC000, 0x34);
    assert(bus.read(0xE000) == 0x34);
    bus.write(0xE001, 0x56);
    assert(bus.read(0xC001) == 0x56);
    bus.write(0xFE00, 0x78);
    assert(bus.read(0xFE00) == 0x78);
    bus.write(0xFEA0, 0x9A);
    assert(bus.read(0xFEA0) == 0xFF);
    bus.write(0xFF80, 0xBC);
    assert(bus.read(0xFF80) == 0xBC);
    bus.write(0xFFFF, 0xDE);
    assert(bus.read(0xFFFF) == 0xDE);
}

void test_boot_rom_mapping() {
    memory_bus_t bus;
    bus.write(0x0000, 0x11);
    std::vector<std::uint8_t> boot(0x100, 0x22);
    bus.set_boot_rom(boot);
    assert(bus.boot_rom_enabled());
    assert(bus.read(0x0000) == 0x22);
    bus.write(0xFF50, 1);
    assert(!bus.boot_rom_enabled());
    assert(bus.read(0x0000) == 0x11);
}

void test_io_registers() {
    memory_bus_t bus;
    bus.write(0xFF00, 0x30);
    assert(bus.read(0xFF00) == 0xFF);
    bus.write(0xFF04, 0xAA);
    assert(bus.read(0xFF04) == 0);
    bus.write(0xFF0F, 0xFF);
    assert(bus.read(0xFF0F) == 0xFF);
    bus.write(0xFF03, 0x12);
    assert(bus.read(0xFF03) == 0xFF);
    bus.write(0xFF4C, 0x12);
    assert(bus.read(0xFF4C) == 0xFF);
}

void test_rom_only_and_mbc1() {
    auto rom = cartridge_t::from_bytes(make_rom(0x00, 0x01, 0x00, 2));
    memory_bus_t bus(std::move(rom));
    assert(bus.read(0x0100) == 0);
    assert(bus.read(0x4000) == 1);

    rom = cartridge_t::from_bytes(make_rom(0x03, 0x02, 0x03, 8));
    bus.insert_cartridge(std::move(rom));
    assert(bus.read(0x4000) == 1);
    bus.write(0x2000, 2);
    assert(bus.read(0x4000) == 2);
    bus.write(0x0000, 0x0A);
    bus.write(0xA000, 0x5A);
    assert(bus.read(0xA000) == 0x5A);
}

void test_mbc3_and_mbc5() {
    auto rom = cartridge_t::from_bytes(make_rom(0x10, 0x02, 0x03, 8));
    memory_bus_t bus(std::move(rom));
    bus.write(0x0000, 0x0A);
    bus.write(0x2000, 3);
    assert(bus.read(0x4000) == 3);
    bus.write(0x4000, 0x08);
    bus.write(0xA000, 0x2A);
    // RTC reads come from the latched copy: a write is visible only after
    // the next latch (Mealybug Tearoom mbc3_rtc).
    bus.write(0x6000, 0);
    bus.write(0x6000, 1);
    assert(bus.read(0xA000) == 0x2A);
    bus.write(0xA000, 0x37);
    bus.write(0x6000, 0);
    bus.write(0x6000, 1);
    assert(bus.read(0xA000) == 0x37);

    bus.insert_cartridge(cartridge_t::from_bytes(make_rom(0x1B, 0x03, 0x03, 16)));
    bus.write(0x0000, 0x0A);
    bus.write(0x2000, 5);
    assert(bus.read(0x4000) == 5);
    bus.write(0x4000, 1);
    bus.write(0xA000, 0xA5);
    assert(bus.read(0xA000) == 0xA5);
}
// The serial observer contract (AUD-CPP-005): the bus copies the callable,
// the captured context belongs to the caller, and registration, replacement
// and clearing are all defined.

// Starts a serial transfer of `value` and returns the number of T-cycles the
// transfer takes. The ROM test suites use SC = 0x81 (transfer start plus the
// external clock bit), which is the convention the emulator implements.
void start_serial(memory_bus_t& bus, const std::uint8_t value) {
    bus.write(0xFF01, value);
    bus.write(0xFF02, 0x81);
}

void test_serial_observer_receives_bytes() {
    memory_bus_t bus;
    std::vector<char> received;
    bus.set_serial_output_callback([&received](const char byte) { received.push_back(byte); });
    assert(bus.serial_output_callback_registered());

    start_serial(bus, 'A');
    bus.tick(4096);
    assert((received == std::vector<char>{'A'}));
    // The serial byte buffer keeps working next to the observer.
    assert(bus.take_serial_output() == "A");

    start_serial(bus, 'B');
    bus.tick(4096);
    assert((received == std::vector<char>{'A', 'B'}));
    assert(bus.take_serial_output() == "B");
}

void test_serial_observer_preserves_order() {
    memory_bus_t bus;
    std::string received;
    bus.set_serial_output_callback([&received](const char byte) { received.push_back(byte); });
    for (const char value : std::string{"mooneye"}) {
        start_serial(bus, static_cast<std::uint8_t>(value));
        bus.tick(4096);
    }
    assert(received == "mooneye");
    assert(bus.take_serial_output() == "mooneye");
}

void test_serial_observer_without_registration_is_safe() {
    memory_bus_t bus;
    assert(!bus.serial_output_callback_registered());
    start_serial(bus, 'x');
    bus.tick(4096);
    // Without an observer the byte is only buffered.
    assert(bus.take_serial_output() == "x");
}

void test_serial_observer_clearing_and_replacement() {
    memory_bus_t bus;
    std::vector<char> first;
    std::vector<char> second;
    bus.set_serial_output_callback([&first](const char byte) { first.push_back(byte); });

    start_serial(bus, '1');
    bus.tick(4096);
    assert((first == std::vector<char>{'1'}));

    // Replacing the observer redirects the notifications.
    bus.set_serial_output_callback([&second](const char byte) { second.push_back(byte); });
    start_serial(bus, '2');
    bus.tick(4096);
    assert((first == std::vector<char>{'1'}));
    assert((second == std::vector<char>{'2'}));

    // Clearing the observer stops the notifications.
    bus.clear_serial_output_callback();
    assert(!bus.serial_output_callback_registered());
    start_serial(bus, '3');
    bus.tick(4096);
    assert((first == std::vector<char>{'1'}));
    assert((second == std::vector<char>{'2'}));
    // The byte is still buffered when no observer is registered.
    assert(bus.take_serial_output() == "123");
}

void test_serial_observer_context_is_passed() {
    memory_bus_t bus;
    // The captured context is the caller's; the bus only copies the callable.
    struct context {
        std::vector<char> bytes;
        int calls = 0;
    };
    auto ctx = std::make_shared<context>();
    bus.set_serial_output_callback([ctx](const char byte) {
        ctx->bytes.push_back(byte);
        ++ctx->calls;
    });
    start_serial(bus, 'z');
    bus.tick(4096);
    assert(ctx->calls == 1);
    assert((ctx->bytes == std::vector<char>{'z'}));
}

void test_serial_observer_may_replace_itself() {
    memory_bus_t bus;
    std::vector<char> received;
    // The captured context is owned by the callable; the bus copies the
    // callable before calling it, so replacing the observer from inside the
    // callback cannot invalidate the context of the running call.
    bus.set_serial_output_callback(
        [&bus, &received, tag = std::string("keep")](const char byte) {
            received.push_back(byte);
            // Replacing the observer from inside the callback must not
            // invalidate the call that is currently running.
            bus.set_serial_output_callback([](const char) {});
            received.push_back(tag.front());
        });
    start_serial(bus, 'q');
    bus.tick(4096);
    assert((received == std::vector<char>{'q', 'k'}));
    start_serial(bus, 'r');
    bus.tick(4096);
    // The replacement observer is in place, so the second byte is not
    // delivered to the original observer.
    assert((received == std::vector<char>{'q', 'k'}));
}

void test_serial_observer_timing_is_unchanged() {
    memory_bus_t bus;
    unsigned completed_at = 0;
    unsigned ticks = 0;
    bus.set_serial_output_callback([&](const char) { completed_at = ticks; });
    start_serial(bus, 'k');
    while (completed_at == 0 && ticks < 8192) {
        ++ticks;
        bus.tick(1);
    }
    // The byte completes after eight bits of 512 T-cycles, in the T-cycle in
    // which the eighth bit is transferred.
    assert(completed_at == 4096);
}
} // namespace

int main() {
    test_address_map();
    test_boot_rom_mapping();
    test_io_registers();
    test_rom_only_and_mbc1();
    test_mbc3_and_mbc5();
    test_serial_observer_receives_bytes();
    test_serial_observer_preserves_order();
    test_serial_observer_without_registration_is_safe();
    test_serial_observer_clearing_and_replacement();
    test_serial_observer_context_is_passed();
    test_serial_observer_may_replace_itself();
    test_serial_observer_timing_is_unchanged();
}
