#include <array>
#include <cassert>
#include <string>
#include <vector>

#include "../implementation/emulator.h"

namespace {
// Writes a program that sends `value` through the serial port.
void write_serial_program(gb::emulator_t& emulator, const char value) {
    emulator.bus().write(0x0100, 0x3E); // LD A,value
    emulator.bus().write(0x0101, static_cast<std::uint8_t>(value));
    emulator.bus().write(0x0102, 0xE0); // LDH ($01),A
    emulator.bus().write(0x0103, 0x01);
    emulator.bus().write(0x0104, 0x3E); // LD A,$81
    emulator.bus().write(0x0105, 0x81);
    emulator.bus().write(0x0106, 0xE0); // LDH ($02),A
    emulator.bus().write(0x0107, 0x02);
}
} // namespace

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
        observed_options.max_cycles = 5000;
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

    const auto mooneye_result = [](const std::array<std::uint8_t, 6>& registers) {
        gb::emulator_t test_emulator;
        constexpr std::array<std::uint8_t, 6> load_opcodes{0x06, 0x0E, 0x16, 0x1E, 0x26, 0x2E};
        std::uint16_t address = 0x0100;
        for (std::size_t index = 0; index < registers.size(); ++index) {
            test_emulator.bus().write(address++, load_opcodes.at(index));
            test_emulator.bus().write(address++, registers.at(index));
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
