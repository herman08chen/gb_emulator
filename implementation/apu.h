#ifndef GB_EMULATOR_APU_H
#define GB_EMULATOR_APU_H

#include <array>
#include <cstdint>
#include <vector>

#include "hardware.h"
#include "save_state.h"

namespace gb {

// DMG register and audio-clock model. Samples are signed, interleaved stereo
// values at 48 kHz; a frontend may drain them with take_samples().
//
// The model follows the DMG sound hardware:
//
// * every sound register has a defined set of writable bits and a defined set
//   of bits that read back as one (the unused bits),
// * the length counters are loaded from their length register and from a
//   trigger, and they are clocked by the frame sequencer while the channel's
//   length enable is set,
// * enabling the length counter during the first half of a length period
//   clocks it immediately,
// * the sweep of channel 1 has its own period and shift, works on a private
//   copy of the frequency and overflows on a trigger and while the sweep timer
//   runs,
// * the noise channel has a 15 bit LFSR whose width can be switched to 7 bits,
// * the wave channel has a timer clocked at 2 MHz. A trigger restarts the
//   waveform at its first sample after a delay of three timer clocks. While the
//   channel runs, the CPU reaches only the wave RAM byte the channel is
//   reading: on a DMG only in the 2 MHz clock in which the channel read it
//   (0xFF and ignored writes otherwise), on a CGB at any time.
//
// The CGB sound unit differs in its power-off behaviour: powering the APU off
// clears the length counters, and the length registers ignore writes while it
// is off.
class apu_t {
  public:
    using u8 = std::uint8_t;
    using u16 = std::uint16_t;
    void reset() noexcept;
    // Selects the CGB sound unit behaviour (wave RAM access, length counters
    // across power-off). Takes effect immediately; reset() keeps it.
    void set_cgb(bool cgb) noexcept {
        cgb_ = cgb;
    }
    void tick();
    // The state the boot ROM leaves at the hand-off to the cartridge, from
    // the times (T-cycles from power-on, see boot_timing.h) at which it
    // powered the sound unit on, triggered the last note of the start-up
    // chime and handed off. Call after reset().
    void load_post_boot_state(std::uint32_t apu_on, std::uint32_t chime, std::uint32_t handoff) noexcept;
    [[nodiscard]] u8 read(u16 address) const noexcept;
    void write(u16 address, u8 value) noexcept;
    [[nodiscard]] std::vector<std::int16_t> take_samples() noexcept;
    // CGB PCM12/PCM34 (FF76/FF77): the 4-bit digital outputs of channels
    // 1|2 (`high_pair` false) or 3|4, lower channel in the low nibble.
    [[nodiscard]] std::uint8_t pcm(bool high_pair) const noexcept;
    // Save states. Queued output samples are not state; they are dropped.
    void serialize(state_io& io) {
        io.section("APU ");
        io.value(regs_);
        io.value(length_);
        io.value(length_data_);
        io.value(length_enabled_);
        io.value(active_);
        io.value(phase_);
        io.value(envelope_timer_);
        io.value(volume_);
        io.value(sweep_timer_);
        io.value(sweep_shadow_);
        io.value(sweep_addend_);
        io.value(sweep_completed_addend_);
        io.value(wave_position_);
        io.value(wave_countdown_);
        io.value(wave_just_read_);
        io.value(wave_sample_byte_);
        io.value(clock_2mhz_);
        io.value(cgb_);
        io.value(frame_divider_);
        io.value(tick_count_);
        io.value(frame_step_);
        io.value(sample_phase_);
        io.value(noise_lfsr_);
        if (io.loading()) {
            samples_.clear();
        }
    }

  private:
    // The sound registers NR10..NR44 at the index (address - 0xFF10) and the
    // wave RAM at the index 0x20..0x2F.
    std::array<u8, io::wave_ram_end - io::nr10> regs_{};
    // The length counters of the four channels. A counter that reached zero
    // stays at zero until a trigger reloads it.
    std::array<unsigned, 4> length_{};
    // The length data of the four length counters. It is kept apart from the
    // registers because DMG hardware does not read it back and because it can
    // be written while the APU is off.
    std::array<u8, 4> length_data_{};
    // Whether the length counter of a channel is enabled (NRx4 bit 6).
    std::array<bool, 4> length_enabled_{};
    // Whether a channel is producing sound.
    std::array<bool, 4> active_{};
    // The duty, wave and noise phase of the four channels.
    std::array<unsigned, 4> phase_{};
    // The envelope timer and the current volume of the three channels that
    // have an envelope.
    std::array<unsigned, 4> envelope_timer_{};
    std::array<u8, 4> volume_{};
    // The sweep timer of channel 1. It is a three bit counter that is clocked
    // at 128 Hz by the frame sequencer and that is reloaded with the period of
    // the sweep register. A period of zero counts eight steps.
    unsigned sweep_timer_{};
    // The private copy of the frequency of channel 1 that the sweep works on,
    // the addend of the sweep and the addend of the last completed
    // calculation. The addend is complemented while the sweep decreases the
    // frequency, which is what the hardware does.
    unsigned sweep_shadow_{};
    unsigned sweep_addend_{};
    unsigned sweep_completed_addend_{};
    // The wave channel: the index (0..31) of the 4-bit sample it plays, its
    // timer in 2 MHz clocks (it reads the next sample in the clock after the
    // timer reached zero and reloads it with 2047 - frequency), the byte of
    // wave RAM it read last (its sample buffer) and whether it read that byte
    // in the most recent 2 MHz clock.
    unsigned wave_position_{};
    unsigned wave_countdown_{};
    bool wave_just_read_{false};
    u8 wave_sample_byte_{};
    // The APU's 2 MHz clock: toggles every T-cycle, ticks on every second one.
    bool clock_2mhz_{false};
    // CGB sound unit (see set_cgb()).
    bool cgb_{false};
    // The frame sequencer: a divider of 8192 T-cycles and the step 0..7.
    unsigned frame_divider_{};
    unsigned long long tick_count_{};
    unsigned frame_step_{};
    unsigned sample_phase_{};
    // A trigger fills the noise channel's 15-bit LFSR with ones.
    static constexpr std::uint16_t noise_lfsr_seed = 0x7FFF;
    std::uint16_t noise_lfsr_{noise_lfsr_seed};
    std::vector<std::int16_t> samples_;

    [[nodiscard]] int channel_output(unsigned channel) const noexcept;
    [[nodiscard]] unsigned digital_output(unsigned channel) const noexcept;
    void clock_frame_sequencer() noexcept;
    [[nodiscard]] unsigned square_period(unsigned channel) const noexcept;
    void skip_ticks(std::uint32_t ticks) noexcept;
    void clock_length(unsigned channel) noexcept;
    void load_length(unsigned channel, std::uint8_t value) noexcept;
    void trigger_channel(unsigned channel) noexcept;
    void sweep_calculate() noexcept;
    void sweep_trigger() noexcept;
    [[nodiscard]] unsigned sweep_frequency() const noexcept;
    [[nodiscard]] unsigned wave_frequency() const noexcept;
    void tick_wave_2mhz() noexcept;
    void corrupt_wave_ram_on_retrigger() noexcept;
    void update_envelope(unsigned channel) noexcept;
    [[nodiscard]] bool dac_enabled(unsigned channel) const noexcept;
};
} // namespace gb
#endif
