#include <cassert>
#include <cstdint>
#include <vector>

#include "../implementation/cartridge.h"
#include "../implementation/memory_bus.h"

namespace {
std::vector<std::uint8_t> rom(std::uint8_t type, std::uint8_t size_code, unsigned banks) {
    std::vector<std::uint8_t> data(static_cast<std::size_t>(banks) * 0x4000, 0);
    for (unsigned bank = 0; bank < banks; ++bank) {
        data[static_cast<std::size_t>(bank) * 0x4000] = static_cast<std::uint8_t>(bank);
    }
    data[0x147] = type;
    data[0x148] = size_code;
    data[0x149] = type == 0x06 ? 0 : 2;
    return data;
}
} // namespace

int main() {
    gb::memory_bus_t bus(gb::cartridge_t::from_bytes(rom(0x06, 0, 2)));
    bus.write(0x0000, 0x0A);
    bus.write(0xA000, 0xAB);
    assert(bus.read(0xA000) == 0xFB);
    bus.write(0x0100, 2);
    assert(bus.read(0x4000) == 0);

    bus.write(0x8000, 0x12);
    bus.set_ppu_state(3, true);
    assert(bus.read(0x8000) == 0xFF);
    bus.write(0x8000, 0x34);
    assert(bus.read_ppu(0x8000) == 0x12);
    bus.write(0xFF44, 99);
    assert(bus.read(0xFF44) != 99);
    return 0;
}
