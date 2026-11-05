#include <algorithm>
#include <cassert>
#include <cstdint>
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
        std::fill_n(rom.begin() + static_cast<std::ptrdiff_t>(bank * 0x4000), 0x4000,
                    static_cast<std::uint8_t>(bank));
    }
    rom[0x147] = type;
    rom[0x148] = rom_size_code;
    rom[0x149] = ram_size_code;
    return rom;
}

void test_address_map() {
    memory_bus_t bus;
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
} // namespace

int main() {
    test_address_map();
    test_boot_rom_mapping();
    test_io_registers();
    test_rom_only_and_mbc1();
    test_mbc3_and_mbc5();
}
