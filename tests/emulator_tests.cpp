#include <array>
#include <cassert>

#include "../implementation/emulator.h"

int main() {
    gb::emulator_t emulator;
    emulator.bus().write(0x0100, 0x3E);
    emulator.bus().write(0x0101, 'P');
    emulator.bus().write(0x0102, 0xE0);
    emulator.bus().write(0x0103, 0x01);
    emulator.bus().write(0x0104, 0x3E);
    emulator.bus().write(0x0105, 0x81);
    emulator.bus().write(0x0106, 0xE0);
    emulator.bus().write(0x0107, 0x02);
    gb::emulator_t::run_options options;
    options.max_cycles = 5000;
    options.pass_marker = "P";
    options.fail_marker = "F";
    const auto result = emulator.run_headless(options);
    assert(result == gb::emulator_t::run_result::pass);
    assert(emulator.headless_serial() == "P");

    const auto mooneye_result = [](const std::array<std::uint8_t, 6>& registers) {
        gb::emulator_t test_emulator;
        constexpr std::array<std::uint8_t, 6> load_opcodes{0x06, 0x0E, 0x16, 0x1E, 0x26, 0x2E};
        std::uint16_t address = 0x0100;
        for (std::size_t index = 0; index < registers.size(); ++index) {
            test_emulator.bus().write(address++, load_opcodes[index]);
            test_emulator.bus().write(address++, registers[index]);
        }
        test_emulator.bus().write(address, 0x40); // Mooneye LD B,B result marker.
        gb::emulator_t::run_options test_options;
        test_options.max_cycles = 1000;
        test_options.mooneye_protocol = true;
        return test_emulator.run_headless(test_options);
    };
    assert(mooneye_result({3, 5, 8, 13, 21, 34}) == gb::emulator_t::run_result::pass);
    assert(mooneye_result({0x42, 0x42, 0x42, 0x42, 0x42, 0x42}) ==
           gb::emulator_t::run_result::fail);
    return 0;
}
