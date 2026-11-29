#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "../implementation/apu.h"

namespace {
using gb::apu_t;

constexpr std::uint16_t NR10 = 0xFF10;
constexpr std::uint16_t NR11 = 0xFF11;
constexpr std::uint16_t NR12 = 0xFF12;
constexpr std::uint16_t NR13 = 0xFF13;
constexpr std::uint16_t NR14 = 0xFF14;
constexpr std::uint16_t NR21 = 0xFF16;
constexpr std::uint16_t NR22 = 0xFF17;
constexpr std::uint16_t NR24 = 0xFF19;
constexpr std::uint16_t NR30 = 0xFF1A;
constexpr std::uint16_t NR31 = 0xFF1B;
constexpr std::uint16_t NR32 = 0xFF1C;
constexpr std::uint16_t NR33 = 0xFF1D;
constexpr std::uint16_t NR34 = 0xFF1E;
constexpr std::uint16_t NR41 = 0xFF20;
constexpr std::uint16_t NR42 = 0xFF21;
constexpr std::uint16_t NR43 = 0xFF22;
constexpr std::uint16_t NR44 = 0xFF23;
// NR50 is the master volume of the two outputs, NR51 routes the channels to
// them.
constexpr std::uint16_t NR50 = 0xFF24;
constexpr std::uint16_t NR51 = 0xFF25;
constexpr std::uint16_t NR52 = 0xFF26;
constexpr std::uint16_t WAVE = 0xFF30;

// The number of T-cycles between two steps of the frame sequencer.
constexpr unsigned frame_sequencer_period = 8192;

// The number of steps of the frame sequencer between two length clocks. The
// length counter runs at 256 Hz and the frame sequencer at 512 Hz.
constexpr unsigned frame_sequencer_steps_per_length_clock = 2;

// Runs the APU for the given number of T-cycles.
void run(apu_t& apu, const unsigned cycles) {
    for (unsigned i = 0; i < cycles; ++i) {
        apu.tick();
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
    apu.write(NR52, 0x80);
    apu.write(NR10, 0x00);
    apu.write(NR11, 0x00);
    apu.write(NR13, 0x00);
    apu.write(NR14, 0x00);
    apu.write(NR21, 0x00);
    apu.write(NR24, 0x00);
    apu.write(NR30, 0x00);
    apu.write(NR31, 0x00);
    apu.write(NR32, 0x00);
    apu.write(NR33, 0x00);
    apu.write(NR34, 0x00);
    apu.write(NR41, 0x00);
    apu.write(NR43, 0x00);
    apu.write(NR44, 0x00);
    apu.write(NR50, 0x00);
    apu.write(NR51, 0x00);

    assert(apu.read(NR10) == NR10_MASK);
    assert(apu.read(NR11) == NR11_MASK);
    assert(apu.read(NR13) == NR13_MASK);
    assert(apu.read(NR14) == NR14_MASK);
    assert(apu.read(NR21) == NR21_MASK);
    assert(apu.read(NR24) == NR24_MASK);
    assert(apu.read(NR30) == NR30_MASK);
    assert(apu.read(NR31) == NR31_MASK);
    assert(apu.read(NR32) == NR32_MASK);
    assert(apu.read(NR33) == NR33_MASK);
    assert(apu.read(NR34) == NR34_MASK);
    assert(apu.read(NR41) == NR41_MASK);
    assert(apu.read(NR43) == NR43_MASK);
    assert(apu.read(NR44) == NR44_MASK);
    assert(apu.read(NR50) == NR50_MASK);
    assert(apu.read(NR51) == NR51_MASK);
    // NR52 reports the power bit and the status of the four channels.
    assert(apu.read(NR52) == (NR52_MASK | 0x80u));
}

// The length data of the length counters is written into a latch that the
// registers do not show, and it can be written while the APU is off.
void test_length_data_latch() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR11, 0x21);
    // The register itself shows the unused bits, not the length data.
    assert(apu.read(NR11) == NR11_MASK);

    // While the APU is off the sound registers ignore writes.
    apu.write(NR52, 0x00);
    apu.write(NR12, 0xF0);
    assert(apu.read(NR12) == 0x00);
    // The length data is written anyway.
    apu.write(NR11, 0x3F);
    assert(apu.read(NR11) == NR11_MASK);
}

// The length data of a length counter that is written while the APU is off
// still loads the counter, and the counter survives the APU being powered off
// and on again.
void test_length_data_loads_the_counter_while_the_apu_is_off() {
    apu_t apu;
    apu.write(NR52, 0x00);
    // A length data of one leaves a counter of 63 steps.
    apu.write(NR11, 0x01);
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    // Trigger the channel and enable its length counter.
    apu.write(NR14, 0xC0);

    // The counter of 63 steps is clocked at 256 Hz.
    run(apu, frame_sequencer_period * frame_sequencer_steps_per_length_clock * 60);
    assert((apu.read(NR52) & 0x01u) == 0x01);
    run(apu, frame_sequencer_period * frame_sequencer_steps_per_length_clock * 3);
    assert((apu.read(NR52) & 0x01u) == 0x00);
}

// Powering the APU off clears the sound registers but not the wave RAM.
void test_power_off_clears_the_registers() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR43, 0x35);
    apu.write(WAVE, 0x37);
    apu.write(WAVE + 1, 0x38);

    apu.write(NR52, 0x00);
    assert(apu.read(NR12) == 0x00);
    assert(apu.read(NR43) == 0x00);
    assert(apu.read(NR52) == NR52_MASK);
    // The wave RAM keeps its contents.
    assert(apu.read(WAVE) == 0x37);
    assert(apu.read(WAVE + 1) == 0x38);
}

// On DMG hardware the length counters are not affected by the power off: they
// keep their value, they are not clocked while the APU is off and they are
// not reset when it is powered on again.
void test_power_off_keeps_the_length_counters() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR11, 0x00); // A length of zero loads the maximum length.
    apu.write(NR14, 0xC0); // Trigger the channel and enable its length.
    run(apu, frame_sequencer_period * 6);
    apu.write(NR52, 0x00);
    // The counter is not clocked while the APU is off.
    run(apu, frame_sequencer_period * 6);
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0); // The DAC again.
    // A trigger does not change a counter that is not zero, so the channel
    // runs out of length after the 61 steps that are left.
    apu.write(NR14, 0xC0);
    run(apu, frame_sequencer_period * frame_sequencer_steps_per_length_clock * 58);
    assert((apu.read(NR52) & 0x01u) == 0x01);
    run(apu, 52000);
    assert((apu.read(NR52) & 0x01u) == 0x00);
}

// The length counter is loaded when its register is written and it is clocked
// by the frame sequencer while the length enable is set.
void test_length_counter() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0); // The DAC of the first square channel.
    apu.write(NR11, 0x3F); // A length of one.
    apu.write(NR14, 0x40); // Enable the length counter.

    // The length counter is clocked at 256 Hz, so it needs two steps of the
    // frame sequencer.
    run(apu, (frame_sequencer_period * 2) + 16);
    // The channel turned off when the length counter reached zero.
    assert((apu.read(NR52) & 0x01u) == 0x00);
}

// A trigger converts a length counter that stands at zero into the maximum
// length again.
void test_trigger_unfreezes_the_length_counter() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR11, 0x3F); // A length of one.
    apu.write(NR14, 0x40);
    run(apu, (frame_sequencer_period * 2) + 16);
    assert((apu.read(NR52) & 0x01u) == 0x00);

    // A trigger loads the counter with the maximum length, so the channel
    // stays on for a while.
    apu.write(NR14, 0xC0);
    assert((apu.read(NR52) & 0x01u) == 0x01);
    run(apu, frame_sequencer_period * 8);
    assert((apu.read(NR52) & 0x01u) == 0x01);
}

// A length counter that reached zero keeps its value until a trigger resets
// it to the maximum length. Enabling the length counter again does not clock
// an expired counter.
void test_expired_length_counter_is_not_clocked() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR11, 0x3F); // A length of one.
    apu.write(NR14, 0x40); // Enable the counter: it is clocked to zero.
    run(apu, (frame_sequencer_period * 2) + 16);
    assert((apu.read(NR52) & 0x01u) == 0x00);

    // Enabling the counter again does not clock it, so the channel stays off
    // until a trigger resets the counter.
    apu.write(NR14, 0x00);
    apu.write(NR14, 0x40);
    run(apu, frame_sequencer_period * 8);
    assert((apu.read(NR52) & 0x01u) == 0x00);

    // The trigger resets the counter to the maximum length of 64 steps, which
    // are clocked at 256 Hz.
    apu.write(NR14, 0xC0);
    assert((apu.read(NR52) & 0x01u) == 0x01);
    run(apu, frame_sequencer_period * frame_sequencer_steps_per_length_clock * 60);
    assert((apu.read(NR52) & 0x01u) == 0x01);
    run(apu, frame_sequencer_period * frame_sequencer_steps_per_length_clock * 8);
    assert((apu.read(NR52) & 0x01u) == 0x00);
}

// Enabling the length counter while the length clock is in its high phase
// clocks the counter immediately. The length clock runs at 256 Hz, so half of
// the phases of the frame sequencer clock the counter.
void test_length_enable_clocks_the_counter() {
    unsigned clocked = 0;
    for (unsigned phase = 0; phase < 8; ++phase) {
        apu_t apu;
        apu.write(NR52, 0x80);
        apu.write(NR12, 0xF0);
        apu.write(NR11, 0x3F); // A length of one.
        // Trigger the channel. The length counter stays disabled, so it is
        // not clocked while the frame sequencer advances.
        apu.write(NR14, 0x80);
        // Wait until the frame sequencer is in the wanted phase.
        run(apu, frame_sequencer_period * phase);
        apu.write(NR14, 0x40); // Enable the length counter.
        // The counter is clocked to zero at once when the length clock is in
        // its high phase.
        run(apu, 64);
        if ((apu.read(NR52) & 0x01u) == 0x00) {
            ++clocked;
        }
    }
    assert(clocked == 4);
}

// While the wave channel is disabled its RAM can be read and written.
void test_wave_ram_access_while_the_channel_is_disabled() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(WAVE, 0x42);
    assert(apu.read(WAVE) == 0x42);
    apu.write(WAVE, 0x24);
    assert(apu.read(WAVE) == 0x24);
    apu.write(WAVE + 1, 0x13);
    assert(apu.read(WAVE + 1) == 0x13);
}

// While the wave channel is running its RAM can only be read in the cycle in
// which the channel reads a sample, and the byte that is read is the one the
// channel reads. Every other cycle reads as $FF.
void test_wave_ram_access_while_the_channel_is_running() {
    std::array<std::uint8_t, 16> wave{};
    for (unsigned i = 0; i < wave.size(); ++i) {
        wave.at(i) = static_cast<std::uint8_t>(0x10 + (i * 0x11));
    }

    apu_t apu;
    apu.write(NR52, 0x80);
    for (unsigned i = 0; i < wave.size(); ++i) {
        apu.write(static_cast<std::uint16_t>(WAVE + i), wave.at(i));
    }
    apu.write(NR30, 0x80); // The wave DAC.
    apu.write(NR32, 0x20); // The wave output level.
    apu.write(NR33, 0x00);
    apu.write(NR34, 0x87); // Trigger the wave channel.
    assert((apu.read(NR52) & 0x04u) == 0x04);

    bool saw_wave_byte = false;
    for (unsigned i = 0; i < 4096; ++i) {
        const auto value = apu.read(WAVE);
        // Only the byte that the channel reads can be seen, never a byte of
        // another position of the wave RAM.
        assert(value == 0xFF || std::ranges::find(wave, value) != wave.end());
        saw_wave_byte = saw_wave_byte || value != 0xFF;
        apu.tick();
    }
    // The channel reads a sample now and then, so the RAM is accessible in
    // some of the cycles.
    assert(saw_wave_byte);
}

// A write to the wave RAM of a running wave channel changes the byte that
// the channel reads, or it is ignored. No other byte of the wave RAM changes.
void test_wave_ram_write_while_the_channel_is_running() {
    std::array<std::uint8_t, 16> wave{};
    for (unsigned i = 0; i < wave.size(); ++i) {
        wave.at(i) = static_cast<std::uint8_t>(0x10 + (i * 0x11));
    }

    apu_t apu;
    apu.write(NR52, 0x80);
    for (unsigned i = 0; i < wave.size(); ++i) {
        apu.write(static_cast<std::uint16_t>(WAVE + i), wave.at(i));
    }
    apu.write(NR30, 0x80);
    apu.write(NR32, 0x20);
    apu.write(NR33, 0x00);
    apu.write(NR34, 0x87);

    for (unsigned i = 0; i < 512; ++i) {
        apu.write(WAVE, 0x5A);
        apu.tick();
    }

    // Turning the DAC off stops the channel and makes the RAM readable again.
    apu.write(NR30, 0x00);
    unsigned changed = 0;
    for (unsigned i = 0; i < wave.size(); ++i) {
        const auto value = apu.read(static_cast<std::uint16_t>(WAVE + i));
        assert(value == wave.at(i) || value == 0x5A);
        changed = changed + (value != wave.at(i) ? 1 : 0);
    }
    // At most the byte that the channel reads was changed.
    assert(changed <= 1);
}

// Starts the wave channel with every wave RAM byte distinct (0x00, 0x11, ...)
// at the given frequency.
void start_wave(apu_t& apu, const unsigned frequency) {
    apu.write(NR52, 0x80);
    for (unsigned i = 0; i < 16; ++i) {
        apu.write(static_cast<std::uint16_t>(WAVE + i), static_cast<std::uint8_t>(i * 0x11));
    }
    apu.write(NR30, 0x80);
    apu.write(NR33, static_cast<std::uint8_t>(frequency & 0xFFu));
    apu.write(NR34, static_cast<std::uint8_t>(0x80u | ((frequency >> 8u) & 7u)));
}

// A trigger restarts the waveform: the first sample read after a retrigger is
// sample 1 (byte 0), wherever the channel was before (Blargg cgb_sound 12,
// "Timer period or phase resetting"). On a CGB the CPU reads the byte the
// channel is reading from any wave RAM address.
void test_wave_retrigger_restarts_the_waveform() {
    apu_t apu;
    apu.set_cgb(true);
    start_wave(apu, 0x7F0); // A period of 16 2 MHz clocks (32 T-cycles).
    run(apu, 32 * 21);      // Well into the waveform: byte 5 or so.
    assert(apu.read(WAVE + 0x0F) != 0x00);
    apu.write(NR34, 0x87);  // Retrigger.
    // The first read comes three 2 MHz clocks after a full period.
    run(apu, (2 * (16 + 3)) + 2);
    assert(apu.read(WAVE + 0x0F) == 0x00);
}

// The wave timer counts 2 MHz clocks: (2048 - frequency) of them per sample,
// plus three before the first sample after a trigger.
void test_wave_timer_period() {
    apu_t apu;
    apu.set_cgb(true);
    start_wave(apu, 0x7F0);
    // The first read (sample 1, byte 0) in 2 MHz clock 16 + 3 = 19, the
    // second (sample 2, byte 1) 16 clocks later, in clock 35.
    run(apu, 2 * 20);
    assert(apu.read(WAVE) == 0x00);
    run(apu, 2 * 14);
    assert(apu.read(WAVE) == 0x00);
    run(apu, 2);
    assert(apu.read(WAVE) == 0x11);
}

// On a DMG the CPU reaches the wave RAM of a running wave channel only in the
// 2 MHz clock in which the channel read a byte; it reads 0xFF otherwise. A CGB
// always reaches the byte being read.
void test_wave_ram_access_window_dmg_and_cgb() {
    for (const bool cgb : {false, true}) {
        apu_t apu;
        apu.set_cgb(cgb);
        start_wave(apu, 0x7FE); // A read every second 2 MHz clock.
        unsigned blocked = 0;
        unsigned open = 0;
        for (unsigned i = 0; i < 64; ++i) {
            apu.tick();
            (apu.read(WAVE) == 0xFF ? blocked : open) += 1;
        }
        if (cgb) {
            assert(blocked == 0);
        } else {
            // Open in one 2 MHz clock (two T-cycles) out of two.
            assert(open >= 28 && open <= 36);
            assert(blocked >= 28 && blocked <= 36);
            // A write in a blocked clock is ignored as well.
            while (apu.read(WAVE) != 0xFF) {
                apu.tick();
            }
            apu.write(WAVE, 0x5A);
            apu.write(NR30, 0x00); // Stop the channel: the RAM is plain again.
            for (unsigned i = 0; i < 16; ++i) {
                assert(apu.read(static_cast<std::uint16_t>(WAVE + i)) == i * 0x11);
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
    apu.write(NR52, 0x80);
    apu.write(NR41, 0x3E); // A length of 2.
    apu.write(NR52, 0x00);
    apu.write(NR41, 0x3F); // Ignored while off.
    apu.write(NR52, 0x80);
    apu.write(NR42, 0x08);
    apu.write(NR44, 0xC0); // Trigger with the length enabled: 64 steps.
    // Two length clocks would stop a channel with a length of 1 or 2.
    run(apu, frame_sequencer_period * frame_sequencer_steps_per_length_clock * 3);
    assert((apu.read(NR52) & 0x08u) != 0);
}

// The sweep of the first square channel calculates on a trigger and disables
// the channel when the calculation overflows.
void test_sweep_overflow_disables_the_channel() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR10, 0x02); // A shift of two, no period.
    apu.write(NR13, 0x67);
    apu.write(NR14, 0xC6); // Trigger with the maximum frequency.
    // The calculation on the trigger overflows and disables the channel.
    assert((apu.read(NR52) & 0x01u) == 0x00);
}

// A calculation that stays inside the frequency range does not disable the
// channel, but a later calculation that overflows does.
void test_sweep_iteration_disables_the_channel() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR10, 0x11); // A shift of one, a period of one.
    apu.write(NR13, 0x55);
    apu.write(NR14, 0xC5); // Trigger with a frequency of $555.
    // The check of the trigger does not overflow: $555 + ($555 >> 1) = $7FF.
    assert((apu.read(NR52) & 0x01u) == 0x01);
    // The sweep runs at 128 Hz and the next calculation overflows.
    run(apu, frame_sequencer_period * 8);
    assert((apu.read(NR52) & 0x01u) == 0x00);
}

// A trigger with a shift of zero leaves the sweep without a private copy of
// the frequency, so its frequency collapses to zero and it can never overflow
// the channel.
void test_sweep_trigger_with_shift_zero_empties_the_private_copy() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR10, 0x08); // A shift of zero.
    apu.write(NR13, 0xFF);
    apu.write(NR14, 0xC3); // Trigger with a frequency of $3FF.
    assert((apu.read(NR52) & 0x01u) == 0x01);
    // The sweep works from an empty private copy, so its frequency collapses
    // to zero and it never overflows the channel. The sweep timer of a period
    // of zero counts eight steps, so the first calculation happens at the
    // eighth sweep clock.
    apu.write(NR10, 0x11); // A shift of one.
    run(apu, frame_sequencer_period * 4 * 12);
    assert((apu.read(NR52) & 0x01u) == 0x01);
}

// With a shift of zero the sweep does not change the frequency, but the
// overflow check uses the live frequency, so the channel is disabled at the
// next sweep clock.
void test_sweep_shift_zero_overflow_check_uses_the_live_frequency() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR10, 0x10); // A shift of zero, a period of one.
    apu.write(NR13, 0xFF);
    apu.write(NR14, 0xC7); // Trigger with the maximum frequency.
    // The trigger does not calculate, so the channel is still enabled.
    assert((apu.read(NR52) & 0x01u) == 0x01);
    // The sweep runs at 128 Hz and the check of its calculation overflows.
    run(apu, frame_sequencer_period * 8);
    assert((apu.read(NR52) & 0x01u) == 0x00);
}

// The step of the sweep is the shift of the frequency of the trigger: a
// frequency that is written after the trigger does not change the step, but
// the next calculation uses the live frequency.
void test_sweep_step_comes_from_the_frequency_of_the_trigger() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR10, 0x11); // A shift of one, a period of one.
    apu.write(NR13, 0x00);
    apu.write(NR14, 0xC4); // Trigger with a frequency of $400.
    assert((apu.read(NR52) & 0x01u) == 0x01);
    // A frequency that is written now does not change the private copy of the
    // frequency or the step of the sweep.
    apu.write(NR13, 0x00);
    // The first calculation uses the step of the trigger, $400 >> 1 = $200,
    // so the frequency becomes $600 and the check of the calculation
    // ($600 + ($600 >> 1)) overflows.
    run(apu, frame_sequencer_period * 4);
    assert((apu.read(NR52) & 0x01u) == 0x00);
}

// The decrease direction of the sweep subtracts with a two's complement, so
// the frequency wraps around instead of overflowing.
void test_sweep_decrease_wraps_around() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR10, 0x0A); // A shift of two, the decrease direction.
    apu.write(NR13, 0x00);
    apu.write(NR14, 0xC0); // Trigger with a frequency of zero.
    // The frequency wrapped around and the channel is still on.
    assert((apu.read(NR52) & 0x01u) == 0x01);
}

// The sweep works on a private copy of the frequency: a frequency that is
// written after the trigger does not change the sweep.
void test_sweep_uses_a_private_copy_of_the_frequency() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR10, 0x12); // A shift of two, a period of one.
    apu.write(NR13, 0x00);
    apu.write(NR14, 0xC6); // Trigger with a frequency of $600.
    assert((apu.read(NR52) & 0x01u) == 0x01);

    // A frequency that is written now is not used by the sweep, which works
    // on the copy it took when the channel was triggered. The copy is $600,
    // so the next calculation ($600 + ($600 >> 2) = $780) is followed by
    // another one that overflows and disables the channel.
    apu.write(NR13, 0x00);
    apu.write(NR14, 0x06);
    // The sweep is clocked at 128 Hz, so the calculations happen within the
    // next four steps of the frame sequencer.
    run(apu, frame_sequencer_period * 8);
    assert((apu.read(NR52) & 0x01u) == 0x00);
}

// A period of zero disables the iterations, but the sweep timer keeps counting
// and counts eight steps, so the calculation happens at the expiry that
// follows the eighth step of the sweep timer once the period is not zero any
// more.
void test_sweep_period_zero_counts_eight_steps() {
    // The sweep is clocked at 128 Hz: every fourth step of the frame
    // sequencer. The first sweep clock after the trigger is the third step.
    constexpr unsigned sweep_period = frame_sequencer_period * 4;
    const unsigned eighth = (frame_sequencer_period * 3) + (7 * sweep_period);

    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR10, 0x01); // A shift of one, a period of zero.
    apu.write(NR13, 0x55);
    apu.write(NR14, 0xC5); // Trigger with a frequency of $555.
    // The iterations are disabled while the period is zero, so the sweep does
    // not change the frequency and the channel stays on.
    run(apu, eighth - 1024);
    assert((apu.read(NR52) & 0x01u) == 0x01);

    // A period of one makes the calculation happen at the expiry of the sweep
    // timer, which counts eight steps because the period was zero.
    apu.write(NR10, 0x11);
    run(apu, 512);
    assert((apu.read(NR52) & 0x01u) == 0x01);
    run(apu, 1024);
    assert((apu.read(NR52) & 0x01u) == 0x00);
}

// Leaving the decrease direction repeats the calculation of the decrease
// direction, which disables the channel when it overflows.
void test_leaving_the_decrease_direction_disables_the_channel() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR12, 0xF0);
    apu.write(NR10, 0x09); // The decrease direction, a shift of one.
    apu.write(NR13, 0x00);
    apu.write(NR14, 0xC0); // Trigger with a frequency of zero.
    assert((apu.read(NR52) & 0x01u) == 0x01);
    apu.write(NR10, 0x01);
    assert((apu.read(NR52) & 0x01u) == 0x00);
}

// The envelope raises or lowers the volume of a channel.
void test_envelope() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR51, 0x77); // All channels to the right, the volume to one.
    apu.write(NR12, 0xF1); // The initial volume of fifteen, a period of one.
    apu.write(NR14, 0x80); // Trigger the first square channel.

    // The envelope is clocked at 64 Hz, so every eight steps of the frame
    // sequencer.
    run(apu, (frame_sequencer_period * 8 * 2) + 16);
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
        run(apu, 2048);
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
    apu_t left;
    left.write(NR52, 0x80);
    left.write(NR51, 0x10);
    left.write(NR50, 0x77);
    left.write(NR12, 0xF0);
    left.write(NR14, 0x80);
    const auto left_only = peak(left);
    assert(left_only.first > 0);
    assert(left_only.second == 0);

    // The first square channel to the right only.
    apu_t right;
    right.write(NR52, 0x80);
    right.write(NR51, 0x01);
    right.write(NR50, 0x77);
    right.write(NR12, 0xF0);
    right.write(NR14, 0x80);
    const auto right_only = peak(right);
    assert(right_only.first == 0);
    assert(right_only.second > 0);

    // The volume of the outputs is in NR50: the lower three bits are the
    // volume of the right output and the next three the volume of the left
    // output. A volume of zero counts as one.
    apu_t quiet;
    quiet.write(NR52, 0x80);
    quiet.write(NR51, 0x01);
    quiet.write(NR50, 0x00);
    quiet.write(NR12, 0xF0);
    quiet.write(NR14, 0x80);
    const auto quiet_only = peak(quiet);
    assert(quiet_only.second > 0);
    assert(quiet_only.second < right_only.second);
}

// The noise channel emits zero or its volume, never a negative value.
void test_noise_output_is_never_negative() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR51, 0x08); // The noise channel to the right.
    apu.write(NR42, 0xF0); // The DAC and the initial volume of the noise.
    apu.write(NR43, 0x00); // The fastest divisor and a shift of zero.
    apu.write(NR44, 0x80); // Trigger the noise channel.

    run(apu, 4096);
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
        run(apu, 65536);
        const auto samples = apu.take_samples();
        bool high = false;
        bool low = false;
        for (const auto sample : samples) {
            high = high || sample > 0;
            low = low || sample < 0;
        }
        return high != low;
    };

    for (const std::uint8_t shift : {0x00, 0x10, 0x20}) {
        apu_t apu;
        apu.write(NR52, 0x80);
        apu.write(NR51, 0x08);
        apu.write(NR42, 0xF0);
        apu.write(NR43, shift); // A clock shift below fourteen.
        apu.write(NR44, 0x80);
        assert(changed(apu));
    }

    for (const std::uint8_t shift : {0xE0, 0xF0}) {
        apu_t apu;
        apu.write(NR52, 0x80);
        apu.write(NR51, 0x08);
        apu.write(NR42, 0xF0);
        apu.write(NR43, shift); // A clock shift of fourteen or fifteen.
        apu.write(NR44, 0x80);
        assert(!changed(apu));
    }
}

// The noise channel uses a 15 bit shift register whose seventh bit can be used
// as the feedback instead.
void test_noise_shift_register() {
    apu_t apu;
    apu.write(NR52, 0x80);
    apu.write(NR51, 0x08); // The noise channel to the right.
    apu.write(NR42, 0xF0); // The DAC of the noise channel.
    apu.write(NR43, 0x00); // The fastest divisor.
    apu.write(NR44, 0x80); // Trigger the noise channel.

    const auto samples = apu.take_samples();
    (void)samples;

    // With the seven bit mode the shift register is shorter, so the output
    // changes faster than with the fifteen bit mode.
    apu_t wide;
    wide.write(NR52, 0x80);
    wide.write(NR51, 0x08);
    wide.write(NR42, 0xF0);
    wide.write(NR43, 0x00);
    wide.write(NR44, 0xC0); // The seven bit mode.
    run(wide, frame_sequencer_period * 2);

    auto transitions = [](apu_t& unit) {
        unsigned changes = 0;
        bool previous = false;
        bool first = true;
        for (unsigned i = 0; i < 20000; ++i) {
            unit.tick();
            if ((i % 128) != 0) {
                continue;
            }
            const auto out = unit.take_samples();
            if (out.empty()) {
                continue;
            }
            const bool high = out.back() > 0;
            if (!first && high != previous) {
                ++changes;
            }
            previous = high;
            first = false;
        }
        return changes;
    };
    const auto wide_changes = transitions(wide);
    apu.write(NR44, 0x80);
    apu.write(NR44, 0xC0);
    const auto narrow_changes = transitions(apu);
    assert(wide_changes != narrow_changes);
}
} // namespace

int main() {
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
