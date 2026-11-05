#include <cassert>
#include <cstddef>

#include "../implementation/emulator.h"

int main() {
    gb::emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(0xFF40, 0x91);
    bus.write(0xFF47, 0xE4);
    for (unsigned tile = 0; tile < 16; ++tile) {
        bus.write(static_cast<std::uint16_t>(0x8000 + tile), 0xFF);
        bus.write(static_cast<std::uint16_t>(0x8001 + tile), 0x00);
    }
    emulator.run_cycles(70224);
    assert(bus.read(0xFF44) < 154);
    assert((bus.read(0xFF0F) & 1) != 0);
    assert(emulator.frame().size() == std::size_t{160} * 144);
    assert(emulator.cpu().cycles() == 70224 / 4);
    return 0;
}
