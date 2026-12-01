// Consolidated test suites. Pass one suite name to run a group in isolation.
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <print>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "../frontend_sdl.h"
#include "../implementation/apu.h"
#include "../implementation/audio_output.h"
#include "../implementation/bit_util.h"
#include "../implementation/byte_io.h"
#include "../implementation/cartridge.h"
#include "../implementation/cgb_compat_palettes.h"
#include "../implementation/cpu.h"
#include "../implementation/emulator.h"
#include "../implementation/hardware.h"
#include "../implementation/memory_bus.h"

namespace apu {
namespace {
using gb::apu_t;
namespace io = gb::io;
namespace nr51 = gb::nr51;
namespace nr52 = gb::nr52;
namespace nrx4 = gb::nrx4;
using u8 = std::uint8_t;

// The number of T-cycles between two steps of the frame sequencer, and its
// number of steps (Pan Docs, "DIV-APU").
constexpr unsigned frame_sequencer_period = 8192;
constexpr unsigned frame_sequencer_steps = 8;

// The number of steps of the frame sequencer between two length clocks. The
// length counter runs at 256 Hz and the frame sequencer at 512 Hz.
constexpr unsigned frame_sequencer_steps_per_length_clock = 2;

// The sweep is clocked at 128 Hz (every fourth step of the frame sequencer)
// and the envelope at 64 Hz (once per round of the frame sequencer).
constexpr unsigned sweep_clock_period = frame_sequencer_period * 4;
constexpr unsigned envelope_clock_period = frame_sequencer_period * frame_sequencer_steps;

// A sweep period of zero makes the sweep timer count eight steps.
constexpr unsigned sweep_period_zero_steps = 8;

// A few T-cycles past a clock edge of the frame sequencer.
constexpr unsigned edge_margin = 16;

// The length timer of the square and noise channels counts 64 - length data
// steps (Pan Docs, "Sound Channel 1", NR11 bits 0-5).
constexpr unsigned square_length_max = 64;

// T-cycles for `clocks` length clocks.
constexpr unsigned length_clocks(const unsigned clocks) {
    return frame_sequencer_period * frame_sequencer_steps_per_length_clock * clocks;
}

// The NRx1 length data that leaves `steps` steps on the length timer.
constexpr u8 length_data(const unsigned steps) {
    return static_cast<u8>(square_length_max - steps);
}

// NRx2: initial volume 15 without an envelope, which turns the DAC on.
constexpr u8 full_volume_no_envelope = 0xF0;

// NRx4: trigger the channel with its length counter enabled.
constexpr unsigned trigger_with_length = nrx4::trigger | nrx4::length_enable;

// The channel period: the low eight bits in NRx3, the high three in NRx4.
constexpr unsigned period_low_bits = 8;
constexpr unsigned period_max = 0x7FF;

// NR10: the sweep period in bits 4-6, the decrease direction in bit 3 and
// the shift in bits 0-2 (Pan Docs, "FF10 — NR10").
constexpr unsigned sweep_period_position = 4;
constexpr unsigned sweep_decrease = 0x08;
constexpr u8 sweep(const unsigned period, const bool decrease, const unsigned shift) {
    return static_cast<u8>((period << sweep_period_position) | (decrease ? sweep_decrease : 0u) | shift);
}

// NR43: the clock shift of the noise channel in bits 4-7.
constexpr unsigned noise_clock_shift_position = 4;

// The wave channel: (2048 - frequency) 2 MHz clocks per sample, three more
// before the first sample after a trigger. A 2 MHz clock is two T-cycles.
constexpr unsigned wave_timer_base = period_max + 1;
constexpr unsigned wave_trigger_delay = 3;
// NR32 bits 5-6 = 01: the wave plays at full volume.
constexpr u8 wave_full_volume = 0x20;
// On a DMG the CPU reads 0xFF from the wave RAM outside the channel's read.
constexpr u8 wave_ram_blocked = 0xFF;
constexpr std::size_t wave_ram_size = io::wave_ram_end - io::wave_ram_start;

// Wave RAM patterns with every byte distinct.
// distinct_wave avoids 0xFF, the value of a blocked read; wave_ramp holds
// i * 0x11 at index i.
constexpr std::array<u8, wave_ram_size> distinct_wave{
    0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98, 0xA9, 0xBA, 0xCB, 0xDC, 0xED, 0xFE, 0x0F,
};
constexpr std::array<u8, wave_ram_size> wave_ramp{
    0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF,
};

// Runs the APU for the given number of T-cycles.
void run(apu_t& apu, const unsigned cycles) {
    for (unsigned i = 0; i < cycles; ++i) {
        apu.tick();
    }
}

// Whether the channel with the given NR52 status bit is on.
bool channel_on(const apu_t& apu, const unsigned status_bit) {
    return (apu.read(io::nr52) & status_bit) != 0;
}

// Writes the period of channel 1 and triggers it with the length enabled.
void trigger_square1(apu_t& apu, const unsigned period) {
    apu.write(io::nr13, static_cast<u8>(period));
    apu.write(io::nr14, static_cast<u8>(trigger_with_length | (period >> period_low_bits)));
}

void write_wave_ram(apu_t& apu, const std::array<u8, wave_ram_size>& wave) {
    for (std::size_t i = 0; i < wave.size(); ++i) {
        apu.write(static_cast<std::uint16_t>(io::wave_ram_start + i), wave.at(i));
    }
}

// The bits of a sound register that read back as one.
constexpr std::uint8_t NR10_MASK = 0x80;
constexpr std::uint8_t NR11_MASK = 0x3F;
constexpr std::uint8_t NR13_MASK = 0xFF;
constexpr std::uint8_t NR14_MASK = 0xBF;
constexpr std::uint8_t NR21_MASK = 0x3F;
constexpr std::uint8_t NR24_MASK = 0xBF;
constexpr std::uint8_t NR30_MASK = 0x7F;
constexpr std::uint8_t NR31_MASK = 0xFF;
constexpr std::uint8_t NR32_MASK = 0x9F;
constexpr std::uint8_t NR33_MASK = 0xFF;
constexpr std::uint8_t NR34_MASK = 0xBF;
constexpr std::uint8_t NR41_MASK = 0xFF;
constexpr std::uint8_t NR43_MASK = 0x00;
constexpr std::uint8_t NR44_MASK = 0xBF;
constexpr std::uint8_t NR50_MASK = 0x00;
constexpr std::uint8_t NR51_MASK = 0x00;
constexpr std::uint8_t NR52_MASK = 0x70;

// Every sound register reads back the bits that are not used as one.
void test_register_masks() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr10, 0x00);
    apu.write(io::nr11, 0x00);
    apu.write(io::nr13, 0x00);
    apu.write(io::nr14, 0x00);
    apu.write(io::nr21, 0x00);
    apu.write(io::nr24, 0x00);
    apu.write(io::nr30, 0x00);
    apu.write(io::nr31, 0x00);
    apu.write(io::nr32, 0x00);
    apu.write(io::nr33, 0x00);
    apu.write(io::nr34, 0x00);
    apu.write(io::nr41, 0x00);
    apu.write(io::nr43, 0x00);
    apu.write(io::nr44, 0x00);
    apu.write(io::nr50, 0x00);
    apu.write(io::nr51, 0x00);

    assert(apu.read(io::nr10) == NR10_MASK);
    assert(apu.read(io::nr11) == NR11_MASK);
    assert(apu.read(io::nr13) == NR13_MASK);
    assert(apu.read(io::nr14) == NR14_MASK);
    assert(apu.read(io::nr21) == NR21_MASK);
    assert(apu.read(io::nr24) == NR24_MASK);
    assert(apu.read(io::nr30) == NR30_MASK);
    assert(apu.read(io::nr31) == NR31_MASK);
    assert(apu.read(io::nr32) == NR32_MASK);
    assert(apu.read(io::nr33) == NR33_MASK);
    assert(apu.read(io::nr34) == NR34_MASK);
    assert(apu.read(io::nr41) == NR41_MASK);
    assert(apu.read(io::nr43) == NR43_MASK);
    assert(apu.read(io::nr44) == NR44_MASK);
    assert(apu.read(io::nr50) == NR50_MASK);
    assert(apu.read(io::nr51) == NR51_MASK);
    // NR52 reports the power bit and the status of the four channels.
    assert(apu.read(io::nr52) == (NR52_MASK | nr52::audio_on));
}

// The length data of the length counters is written into a latch that the
// registers do not show, and it can be written while the APU is off.
void test_length_data_latch() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    // Duty 0 with non-zero length data, so a register that exposed the
    // length bits would read back differently from NR11_MASK.
    constexpr std::uint8_t duty0_with_length_data = 0x21;
    apu.write(io::nr11, duty0_with_length_data);
    // The register itself shows the unused bits, not the length data.
    assert(apu.read(io::nr11) == NR11_MASK);

    // While the APU is off the sound registers ignore writes.
    apu.write(io::nr52, 0x00);
    apu.write(io::nr12, full_volume_no_envelope);
    assert(apu.read(io::nr12) == 0x00);
    // The length data is written anyway.
    apu.write(io::nr11, length_data(1));
    assert(apu.read(io::nr11) == NR11_MASK);
}

// The length data of a length counter that is written while the APU is off
// still loads the counter, and the counter survives the APU being powered off
// and on again.
void test_length_data_loads_the_counter_while_the_apu_is_off() {
    apu_t apu;
    apu.write(io::nr52, 0x00);
    // A length data of one leaves a counter of 63 steps.
    constexpr unsigned steps = square_length_max - 1;
    apu.write(io::nr11, length_data(steps));
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    // Trigger the channel and enable its length counter.
    apu.write(io::nr14, trigger_with_length);

    // The counter of 63 steps is clocked at 256 Hz.
    run(apu, length_clocks(steps - 3));
    assert(channel_on(apu, nr52::ch1_on));
    run(apu, length_clocks(3));
    assert(!channel_on(apu, nr52::ch1_on));
}

// Powering the APU off clears the sound registers but not the wave RAM.
void test_power_off_clears_the_registers() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    constexpr u8 noise_setting = 0x35;
    constexpr u8 first_wave_byte = 0x37;
    constexpr u8 second_wave_byte = 0x38;
    apu.write(io::nr43, noise_setting);
    apu.write(io::wave_ram_start, first_wave_byte);
    apu.write(io::wave_ram_start + 1, second_wave_byte);

    apu.write(io::nr52, 0x00);
    assert(apu.read(io::nr12) == 0x00);
    assert(apu.read(io::nr43) == 0x00);
    assert(apu.read(io::nr52) == NR52_MASK);
    // The wave RAM keeps its contents.
    assert(apu.read(io::wave_ram_start) == first_wave_byte);
    assert(apu.read(io::wave_ram_start + 1) == second_wave_byte);
}

// On DMG hardware the length counters are not affected by the power off: they
// keep their value, they are not clocked while the APU is off and they are
// not reset when it is powered on again.
void test_power_off_keeps_the_length_counters() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr11, length_data(square_length_max)); // A length of zero loads the maximum length.
    apu.write(io::nr14, trigger_with_length); // Trigger the channel and enable its length.
    constexpr unsigned steps_before_power_off = 3;
    run(apu, length_clocks(steps_before_power_off));
    apu.write(io::nr52, 0x00);
    // The counter is not clocked while the APU is off.
    run(apu, length_clocks(steps_before_power_off));
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope); // The DAC again.
    // A trigger does not change a counter that is not zero, so the channel
    // runs out of length after the 61 steps that are left.
    apu.write(io::nr14, trigger_with_length);
    constexpr unsigned steps_left = square_length_max - steps_before_power_off;
    run(apu, length_clocks(steps_left - 3));
    assert(channel_on(apu, nr52::ch1_on));
    // A little more than the last three length clocks.
    constexpr unsigned past_the_last_steps = 52'000;
    static_assert(past_the_last_steps > length_clocks(3) && past_the_last_steps < length_clocks(4));
    run(apu, past_the_last_steps);
    assert(!channel_on(apu, nr52::ch1_on));
}

// The length counter is loaded when its register is written and it is clocked
// by the frame sequencer while the length enable is set.
void test_length_counter() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope); // The DAC of the first square channel.
    apu.write(io::nr11, length_data(1)); // A length of one.
    apu.write(io::nr14, nrx4::length_enable); // Enable the length counter.

    // The length counter is clocked at 256 Hz, so it needs two steps of the
    // frame sequencer.
    run(apu, length_clocks(1) + edge_margin);
    // The channel turned off when the length counter reached zero.
    assert(!channel_on(apu, nr52::ch1_on));
}

// A trigger converts a length counter that stands at zero into the maximum
// length again.
void test_trigger_unfreezes_the_length_counter() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr11, length_data(1)); // A length of one.
    apu.write(io::nr14, nrx4::length_enable);
    run(apu, length_clocks(1) + edge_margin);
    assert(!channel_on(apu, nr52::ch1_on));

    // A trigger loads the counter with the maximum length, so the channel
    // stays on for a while.
    apu.write(io::nr14, trigger_with_length);
    assert(channel_on(apu, nr52::ch1_on));
    run(apu, length_clocks(4));
    assert(channel_on(apu, nr52::ch1_on));
}

// A length counter that reached zero keeps its value until a trigger resets
// it to the maximum length. Enabling the length counter again does not clock
// an expired counter.
void test_expired_length_counter_is_not_clocked() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr11, length_data(1)); // A length of one.
    apu.write(io::nr14, nrx4::length_enable); // Enable the counter: it is clocked to zero.
    run(apu, length_clocks(1) + edge_margin);
    assert(!channel_on(apu, nr52::ch1_on));

    // Enabling the counter again does not clock it, so the channel stays off
    // until a trigger resets the counter.
    apu.write(io::nr14, 0x00);
    apu.write(io::nr14, nrx4::length_enable);
    run(apu, length_clocks(4));
    assert(!channel_on(apu, nr52::ch1_on));

    // The trigger resets the counter to the maximum length of 64 steps, which
    // are clocked at 256 Hz.
    apu.write(io::nr14, trigger_with_length);
    assert(channel_on(apu, nr52::ch1_on));
    constexpr unsigned steps_left = 4;
    run(apu, length_clocks(square_length_max - steps_left));
    assert(channel_on(apu, nr52::ch1_on));
    run(apu, length_clocks(2 * steps_left));
    assert(!channel_on(apu, nr52::ch1_on));
}

// Enabling the length counter while the length clock is in its high phase
// clocks the counter immediately. The length clock runs at 256 Hz, so half of
// the phases of the frame sequencer clock the counter.
void test_length_enable_clocks_the_counter() {
    unsigned clocked = 0;
    for (unsigned phase = 0; phase < frame_sequencer_steps; ++phase) {
        apu_t apu;
        apu.write(io::nr52, nr52::audio_on);
        apu.write(io::nr12, full_volume_no_envelope);
        apu.write(io::nr11, length_data(1)); // A length of one.
        // Trigger the channel. The length counter stays disabled, so it is
        // not clocked while the frame sequencer advances.
        apu.write(io::nr14, nrx4::trigger);
        // Wait until the frame sequencer is in the wanted phase.
        run(apu, frame_sequencer_period * phase);
        apu.write(io::nr14, nrx4::length_enable); // Enable the length counter.
        // The counter is clocked to zero at once when the length clock is in
        // its high phase.
        constexpr unsigned settle_cycles = 64; // far less than a frame-sequencer step
        run(apu, settle_cycles);
        if (!channel_on(apu, nr52::ch1_on)) {
            ++clocked;
        }
    }
    assert(clocked == frame_sequencer_steps / frame_sequencer_steps_per_length_clock);
}

// While the wave channel is disabled its RAM can be read and written.
void test_wave_ram_access_while_the_channel_is_disabled() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    constexpr u8 first = 0x42;
    constexpr u8 overwritten = 0x24;
    constexpr u8 second = 0x13;
    apu.write(io::wave_ram_start, first);
    assert(apu.read(io::wave_ram_start) == first);
    apu.write(io::wave_ram_start, overwritten);
    assert(apu.read(io::wave_ram_start) == overwritten);
    apu.write(io::wave_ram_start + 1, second);
    assert(apu.read(io::wave_ram_start + 1) == second);
}

// While the wave channel is running its RAM can only be read in the cycle in
// which the channel reads a sample, and the byte that is read is the one the
// channel reads. Every other cycle reads as $FF.
void test_wave_ram_access_while_the_channel_is_running() {
    const auto& wave = distinct_wave;
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    write_wave_ram(apu, wave);
    apu.write(io::nr30, gb::nr30::dac_on);  // The wave DAC.
    apu.write(io::nr32, wave_full_volume); // The wave output level.
    apu.write(io::nr33, 0x00);
    apu.write(io::nr34, nrx4::trigger | nrx4::period_high_mask); // Trigger the wave channel.
    assert(channel_on(apu, nr52::ch3_on));

    bool saw_wave_byte = false;
    constexpr unsigned observed_cycles = 4096;
    for (unsigned i = 0; i < observed_cycles; ++i) {
        const auto value = apu.read(io::wave_ram_start);
        // Only the byte that the channel reads can be seen, never a byte of
        // another position of the wave RAM.
        assert(value == wave_ram_blocked || std::ranges::find(wave, value) != wave.end());
        saw_wave_byte = saw_wave_byte || value != wave_ram_blocked;
        apu.tick();
    }
    // The channel reads a sample now and then, so the RAM is accessible in
    // some of the cycles.
    assert(saw_wave_byte);
}

// A write to the wave RAM of a running wave channel changes the byte that
// the channel reads, or it is ignored. No other byte of the wave RAM changes.
void test_wave_ram_write_while_the_channel_is_running() {
    const auto& wave = distinct_wave;
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    write_wave_ram(apu, wave);
    apu.write(io::nr30, gb::nr30::dac_on);
    apu.write(io::nr32, wave_full_volume);
    apu.write(io::nr33, 0x00);
    apu.write(io::nr34, nrx4::trigger | nrx4::period_high_mask);

    constexpr u8 written = 0x5A;
    constexpr unsigned write_cycles = 512;
    for (unsigned i = 0; i < write_cycles; ++i) {
        apu.write(io::wave_ram_start, written);
        apu.tick();
    }

    // Turning the DAC off stops the channel and makes the RAM readable again.
    apu.write(io::nr30, 0x00);
    unsigned changed = 0;
    for (unsigned i = 0; i < wave.size(); ++i) {
        const auto value = apu.read(static_cast<std::uint16_t>(io::wave_ram_start + i));
        assert(value == wave.at(i) || value == written);
        changed = changed + (value != wave.at(i) ? 1 : 0);
    }
    // At most the byte that the channel reads was changed.
    assert(changed <= 1);
}

// Starts the wave channel with every wave RAM byte distinct (0x00, 0x11, ...)
// at the given frequency.
void start_wave(apu_t& apu, const unsigned frequency) {
    apu.write(io::nr52, nr52::audio_on);
    write_wave_ram(apu, wave_ramp);
    apu.write(io::nr30, gb::nr30::dac_on);
    apu.write(io::nr33, static_cast<std::uint8_t>(frequency));
    const unsigned period_high = (frequency >> period_low_bits) & nrx4::period_high_mask;
    apu.write(io::nr34, static_cast<std::uint8_t>(nrx4::trigger | period_high));
}

// A wave period of 16 2 MHz clocks (32 T-cycles).
constexpr unsigned wave_period = 16;
constexpr unsigned wave_frequency = wave_timer_base - wave_period;

// A trigger restarts the waveform: the first sample read after a retrigger is
// sample 1 (byte 0), wherever the channel was before (Blargg cgb_sound 12,
// "Timer period or phase resetting"). On a CGB the CPU reads the byte the
// channel is reading from any wave RAM address.
void test_wave_retrigger_restarts_the_waveform() {
    apu_t apu;
    apu.set_cgb(true);
    start_wave(apu, wave_frequency);
    constexpr unsigned periods_into_waveform = 21; // byte 5 or so
    run(apu, 2 * wave_period * periods_into_waveform);
    // Any wave RAM address shows the byte being read; byte 0 is wave_ramp[0].
    constexpr std::uint16_t last_wave_byte = io::wave_ram_end - 1;
    assert(apu.read(last_wave_byte) != wave_ramp.front());
    apu.write(io::nr34, nrx4::trigger | nrx4::period_high_mask); // Retrigger.
    // The first read comes three 2 MHz clocks after a full period.
    run(apu, (2 * (wave_period + wave_trigger_delay)) + 2);
    assert(apu.read(last_wave_byte) == wave_ramp.front());
}

// The wave timer counts 2 MHz clocks: (2048 - frequency) of them per sample,
// plus three before the first sample after a trigger.
void test_wave_timer_period() {
    apu_t apu;
    apu.set_cgb(true);
    start_wave(apu, wave_frequency);
    // The first read (sample 1, byte 0) in 2 MHz clock 16 + 3 = 19, the
    // second (sample 2, byte 1) 16 clocks later, in clock 35.
    run(apu, 2 * (wave_period + wave_trigger_delay + 1)); // clock 20
    assert(apu.read(io::wave_ram_start) == wave_ramp.at(0));
    run(apu, 2 * (wave_period - 2)); // clock 34
    assert(apu.read(io::wave_ram_start) == wave_ramp.at(0));
    run(apu, 2); // clock 35
    assert(apu.read(io::wave_ram_start) == wave_ramp.at(1));
}

// On a DMG the CPU reaches the wave RAM of a running wave channel only in the
// 2 MHz clock in which the channel read a byte; it reads 0xFF otherwise. A CGB
// always reaches the byte being read.
void test_wave_ram_access_window_dmg_and_cgb() {
    for (const bool cgb : {false, true}) {
        apu_t apu;
        apu.set_cgb(cgb);
        start_wave(apu, wave_timer_base - 2); // A read every second 2 MHz clock.
        unsigned blocked = 0;
        unsigned open = 0;
        constexpr unsigned observed_cycles = 64;
        for (unsigned i = 0; i < observed_cycles; ++i) {
            apu.tick();
            (apu.read(io::wave_ram_start) == wave_ram_blocked ? blocked : open) += 1;
        }
        if (cgb) {
            assert(blocked == 0);
        } else {
            // Open in one 2 MHz clock (two T-cycles) out of two.
            constexpr unsigned half = observed_cycles / 2;
            constexpr unsigned tolerance = 4;
            assert(open >= half - tolerance && open <= half + tolerance);
            assert(blocked >= half - tolerance && blocked <= half + tolerance);
            // A write in a blocked clock is ignored as well.
            while (apu.read(io::wave_ram_start) != wave_ram_blocked) {
                apu.tick();
            }
            constexpr u8 ignored_write = 0x5A;
            apu.write(io::wave_ram_start, ignored_write);
            apu.write(io::nr30, 0x00); // Stop the channel: the RAM is plain again.
            for (std::size_t i = 0; i < wave_ramp.size(); ++i) {
                assert(apu.read(static_cast<std::uint16_t>(io::wave_ram_start + i)) == wave_ramp.at(i));
            }
        }
    }
}

// CGB: powering the APU off clears the length counters, and the length
// registers ignore writes while it is off (Blargg cgb_sound 08 and 11). The
// DMG behaviour is test_power_off_keeps_the_length_counters and
// test_length_data_loads_the_counter_while_the_apu_is_off.
void test_cgb_power_off_clears_the_length_counters() {
    apu_t apu;
    apu.set_cgb(true);
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr41, length_data(2)); // A length of 2.
    apu.write(io::nr52, 0x00);
    apu.write(io::nr41, length_data(1)); // Ignored while off.
    apu.write(io::nr52, nr52::audio_on);
    constexpr u8 silent_dac_on = 0x08; // NR42: volume 0, envelope up: the DAC is on
    apu.write(io::nr42, silent_dac_on);
    apu.write(io::nr44, trigger_with_length); // Trigger with the length enabled: 64 steps.
    // Two length clocks would stop a channel with a length of 1 or 2.
    run(apu, length_clocks(3));
    assert(channel_on(apu, nr52::ch4_on));
}

// The sweep of the first square channel calculates on a trigger and disables
// the channel when the calculation overflows.
void test_sweep_overflow_disables_the_channel() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr10, sweep(0, false, 2)); // A shift of two, no period.
    // Trigger with a frequency of $667: $667 + ($667 >> 2) = $800.
    constexpr unsigned period = 0x667;
    static_assert(period + (period >> 2u) > period_max);
    trigger_square1(apu, period);
    // The calculation on the trigger overflows and disables the channel.
    assert(!channel_on(apu, nr52::ch1_on));
}

// A calculation that stays inside the frequency range does not disable the
// channel, but a later calculation that overflows does.
void test_sweep_iteration_disables_the_channel() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr10, sweep(1, false, 1)); // A shift of one, a period of one.
    constexpr unsigned period = 0x555;
    trigger_square1(apu, period);
    // The check of the trigger does not overflow: $555 + ($555 >> 1) = $7FF.
    static_assert(period + (period >> 1u) == period_max);
    assert(channel_on(apu, nr52::ch1_on));
    // The sweep runs at 128 Hz and the next calculation overflows.
    run(apu, 2 * sweep_clock_period);
    assert(!channel_on(apu, nr52::ch1_on));
}

// A trigger with a shift of zero leaves the sweep without a private copy of
// the frequency, so its frequency collapses to zero and it can never overflow
// the channel.
void test_sweep_trigger_with_shift_zero_empties_the_private_copy() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr10, sweep(0, true, 0)); // A shift of zero (decrease direction).
    constexpr unsigned period = 0x3FF;
    trigger_square1(apu, period);
    assert(channel_on(apu, nr52::ch1_on));
    // The sweep works from an empty private copy, so its frequency collapses
    // to zero and it never overflows the channel. The sweep timer of a period
    // of zero counts eight steps, so the first calculation happens at the
    // eighth sweep clock.
    apu.write(io::nr10, sweep(1, false, 1)); // A shift of one.
    run(apu, sweep_clock_period * (sweep_period_zero_steps + 4));
    assert(channel_on(apu, nr52::ch1_on));
}

// With a shift of zero the sweep does not change the frequency, but the
// overflow check uses the live frequency, so the channel is disabled at the
// next sweep clock.
void test_sweep_shift_zero_overflow_check_uses_the_live_frequency() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr10, sweep(1, false, 0)); // A shift of zero, a period of one.
    trigger_square1(apu, period_max);        // Trigger with the maximum frequency.
    // The trigger does not calculate, so the channel is still enabled.
    assert(channel_on(apu, nr52::ch1_on));
    // The sweep runs at 128 Hz and the check of its calculation overflows.
    run(apu, 2 * sweep_clock_period);
    assert(!channel_on(apu, nr52::ch1_on));
}

// The step of the sweep is the shift of the frequency of the trigger: a
// frequency that is written after the trigger does not change the step, but
// the next calculation uses the live frequency.
void test_sweep_step_comes_from_the_frequency_of_the_trigger() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr10, sweep(1, false, 1)); // A shift of one, a period of one.
    constexpr unsigned period = 0x400;
    trigger_square1(apu, period);
    assert(channel_on(apu, nr52::ch1_on));
    // A frequency that is written now does not change the private copy of the
    // frequency or the step of the sweep.
    apu.write(io::nr13, 0x00);
    // The first calculation uses the step of the trigger, $400 >> 1 = $200,
    // so the frequency becomes $600 and the check of the calculation
    // ($600 + ($600 >> 1)) overflows.
    static_assert(period + (period >> 1u) + ((period + (period >> 1u)) >> 1u) > period_max);
    run(apu, sweep_clock_period);
    assert(!channel_on(apu, nr52::ch1_on));
}

// The decrease direction of the sweep subtracts with a two's complement, so
// the frequency wraps around instead of overflowing.
void test_sweep_decrease_wraps_around() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr10, sweep(0, true, 2)); // A shift of two, the decrease direction.
    trigger_square1(apu, 0);                // Trigger with a frequency of zero.
    // The frequency wrapped around and the channel is still on.
    assert(channel_on(apu, nr52::ch1_on));
}

// The sweep works on a private copy of the frequency: a frequency that is
// written after the trigger does not change the sweep.
void test_sweep_uses_a_private_copy_of_the_frequency() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr10, sweep(1, false, 2)); // A shift of two, a period of one.
    constexpr unsigned period = 0x600;
    trigger_square1(apu, period);
    assert(channel_on(apu, nr52::ch1_on));

    // A frequency that is written now is not used by the sweep, which works
    // on the copy it took when the channel was triggered. The copy is $600,
    // so the next calculation ($600 + ($600 >> 2) = $780) is followed by
    // another one that overflows and disables the channel.
    apu.write(io::nr13, static_cast<u8>(period));
    apu.write(io::nr14, static_cast<u8>(period >> period_low_bits));
    // The sweep is clocked at 128 Hz, so the calculations happen within the
    // next four steps of the frame sequencer.
    run(apu, 2 * sweep_clock_period);
    assert(!channel_on(apu, nr52::ch1_on));
}

// A period of zero disables the iterations, but the sweep timer keeps counting
// and counts eight steps, so the calculation happens at the expiry that
// follows the eighth step of the sweep timer once the period is not zero any
// more.
void test_sweep_period_zero_counts_eight_steps() {
    // The sweep is clocked at 128 Hz: every fourth step of the frame
    // sequencer. The first sweep clock after the trigger is the third step.
    const unsigned eighth = (frame_sequencer_period * 3) + ((sweep_period_zero_steps - 1) * sweep_clock_period);
    // Well within one step of the frame sequencer.
    constexpr unsigned margin = 1024;

    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr10, sweep(0, false, 1)); // A shift of one, a period of zero.
    constexpr unsigned period = 0x555;
    trigger_square1(apu, period);
    // The iterations are disabled while the period is zero, so the sweep does
    // not change the frequency and the channel stays on.
    run(apu, eighth - margin);
    assert(channel_on(apu, nr52::ch1_on));

    // A period of one makes the calculation happen at the expiry of the sweep
    // timer, which counts eight steps because the period was zero.
    apu.write(io::nr10, sweep(1, false, 1));
    run(apu, margin / 2);
    assert(channel_on(apu, nr52::ch1_on));
    run(apu, margin);
    assert(!channel_on(apu, nr52::ch1_on));
}

// Leaving the decrease direction repeats the calculation of the decrease
// direction, which disables the channel when it overflows.
void test_leaving_the_decrease_direction_disables_the_channel() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr12, full_volume_no_envelope);
    apu.write(io::nr10, sweep(0, true, 1)); // The decrease direction, a shift of one.
    trigger_square1(apu, 0);                // Trigger with a frequency of zero.
    assert(channel_on(apu, nr52::ch1_on));
    apu.write(io::nr10, sweep(0, false, 1));
    assert(!channel_on(apu, nr52::ch1_on));
}

// The envelope raises or lowers the volume of a channel.
void test_envelope() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    // Channels 1-3 to both outputs.
    apu.write(io::nr51, nr51::ch1_right | nr51::ch2_right | nr51::ch3_right | nr51::ch1_left | nr51::ch2_left |
                            nr51::ch3_left);
    apu.write(io::nr12, full_volume_no_envelope | 1u); // The initial volume of fifteen, a period of one.
    apu.write(io::nr14, nrx4::trigger);                // Trigger the first square channel.

    // The envelope is clocked at 64 Hz, so every eight steps of the frame
    // sequencer.
    run(apu, (envelope_clock_period * 2) + edge_margin);
    const auto samples = apu.take_samples();
    assert(!samples.empty());
    // The volume was raised to its maximum, so the output has the full
    // amplitude of a square channel with an empty duty pattern.
    bool negative = false;
    bool positive = false;
    for (const auto sample : samples) {
        negative = negative || sample < 0;
        positive = positive || sample > 0;
    }
    assert(negative && positive);
}

// NR50 holds the master volume of the two outputs and NR51 routes the
// channels to them.
void test_volume_and_panning() {
    const auto peak = [](apu_t& apu) {
        constexpr unsigned window = 2048;
        run(apu, window);
        const auto samples = apu.take_samples();
        std::int16_t left = 0;
        std::int16_t right = 0;
        for (std::size_t i = 0; i + 1 < samples.size(); i += 2) {
            left = std::max(left, static_cast<std::int16_t>(std::abs(samples.at(i))));
            right = std::max(right, static_cast<std::int16_t>(std::abs(samples.at(i + 1))));
        }
        return std::pair<std::int16_t, std::int16_t>{left, right};
    };

    // The first square channel to the left only.
    // NR50: both outputs at the maximum volume of seven.
    constexpr u8 master_volume_max = 0x77;
    apu_t left;
    left.write(io::nr52, nr52::audio_on);
    left.write(io::nr51, nr51::ch1_left);
    left.write(io::nr50, master_volume_max);
    left.write(io::nr12, full_volume_no_envelope);
    left.write(io::nr14, nrx4::trigger);
    const auto left_only = peak(left);
    assert(left_only.first > 0);
    assert(left_only.second == 0);

    // The first square channel to the right only.
    apu_t right;
    right.write(io::nr52, nr52::audio_on);
    right.write(io::nr51, nr51::ch1_right);
    right.write(io::nr50, master_volume_max);
    right.write(io::nr12, full_volume_no_envelope);
    right.write(io::nr14, nrx4::trigger);
    const auto right_only = peak(right);
    assert(right_only.first == 0);
    assert(right_only.second > 0);

    // The volume of the outputs is in NR50: the lower three bits are the
    // volume of the right output and the next three the volume of the left
    // output. A volume of zero counts as one.
    apu_t quiet;
    quiet.write(io::nr52, nr52::audio_on);
    quiet.write(io::nr51, nr51::ch1_right);
    quiet.write(io::nr50, 0x00);
    quiet.write(io::nr12, full_volume_no_envelope);
    quiet.write(io::nr14, nrx4::trigger);
    const auto quiet_only = peak(quiet);
    assert(quiet_only.second > 0);
    assert(quiet_only.second < right_only.second);
}

// The noise channel emits zero or its volume, never a negative value.
void test_noise_output_is_never_negative() {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr51, nr51::ch4_right); // The noise channel to the right.
    apu.write(io::nr42, full_volume_no_envelope); // The DAC and the initial volume of the noise.
    apu.write(io::nr43, 0x00); // The fastest divisor and a shift of zero.
    apu.write(io::nr44, nrx4::trigger); // Trigger the noise channel.

    constexpr unsigned listen_cycles = 4096;
    run(apu, listen_cycles);
    const auto samples = apu.take_samples();
    assert(!samples.empty());
    for (const auto sample : samples) {
        assert(sample >= 0);
    }
}

// The clock shift of the noise channel is four bits wide. A shift of fourteen
// or fifteen stops the channel from being clocked.
void test_noise_clock_shift_stops_the_channel() {
    const auto changed = [](apu_t& apu) {
        constexpr unsigned listen_cycles = 65536;
        run(apu, listen_cycles);
        const auto samples = apu.take_samples();
        bool high = false;
        bool low = false;
        for (const auto sample : samples) {
            high = high || sample > 0;
            low = low || sample < 0;
        }
        return high != low;
    };

    const auto start_noise = [](apu_t& apu, const unsigned shift) {
        apu.write(io::nr52, nr52::audio_on);
        apu.write(io::nr51, nr51::ch4_right);
        apu.write(io::nr42, full_volume_no_envelope);
        apu.write(io::nr43, static_cast<u8>(shift << noise_clock_shift_position));
        apu.write(io::nr44, nrx4::trigger);
    };

    for (const unsigned shift : {0u, 1u, 2u}) { // A clock shift below fourteen.
        apu_t apu;
        start_noise(apu, shift);
        assert(changed(apu));
    }

    constexpr std::array<unsigned, 2> stopping_shifts{14, 15};
    for (const unsigned shift : stopping_shifts) {
        apu_t apu;
        start_noise(apu, shift);
        assert(!changed(apu));
    }
}

// The noise channel uses a 15 bit shift register whose seventh bit can be used
// as the feedback instead.
// The noise channel's LFSR output, one bit per LFSR clock, read through the
// CGB PCM34 register (channel 4's digital output: its volume or 0).
std::vector<bool> noise_output(const bool short_mode, const std::size_t clocks) {
    apu_t apu;
    apu.write(io::nr52, nr52::audio_on);
    apu.write(io::nr42, full_volume_no_envelope); // DAC on, constant volume
    // Divider code 0 and clock shift 0: the LFSR is clocked every 8 T-cycles
    // (Pan Docs: 262144 Hz / 0.5 = 524288 Hz). Length is disabled, so the
    // channel keeps running.
    constexpr unsigned lfsr_clock_period = 8;
    apu.write(io::nr43, short_mode ? gb::nr43::short_mode : 0u);
    apu.write(io::nr44, nrx4::trigger);
    std::vector<bool> bits;
    bits.reserve(clocks);
    for (std::size_t clock = 0; clock < clocks; ++clock) {
        run(apu, lfsr_clock_period);
        bits.push_back((apu.pcm(true) >> gb::bits_per_nibble) != 0);
    }
    return bits;
}

// Pan Docs' description of the LFSR, written independently of apu_t: it
// starts at 0, bit 15 receives bit 0 XNOR bit 1 (and so does bit 7 in short
// mode), then it shifts right. The channel outputs its volume while bit 0 is
// set.
std::vector<bool> reference_noise_output(const bool short_mode, const std::size_t clocks) {
    constexpr unsigned new_bit = 15;
    constexpr unsigned short_mode_bit = 7;
    unsigned lfsr = 0;
    std::vector<bool> bits;
    bits.reserve(clocks);
    for (std::size_t clock = 0; clock < clocks; ++clock) {
        const unsigned xnor = ~(lfsr ^ (lfsr >> 1u)) & 1u;
        lfsr = (lfsr & ~(1u << new_bit)) | (xnor << new_bit);
        if (short_mode) {
            lfsr = (lfsr & ~(1u << short_mode_bit)) | (xnor << short_mode_bit);
        }
        lfsr >>= 1u;
        bits.push_back((lfsr & 1u) != 0);
    }
    return bits;
}

// Seven-bit (short) mode: NR43 bit 3 shortens the LFSR to 7 bits, so the
// noise repeats every 127 clocks; the 15-bit mode repeats every 32767.
void test_noise_shift_register() {
    constexpr std::size_t short_period = 127;
    constexpr std::size_t long_period = 32'767;

    const auto short_bits = noise_output(true, 2 * short_period);
    assert(short_bits == reference_noise_output(true, short_bits.size()));
    assert(std::equal(short_bits.begin(), short_bits.begin() + short_period, short_bits.begin() + short_period));

    const auto long_bits = noise_output(false, long_period + short_period);
    assert(long_bits == reference_noise_output(false, long_bits.size()));
    // The long sequence does not repeat after 127 clocks, but does after 32767.
    assert(!std::equal(long_bits.begin(), long_bits.begin() + short_period, long_bits.begin() + short_period));
    assert(std::equal(long_bits.begin(), long_bits.begin() + short_period, long_bits.begin() + long_period));
}
} // namespace

int run() {
    test_register_masks();
    test_length_data_latch();
    test_length_data_loads_the_counter_while_the_apu_is_off();
    test_power_off_clears_the_registers();
    test_power_off_keeps_the_length_counters();
    test_length_counter();
    test_trigger_unfreezes_the_length_counter();
    test_expired_length_counter_is_not_clocked();
    test_length_enable_clocks_the_counter();
    test_wave_ram_access_while_the_channel_is_disabled();
    test_wave_ram_access_while_the_channel_is_running();
    test_wave_ram_write_while_the_channel_is_running();
    test_wave_retrigger_restarts_the_waveform();
    test_wave_timer_period();
    test_wave_ram_access_window_dmg_and_cgb();
    test_cgb_power_off_clears_the_length_counters();
    test_sweep_overflow_disables_the_channel();
    test_sweep_iteration_disables_the_channel();
    test_sweep_decrease_wraps_around();
    test_sweep_uses_a_private_copy_of_the_frequency();
    test_sweep_trigger_with_shift_zero_empties_the_private_copy();
    test_sweep_shift_zero_overflow_check_uses_the_live_frequency();
    test_sweep_step_comes_from_the_frequency_of_the_trigger();
    test_sweep_period_zero_counts_eight_steps();
    test_leaving_the_decrease_direction_disables_the_channel();
    test_envelope();
    test_volume_and_panning();
    test_noise_output_is_never_negative();
    test_noise_clock_shift_stops_the_channel();
    test_noise_shift_register();
    return 0;
}
} // namespace apu

namespace audio {
namespace {
using gb::audio_backend_t;
using gb::audio_output_t;
using gb::audio_status_kind;
using gb::emulator_t;

// A deterministic host backend. Every operation can be made to fail so that
// the failure paths of the audio output are exercised without a real device.
class fake_audio_backend_t final : public audio_backend_t {
  public:
    bool open_succeeds{true};
    bool resume_succeeds{true};
    bool queue_succeeds{true};
    std::string failure_message{"fake audio failure"};

    int open_calls{0};
    int resume_calls{0};
    int queue_calls{0};
    int close_calls{0};
    std::vector<std::int16_t> queued;

    bool open(std::string& error) override {
        ++open_calls;
        if (!open_succeeds) {
            error = failure_message;
            return false;
        }
        return true;
    }

    bool resume(std::string& error) override {
        ++resume_calls;
        if (!resume_succeeds) {
            error = failure_message;
            return false;
        }
        return true;
    }

    bool queue(const std::int16_t* samples, const std::size_t count, std::string& error) override {
        ++queue_calls;
        if (!queue_succeeds) {
            error = failure_message;
            return false;
        }
        const std::span<const std::int16_t> batch(samples, count);
        queued.insert(queued.end(), batch.begin(), batch.end());
        return true;
    }

    void close() noexcept override {
        ++close_calls;
    }
};

std::unique_ptr<fake_audio_backend_t> make_backend() {
    return std::make_unique<fake_audio_backend_t>();
}

// Enough T-cycles for the APU to fill a batch of output samples.
constexpr emulator_t::cycles_t sample_batch_cycles = 20'000;

// Switches the LCD and the APU on and routes channel 4 to the left output.
void power_on_audio(emulator_t& emulator) {
    emulator.bus().write(gb::io::lcdc, gb::lcdc::lcd_enable | gb::lcdc::tile_data | gb::lcdc::bg_enable);
    emulator.bus().write(gb::io::nr52, gb::nr52::audio_on);
    emulator.bus().write(gb::io::nr51, gb::nr51::ch4_left);
}

// Audio that was intentionally not initialized stays disabled and never
// touches a backend.
void test_audio_disabled_without_backend() {
    audio_output_t output{nullptr};
    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::disabled);
    assert(!status.audible());
    assert(!output.status().audible());

    // Submitting samples without a device is safe and changes nothing.
    const auto after = output.submit({1, -1, 2, -2});
    assert(after.kind() == audio_status_kind::disabled);
    assert(!after.audible());
    output.close();
    assert(output.status().kind() == audio_status_kind::disabled);
}

// A working backend reports the operational state and receives the samples.
void test_audio_initialization_success() {
    auto backend = make_backend();
    auto* observed = backend.get();
    audio_output_t output{std::move(backend)};

    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::operational);
    assert(status.audible());
    assert(observed->open_calls == 1);
    assert(observed->resume_calls == 1);
    assert(observed->queue_calls == 0);

    const auto after = output.submit({1, -1, 2, -2});
    assert(after.kind() == audio_status_kind::operational);
    assert(observed->queue_calls == 1);
    assert((observed->queued == std::vector<std::int16_t>{1, -1, 2, -2}));

    // Empty submissions do not reach the backend.
    assert(output.submit({}).kind() == audio_status_kind::operational);
    assert(observed->queue_calls == 1);

    // The device is closed exactly once when the output is destroyed.
    output.close();
    assert(observed->close_calls == 1);
}

// A device that cannot be opened is reported as unavailable, with the failing
// operation and the underlying error, and leaves no handle behind.
void test_audio_initialization_failure() {
    auto backend = make_backend();
    auto* observed = backend.get();
    observed->open_succeeds = false;
    observed->failure_message = "no such audio device";
    audio_output_t output{std::move(backend)};

    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::unavailable);
    assert(!status.audible());
    assert(status.operation() == "open playback device");
    assert(status.error() == "no such audio device");
    assert(status.describe().contains("unavailable"));
    assert(status.describe().contains("no such audio device"));
    assert(output.status().kind() == audio_status_kind::unavailable);

    // The failed device was closed and is never used again.
    assert(observed->open_calls == 1);
    assert(observed->resume_calls == 0);
    assert(observed->close_calls == 1);
    assert(output.submit({1, 2}).kind() == audio_status_kind::unavailable);
    assert(observed->queue_calls == 0);
}

// A stream that cannot be resumed leaves no half-initialized device behind.
void test_audio_resume_failure() {
    auto backend = make_backend();
    auto* observed = backend.get();
    observed->resume_succeeds = false;
    observed->failure_message = "device is busy";
    audio_output_t output{std::move(backend)};

    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::unavailable);
    assert(status.operation() == "resume audio stream");
    assert(status.error() == "device is busy");
    assert(observed->open_calls == 1);
    assert(observed->resume_calls == 1);
    // The partially initialized device was closed again.
    assert(observed->close_calls == 1);
    assert(output.submit({1, 2}).kind() == audio_status_kind::unavailable);
    assert(observed->queue_calls == 0);
}

// A runtime failure stops playback, is reported and closes the device.
void test_audio_runtime_failure() {
    auto backend = make_backend();
    auto* observed = backend.get();
    observed->queue_succeeds = false;
    observed->failure_message = "stream disconnected";
    audio_output_t output{std::move(backend)};

    assert(output.initialize().kind() == audio_status_kind::operational);
    const auto status = output.submit({7, -7});
    assert(status.kind() == audio_status_kind::failed);
    assert(!status.audible());
    assert(status.operation() == "queue audio samples");
    assert(status.error() == "stream disconnected");
    assert(observed->queue_calls == 1);
    // The device is closed, later submissions do not touch it any more.
    assert(observed->close_calls == 1);
    assert(output.submit({8, -8}).kind() == audio_status_kind::failed);
    assert(observed->queue_calls == 1);
    assert(observed->close_calls == 1);
}

// Repeated initialization and shutdown cycles neither leak nor destroy a
// handle twice.
void test_audio_repeated_initialize_and_close() {
    auto backend = make_backend();
    auto* observed = backend.get();
    audio_output_t output{std::move(backend)};

    for (int cycle = 0; cycle < 3; ++cycle) {
        const auto status = output.initialize();
        assert(status.kind() == audio_status_kind::operational);
        assert(output.submit({1, 2}).kind() == audio_status_kind::operational);
        output.close();
        // Closing an already closed output is safe.
        output.close();
    }
    assert(observed->open_calls == 3);
    assert(observed->resume_calls == 3);
    assert(observed->queue_calls == 3);
    assert(observed->close_calls == 6);

    // Re-initializing a closed output opens a new device.
    assert(output.initialize().kind() == audio_status_kind::operational);
    assert(observed->open_calls == 4);
    assert(observed->close_calls == 6);
    // Re-initializing an open output closes the previous device first, so no
    // device is opened twice and no handle is destroyed twice.
    assert(output.initialize().kind() == audio_status_kind::operational);
    assert(observed->open_calls == 5);
    assert(observed->close_calls == 7);
}

// The emulator keeps running when the host audio is unavailable, and the APU
// keeps producing samples.
void test_audio_failure_does_not_affect_emulation() {
    emulator_t emulator;
    power_on_audio(emulator);

    auto backend = make_backend();
    auto* observed = backend.get();
    observed->open_succeeds = false;
    audio_output_t output{std::move(backend)};
    assert(output.initialize().kind() == audio_status_kind::unavailable);

    const auto cycles_before = emulator.cpu().cycles();
    emulator.run_cycles(sample_batch_cycles);
    assert(emulator.cpu().cycles() > cycles_before);

    // The APU still produces samples even though they are not played.
    const auto samples = emulator.bus().take_audio_samples();
    assert(!samples.empty());
    assert(output.submit(samples).kind() == audio_status_kind::unavailable);
    assert(observed->queue_calls == 0);
}

// The samples handed to the host are exactly the ones the APU produced.
void test_audio_samples_are_passed_through_unchanged() {
    emulator_t emulator;
    power_on_audio(emulator);

    auto backend = make_backend();
    auto* observed = backend.get();
    audio_output_t output{std::move(backend)};
    assert(output.initialize().kind() == audio_status_kind::operational);

    emulator.run_cycles(sample_batch_cycles);
    const auto samples = emulator.bus().take_audio_samples();
    assert(!samples.empty());
    assert(output.submit(samples).kind() == audio_status_kind::operational);
    assert((observed->queued == samples));
}

// The real SDL backend reports a failure when no device can be opened. An
// unknown driver makes the failure deterministic and independent of the audio
// hardware of the host.
void test_sdl_audio_backend_reports_failure() {
    // Start from a stopped audio subsystem so that the driver hint is used.
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "gb-emulator-no-such-driver");
    audio_output_t output{std::make_unique<gb::sdl_audio_backend_t>()};
    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::unavailable);
    assert(status.operation() == "open playback device");
    assert(!status.error().empty());
    assert(!status.audible());
    // The failed device is not used again.
    assert(output.submit({1, 2}).kind() == audio_status_kind::unavailable);
}

// The real SDL backend opens a device, starts the stream, accepts samples and
// closes the device again. SDL's dummy driver is used so that the test does
// not depend on the audio hardware of the host.
void test_sdl_audio_backend_operates() {
    // Start from a stopped audio subsystem so that the driver hint is used.
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    audio_output_t output{std::make_unique<gb::sdl_audio_backend_t>()};
    const auto status = output.initialize();
    assert(status.kind() == audio_status_kind::operational);
    assert(status.audible());

    const std::vector<std::int16_t> samples{0, 0, 1024, -1024};
    assert(output.submit(samples).kind() == audio_status_kind::operational);
    assert(output.submit(samples).kind() == audio_status_kind::operational);

    // The device is closed exactly once and the output stays usable.
    output.close();
    assert(!output.status().audible());
}
} // namespace

int run() {
    test_audio_disabled_without_backend();
    test_audio_initialization_success();
    test_audio_initialization_failure();
    test_audio_resume_failure();
    test_audio_runtime_failure();
    test_audio_repeated_initialize_and_close();
    test_audio_failure_does_not_affect_emulation();
    test_audio_samples_are_passed_through_unchanged();
    test_sdl_audio_backend_reports_failure();
    test_sdl_audio_backend_operates();
    return 0;
}
} // namespace audio


int run(const int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    const std::string_view suite{argv[1]};
    if (suite == "apu") {
        return apu::run();
    }
    if (suite == "audio") {
        return audio::run();
    }
    return 2;
}

int main(const int argc, char** argv) {
    return run(argc, argv);
}
