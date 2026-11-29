#include "apu.h"

#include <algorithm>

namespace gb {
namespace {
constexpr unsigned sample_rate = 48'000;
constexpr unsigned clock_rate = 4'194'304;

// The sound registers NR10..NR52 at the index (address - 0xFF10) and the wave
// RAM at the index 0x20..0x2F.
enum : unsigned {
    REG_NR10 = 0x00,
    REG_NR11 = 0x01,
    REG_NR12 = 0x02,
    REG_NR13 = 0x03,
    REG_NR14 = 0x04,
    REG_NR21 = 0x06,
    REG_NR22 = 0x07,
    REG_NR23 = 0x08,
    REG_NR24 = 0x09,
    REG_NR30 = 0x0A,
    REG_NR31 = 0x0B,
    REG_NR32 = 0x0C,
    REG_NR33 = 0x0D,
    REG_NR34 = 0x0E,
    REG_NR41 = 0x10,
    REG_NR42 = 0x11,
    REG_NR43 = 0x12,
    REG_NR44 = 0x13,
    REG_NR50 = 0x14,
    REG_NR51 = 0x15,
    REG_NR52 = 0x16,
};

// The channels of the sound unit.
enum : unsigned {
    CHANNEL_SQUARE1 = 0,
    CHANNEL_SQUARE2 = 1,
    CHANNEL_WAVE = 2,
    CHANNEL_NOISE = 3,
};

// The bits of every sound register that read back as one. The length data of
// the length counters and the frequency registers are among them: they can be
// written but not read back on DMG hardware.
constexpr std::array<std::uint8_t, 0x17> read_masks{
    0x80, 0x3F, 0x00, 0xFF, 0xBF, 0xFF, // NR10..FF15
    0x3F, 0x00, 0xFF, 0xBF, 0x7F, 0xFF, // NR21..NR31
    0x9F, 0xFF, 0xBF, 0xFF,             // NR32..FF1F
    0xFF, 0x00, 0x00, 0xBF,             // NR41..NR44
    0x00, 0x00,                           // NR50, NR51
    0x70,                                 // NR52
};

// The bits of every sound register that can be written. DMG hardware stores
// the whole byte that was written; the bits that are not used are masked when
// the register is read.
constexpr std::array<std::uint8_t, 0x17> writable_masks{
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, // NR10..FF15
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, // NR21..NR31
    0xFF, 0xFF, 0xFF, 0xFF,             // NR32..FF1F
    0xFF, 0xFF, 0xFF, 0xFF,             // NR41..NR44
    0xFF, 0xFF,                           // NR50, NR51
    0x80,                                 // NR52
};

// The length register, the control register and the envelope register of the
// four channels.
constexpr unsigned length_register[4]{REG_NR11, REG_NR21, REG_NR31, REG_NR41};
constexpr unsigned control_register[4]{REG_NR14, REG_NR24, REG_NR34, REG_NR44};
constexpr unsigned envelope_register[4]{REG_NR12, REG_NR22, REG_NR32, REG_NR42};

// The number of steps of a length counter before it reaches zero.
constexpr unsigned length_maximum[4]{64, 64, 256, 64};

// The duty patterns of the two square channels.
constexpr std::array<unsigned, 4> duty_patterns{0x01, 0x81, 0x87, 0x7E};
} // namespace

void apu_t::reset() noexcept {
    regs_.fill(0);
    active_.fill(false);
    phase_.fill(0);
    length_.fill(0);
    length_data_.fill(0);
    length_enabled_.fill(false);
    envelope_timer_.fill(0);
    volume_.fill(0);
    sweep_timer_ = 0;
    wave_position_ = 0;
    wave_countdown_ = 0;
    wave_just_read_ = false;
    wave_sample_byte_ = 0;
    clock_2mhz_ = false;
    frame_divider_ = 0;
    frame_step_ = 0;
    sample_phase_ = 0;
    noise_lfsr_ = 0x7FFF;
    samples_.clear();
}

bool apu_t::dac_enabled(const unsigned channel) const noexcept {
    switch (channel) {
    case CHANNEL_SQUARE1:
        return (static_cast<unsigned>(regs_.at(REG_NR12)) & 0xF8u) != 0;
    case CHANNEL_SQUARE2:
        return (static_cast<unsigned>(regs_.at(REG_NR22)) & 0xF8u) != 0;
    case CHANNEL_WAVE:
        return (static_cast<unsigned>(regs_.at(REG_NR30)) & 0x80u) != 0;
    case CHANNEL_NOISE:
        return (static_cast<unsigned>(regs_.at(REG_NR42)) & 0xF8u) != 0;
    default:
        return false;
    }
}

apu_t::u8 apu_t::read(const u16 address) const noexcept {
    if (address == 0xFF26) {
        return static_cast<u8>(0x70u | (static_cast<unsigned>(regs_.at(REG_NR52)) & 0x80u) |
                              (active_.at(CHANNEL_SQUARE1) ? 1u : 0u) |
                              (active_.at(CHANNEL_SQUARE2) ? 2u : 0u) |
                              (active_.at(CHANNEL_WAVE) ? 4u : 0u) |
                              (active_.at(CHANNEL_NOISE) ? 8u : 0u));
    }
    if (address >= 0xFF30 && address <= 0xFF3F) {
        // While the wave channel runs, the CPU reaches the byte the channel
        // reads, not the one it addresses. A DMG only connects it in the 2 MHz
        // clock in which the channel read that byte and reads 0xFF otherwise.
        if (active_.at(CHANNEL_WAVE)) {
            if (!cgb_ && !wave_just_read_) {
                return 0xFF;
            }
            return regs_.at(0x20u + (wave_position_ / 2u));
        }
        return regs_.at(address - 0xFF10);
    }

    if (address < 0xFF10 || address > 0xFF26) {
        return 0xFF;
    }
    const unsigned index = address - 0xFF10;
    return static_cast<u8>(regs_.at(index) | read_masks.at(index));
}

void apu_t::write(const u16 address, const u8 value) noexcept {
    if (address == 0xFF26) { // NR52
        const bool power = (static_cast<unsigned>(regs_.at(REG_NR52)) & 0x80u) != 0;
        const bool next = (static_cast<unsigned>(value) & 0x80u) != 0;
        if (power && !next) {
            // Powering the APU off clears the sound registers, the length
            // counters and the channels. The wave RAM is not affected.
            for (unsigned index = 0; index <= REG_NR52; ++index) {
                regs_.at(index) = 0;
            }
            active_.fill(false);
            // On DMG hardware the length counters are not affected by the
            // power off: they keep their value and they are not clocked while
            // the APU is off. The CGB clears them.
            if (cgb_) {
                length_.fill(0);
                length_data_.fill(0);
            }
            length_enabled_.fill(false);
            envelope_timer_.fill(0);
            volume_.fill(0);
            sweep_timer_ = 0;
            wave_position_ = 0;
            wave_countdown_ = 0;
            wave_just_read_ = false;
            wave_sample_byte_ = 0;
            noise_lfsr_ = 0x7FFF;
            frame_divider_ = 0;
            frame_step_ = 0;
        }
        regs_.at(REG_NR52) = next ? 0x80u : 0x00u;
        return;
    }
    if (address >= 0xFF30 && address <= 0xFF3F) {
        // While the wave channel runs, a write goes to the byte the channel
        // reads (see read()); a DMG ignores it outside the 2 MHz clock in
        // which the channel read that byte.
        if (!active_.at(CHANNEL_WAVE)) {
            regs_.at(address - 0xFF10) = value;
        } else if (cgb_ || wave_just_read_) {
            regs_.at(0x20u + (wave_position_ / 2u)) = value;
        }
        return;
    }
    if (address < 0xFF10 || address > 0xFF26) {
        return;
    }
    const unsigned index = address - 0xFF10;
    const bool powered = (static_cast<unsigned>(regs_.at(REG_NR52)) & 0x80u) != 0;
    const u8 stored = static_cast<u8>(value & writable_masks.at(index));
    if (!powered) {
        // While the APU is off the sound registers ignore writes. On a DMG
        // the length counters are the exception: their data is written into a
        // separate latch that the registers do not show, and the counter is
        // loaded from it just like it is when the APU is on.
        if (cgb_) {
            return;
        }
        for (unsigned channel = 0; channel < 4; ++channel) {
            if (index == length_register[channel]) {
                load_length(channel, stored);
            }
        }
        return;
    }
    if (index == REG_NR10) {
        // The period of the sweep register is not read again until an
        // iteration of the sweep completes, so writing it does not reload the
        // sweep timer. Leaving the decrease direction disables the channel
        // when the calculation of the decrease direction overflows.
        const bool was_decrease = (static_cast<unsigned>(regs_.at(REG_NR10)) & 8u) != 0;
        const bool is_decrease = (static_cast<unsigned>(stored) & 8u) != 0;
        if (was_decrease && !is_decrease) {
            // Leaving the decrease direction repeats the calculation of the
            // decrease direction: the channel is disabled when it overflows.
            if (sweep_shadow_ + sweep_completed_addend_ + 1u > 0x7FFu) {
                active_.at(CHANNEL_SQUARE1) = false;
            }
        }
    }
    regs_.at(index) = stored;
    // Turning the DAC of a channel off disables the channel immediately.
    if ((index == REG_NR12 && (static_cast<unsigned>(value) & 0xF8u) == 0) ||
        (index == REG_NR22 && (static_cast<unsigned>(value) & 0xF8u) == 0) ||
        (index == REG_NR42 && (static_cast<unsigned>(value) & 0xF8u) == 0)) {
        unsigned channel = CHANNEL_NOISE;
        if (index == REG_NR12) {
            channel = CHANNEL_SQUARE1;
        } else if (index == REG_NR22) {
            channel = CHANNEL_SQUARE2;
        }
        active_.at(channel) = false;
    }
    if (index == REG_NR30 && (static_cast<unsigned>(value) & 0x80u) == 0) {
        // Turning the wave DAC off disables the wave channel, which makes its
        // RAM accessible again.
        active_.at(CHANNEL_WAVE) = false;
    }

    // The length registers reload their length counter with the value that is
    // written to them. A length of zero loads the maximum length.
    for (unsigned channel = 0; channel < 4; ++channel) {
        if (index == length_register[channel]) {
            load_length(channel, stored);
        }
    }

    // The control registers hold the length enable and the trigger. A trigger
    // is evaluated before the length enable, so a write that sets both
    // triggers the channel and clocks its length counter.
    for (unsigned channel = 0; channel < 4; ++channel) {
        if (index != control_register[channel]) {
            continue;
        }
        const bool enable = (static_cast<unsigned>(value) & 0x40u) != 0;
        const bool trigger = (static_cast<unsigned>(value) & 0x80u) != 0;
        if (trigger) {
            trigger_channel(channel);
        }
        // Enabling the length counter while the length clock is in its high
        // phase clocks the counter immediately. A trigger that reset an
        // expired counter clears the length enable, so the counter is clocked
        // again by the write that enables it.
        if (enable && !length_enabled_.at(channel) && (frame_step_ & 1u) != 0u &&
            length_.at(channel) != 0) {
            --length_.at(channel);
            if (length_.at(channel) == 0) {
                if (trigger) {
                    length_.at(channel) = length_maximum[channel] - 1u;
                } else {
                    active_.at(channel) = false;
                }
            }
        }
        length_enabled_.at(channel) = enable;
    }
}

void apu_t::load_length(const unsigned channel, const std::uint8_t value) noexcept {
    const unsigned maximum = length_maximum[channel];
    const unsigned data =
        maximum == 256 ? static_cast<unsigned>(value) : static_cast<unsigned>(value & 0x3Fu);
    length_data_.at(channel) = static_cast<std::uint8_t>(data);
    length_.at(channel) = maximum - std::min(data, maximum - 1u);
}

void apu_t::clock_length(const unsigned channel) noexcept {
    if (length_.at(channel) == 0) {
        return;
    }
    --length_.at(channel);
    if (length_.at(channel) == 0) {
        // A counter that reached zero stops the channel and is not clocked
        // any more. A trigger resets it to the maximum length.
        active_.at(channel) = false;
    }
}

void apu_t::trigger_channel(const unsigned channel) noexcept {
    const unsigned maximum = length_maximum[channel];
    if (length_.at(channel) == 0) {
        // A length counter that reached zero is reset to the maximum length
        // by a trigger. Its length enable is cleared with it.
        length_.at(channel) = maximum;
        length_enabled_.at(channel) = false;
    }
    const bool was_active = active_.at(channel);
    active_.at(channel) = dac_enabled(channel);
    phase_.at(channel) = 0;
    if (channel != CHANNEL_WAVE) {
        const unsigned envelope = regs_.at(envelope_register[channel]);
        volume_.at(channel) = static_cast<u8>((envelope >> 4u) & 0x0Fu);
        envelope_timer_.at(channel) = envelope & 7u;
    }
    if (channel == CHANNEL_SQUARE1) {
        sweep_trigger();
    }
    if (channel == CHANNEL_NOISE) {
        noise_lfsr_ = 0x7FFF;
    }
    if (channel == CHANNEL_WAVE) {
        // DMG hardware corrupts the wave RAM when the channel is retriggered
        // in the 2 MHz clock before it reads a sample.
        const bool reading_next = was_active && wave_countdown_ == 0u;
        if (!cgb_ && reading_next) {
            corrupt_wave_ram_on_retrigger();
        }
        // The waveform restarts at its first sample. The sample buffer keeps
        // the byte read last, unless the trigger lands on a read.
        wave_position_ = 0;
        if (reading_next) {
            wave_sample_byte_ = regs_.at(0x20u);
        }
        // The first read comes three 2 MHz clocks later than a period.
        wave_countdown_ = (wave_frequency() ^ 0x7FFu) + 3u;
        wave_just_read_ = false;
    }
}

// The wave RAM corruption of a DMG retrigger (SameBoy, measured on DMG and
// MGB): the block of four bytes holding the next sample is copied to the
// start of the wave RAM; within the first block only the byte is copied. The
// first byte of the copied block becomes the bitwise majority of the first
// byte of wave RAM, the block's first byte and the next sample's byte.
void apu_t::corrupt_wave_ram_on_retrigger() noexcept {
    const unsigned offset = ((wave_position_ + 1u) >> 1u) & 0x0Fu;
    if (offset < 4u) {
        regs_.at(0x20u) = regs_.at(0x20u + offset);
        return;
    }
    const unsigned block = offset & ~3u;
    const unsigned a = regs_.at(0x20u);
    const unsigned b = regs_.at(0x20u + block);
    const unsigned c = regs_.at(0x20u + offset);
    regs_.at(0x20u + block) = static_cast<u8>((a & b) | (a & c) | (b & c));
    for (unsigned i = 0; i < 4; ++i) {
        regs_.at(0x20u + i) = regs_.at(0x20u + block + i);
    }
}

unsigned apu_t::wave_frequency() const noexcept {
    return static_cast<unsigned>(regs_.at(REG_NR33)) |
           ((static_cast<unsigned>(regs_.at(REG_NR34)) & 7u) << 8u);
}

// One 2 MHz clock of the wave channel timer.
void apu_t::tick_wave_2mhz() noexcept {
    if (wave_countdown_ != 0u) {
        --wave_countdown_;
        wave_just_read_ = false;
        return;
    }
    wave_countdown_ = wave_frequency() ^ 0x7FFu;
    wave_position_ = (wave_position_ + 1u) & 31u;
    wave_sample_byte_ = regs_.at(0x20u + (wave_position_ >> 1u));
    wave_just_read_ = true;
}

unsigned apu_t::sweep_frequency() const noexcept {
    return static_cast<unsigned>(regs_.at(REG_NR13)) |
           ((static_cast<unsigned>(regs_.at(REG_NR14)) & 7u) << 8u);
}

void apu_t::sweep_trigger() noexcept {
    const unsigned frequency = sweep_frequency();
    const unsigned shift = static_cast<unsigned>(regs_.at(REG_NR10)) & 7u;
    const unsigned period = (static_cast<unsigned>(regs_.at(REG_NR10)) >> 4u) & 7u;
    // A trigger empties the private copy of the frequency. The copy is only
    // filled again by a calculation, so a trigger with a shift of zero leaves
    // the sweep without a frequency to work from.
    sweep_shadow_ = 0;
    sweep_completed_addend_ = 0;
    // The step of the sweep is the shift of the live frequency.
    sweep_addend_ = shift != 0u ? (frequency >> shift) : 0u;
    // The sweep timer is reloaded with the period. A period of zero counts
    // eight steps.
    sweep_timer_ = (7u - period) & 7u;
    // The trigger only checks the calculation for an overflow, it does not
    // change the frequency. The check uses the live frequency, which is the
    // private copy of the frequency as long as no calculation has run.
    if (shift != 0u) {
        sweep_shadow_ = frequency;
        if ((static_cast<unsigned>(regs_.at(REG_NR10)) & 8u) != 0u) {
            // The decrease direction subtracts with a two's complement.
            sweep_addend_ ^= 0x7FFu;
        } else if (sweep_shadow_ + sweep_addend_ > 0x7FFu) {
            // The calculation overflows: the channel is turned off.
            active_.at(CHANNEL_SQUARE1) = false;
        }
        sweep_completed_addend_ = sweep_addend_;
    }
}

void apu_t::sweep_calculate() noexcept {
    const unsigned shift = static_cast<unsigned>(regs_.at(REG_NR10)) & 7u;
    const bool decrease = (static_cast<unsigned>(regs_.at(REG_NR10)) & 8u) != 0;
    if (shift != 0u) {
        // The new frequency is the addend of the last calculation plus the
        // private copy of the frequency. The addend is complemented while the
        // sweep decreases the frequency, which turns the addition into the two's
        // complement subtraction of the sweep step.
        const unsigned updated =
            (sweep_addend_ + sweep_shadow_ + (decrease ? 1u : 0u)) & 0x7FFu;
        regs_.at(REG_NR13) = static_cast<u8>(updated & 0xFFu);
        regs_.at(REG_NR14) = static_cast<u8>((static_cast<unsigned>(regs_.at(REG_NR14)) & 0xF8u) |
                                            ((updated >> 8u) & 7u));
    }
    // The private copy is refreshed with the live frequency, also when the
    // frequency was not written back above.
    sweep_shadow_ = sweep_frequency();
    // The addend of the next iteration is the step of the live frequency.
    sweep_addend_ = sweep_frequency() >> shift;
    if (decrease) {
        // The decrease direction subtracts with a two's complement, so the
        // frequency wraps around instead of underflowing. It does not disable
        // the channel through the overflow check.
        sweep_addend_ ^= 0x7FFu;
    } else if (sweep_shadow_ + sweep_addend_ > 0x7FFu) {
        // The calculation overflows: the channel is turned off.
        active_.at(CHANNEL_SQUARE1) = false;
    }
    sweep_completed_addend_ = sweep_addend_;
}

void apu_t::update_envelope(const unsigned channel) noexcept {
    const unsigned envelope = regs_.at(envelope_register[channel]);
    const unsigned period = envelope & 7u;
    if (period == 0) {
        return;
    }
    if (envelope_timer_.at(channel) != 0) {
        --envelope_timer_.at(channel);
    }
    if (envelope_timer_.at(channel) != 0) {
        return;
    }
    envelope_timer_.at(channel) = period;
    if ((envelope & 8u) != 0) {
        volume_.at(channel) = std::min<u8>(15, static_cast<u8>(volume_.at(channel) + 1));
    } else if (volume_.at(channel) != 0) {
        --volume_.at(channel);
    }
}

void apu_t::clock_frame_sequencer() noexcept {
    if ((frame_step_ & 1u) == 0u) {
        // The length counters are clocked at 256 Hz.
        for (unsigned channel = 0; channel < 4; ++channel) {
            if (length_enabled_.at(channel)) {
                clock_length(channel);
            }
        }
    }
    if (frame_step_ == 2u || frame_step_ == 6u) {
        // The sweep of channel 1 is clocked at 128 Hz. Every time its timer
        // runs out the sweep calculates and the timer is reloaded with the
        // period again.
        // The sweep timer is a three bit counter that is clocked at 128 Hz.
        // It keeps counting while the sweep is disabled, so a period of zero
        // counts eight steps and a calculation happens at the next expiry once
        // the period is not zero any more.
        const unsigned period = (static_cast<unsigned>(regs_.at(REG_NR10)) >> 4u) & 7u;
        sweep_timer_ = (sweep_timer_ + 1u) & 7u;
        if (sweep_timer_ == 7u) {
            // The timer is reloaded with the period of the sweep register.
            sweep_timer_ = (7u - period) & 7u;
            if (period != 0u) {
                sweep_calculate();
            }
        }
    }
    if (frame_step_ == 7u) {
        // The envelopes are clocked at 64 Hz.
        update_envelope(CHANNEL_SQUARE1);
        update_envelope(CHANNEL_SQUARE2);
        update_envelope(CHANNEL_NOISE);
    }
    frame_step_ = (frame_step_ + 1u) & 7u;
}

int apu_t::channel_output(const unsigned channel) const noexcept {
    if (!active_.at(channel)) {
        return 0;
    }
    if (channel == CHANNEL_WAVE) {
        const unsigned packed = wave_sample_byte_;
        const unsigned nibble = (wave_position_ & 1u) != 0u ? (packed & 15u) : (packed >> 4u);
        const unsigned level = (static_cast<unsigned>(regs_.at(REG_NR32)) >> 5u) & 3u;
        if (level == 0) {
            return 0;
        }
        return static_cast<int>(nibble >> (level - 1u)) - 7;
    }
    if (channel == CHANNEL_NOISE) {
        // The noise channel emits zero or its volume, depending on the bit
        // that the shift register shifted out. It never emits a negative
        // value.
        return (static_cast<unsigned>(noise_lfsr_) & 1u)
                   ? 0
                   : static_cast<int>(volume_.at(CHANNEL_NOISE));
    }
    const unsigned duty_register = channel == CHANNEL_SQUARE1 ? REG_NR11 : REG_NR21;
    const unsigned low_register = channel == CHANNEL_SQUARE1 ? REG_NR13 : REG_NR23;
    const unsigned high_register = channel == CHANNEL_SQUARE1 ? REG_NR14 : REG_NR24;
    const unsigned frequency =
        static_cast<unsigned>(regs_.at(low_register)) |
        ((static_cast<unsigned>(regs_.at(high_register)) & 7u) << 8u);
    const unsigned step_period = std::max(1u, 4u * (2048u - frequency));
    const unsigned bit = (phase_.at(channel) / step_period) & 7u;
    const unsigned duty = (static_cast<unsigned>(regs_.at(duty_register)) >> 6u) & 3u;
    const bool high = (duty_patterns.at(duty) & (1u << bit)) != 0;
    return high ? static_cast<int>(volume_.at(channel)) : -static_cast<int>(volume_.at(channel));
}

// The 4-bit value a channel feeds its DAC (0-15), as the CGB exposes it in
// PCM12/PCM34. The square and noise channels output their volume or 0; the
// wave channel its sample shifted by the output level.
unsigned apu_t::digital_output(const unsigned channel) const noexcept {
    const int bipolar = channel_output(channel);
    if (channel == CHANNEL_WAVE) {
        return active_.at(channel) ? static_cast<unsigned>(bipolar + 7) & 15u : 0u;
    }
    return bipolar > 0 ? static_cast<unsigned>(bipolar) : 0u;
}

std::uint8_t apu_t::pcm(const bool high_pair) const noexcept {
    const unsigned low = high_pair ? CHANNEL_WAVE : CHANNEL_SQUARE1;
    return static_cast<std::uint8_t>(digital_output(low) | (digital_output(low + 1u) << 4u));
}

void apu_t::tick() {
    const bool powered = (static_cast<unsigned>(regs_.at(REG_NR52)) & 0x80u) != 0;
    if (powered) {
        if (++frame_divider_ == 8192) {
            frame_divider_ = 0;
            clock_frame_sequencer();
        }
        for (unsigned channel = 0; channel < 2; ++channel) {
            if (!active_.at(channel)) {
                continue;
            }
            const unsigned low = channel == CHANNEL_SQUARE1 ? REG_NR13 : REG_NR23;
            const unsigned high = channel == CHANNEL_SQUARE1 ? REG_NR14 : REG_NR24;
            const unsigned frequency =
                static_cast<unsigned>(regs_.at(low)) |
                ((static_cast<unsigned>(regs_.at(high)) & 7u) << 8u);
            const unsigned period = std::max(1u, 8u * 4u * (2048u - frequency));
            if (++phase_.at(channel) >= period) {
                phase_.at(channel) = 0;
            }
        }
        clock_2mhz_ = !clock_2mhz_;
        if (clock_2mhz_ && active_.at(CHANNEL_WAVE)) {
            tick_wave_2mhz();
        }
        if (active_.at(CHANNEL_NOISE)) {
            const unsigned divisor = static_cast<unsigned>(regs_.at(REG_NR43)) & 7u;
            const unsigned shift = (static_cast<unsigned>(regs_.at(REG_NR43)) >> 4u) & 0x0Fu;
            const unsigned period = (divisor ? divisor * 16u : 8u) << shift;
            // A clock shift of 14 or 15 stops the channel from being clocked.
            if (shift < 14u && ++phase_.at(CHANNEL_NOISE) >= std::max(1u, period)) {
                phase_.at(CHANNEL_NOISE) = 0;
                // The 15 bit linear feedback shift register is clocked with the
                // feedback of bit 0 and bit 1. The seventh bit of the register
                // can be used as the feedback instead, which shortens the
                // register to seven bits.
                const bool seven_bit = (static_cast<unsigned>(regs_.at(REG_NR43)) & 8u) != 0;
                const unsigned lfsr = static_cast<unsigned>(noise_lfsr_);
                const unsigned feedback =
                    seven_bit ? ((lfsr ^ (lfsr >> 6u)) & 1u) : ((lfsr ^ (lfsr >> 1u)) & 1u);
                if (seven_bit) {
                    noise_lfsr_ = static_cast<std::uint16_t>(
                        (static_cast<unsigned>(noise_lfsr_) >> 1u) | (feedback << 6u));
                } else {
                    noise_lfsr_ = static_cast<std::uint16_t>(
                        (static_cast<unsigned>(noise_lfsr_) >> 1u) | (feedback << 14u));
                }
            }
        }
    }
    sample_phase_ += sample_rate;
    if (sample_phase_ >= clock_rate) {
        sample_phase_ -= clock_rate;
        // NR50 holds the master volume of both outputs, NR51 selects the
        // outputs every channel is routed to. A volume of zero counts as one.
        const int right_volume =
            static_cast<int>((static_cast<unsigned>(regs_.at(REG_NR50)) & 7u) + 1u);
        const int left_volume =
            static_cast<int>(((static_cast<unsigned>(regs_.at(REG_NR50)) >> 4u) & 7u) + 1u);
        int left = 0;
        int right = 0;
        for (unsigned channel = 0; channel < 4; ++channel) {
            const int out = channel_output(channel);
            if (regs_.at(REG_NR51) & (0x10u << channel)) {
                left += out * left_volume;
            }
            if (regs_.at(REG_NR51) & (1u << channel)) {
                right += out * right_volume;
            }
        }
        samples_.push_back(static_cast<std::int16_t>(left * 64));
        samples_.push_back(static_cast<std::int16_t>(right * 64));
        // The frontend can be paused or headless for arbitrarily long periods.
        // Keep at most roughly one second of queued audio in that case.
        constexpr auto max_queued_samples = static_cast<std::size_t>(sample_rate) * 2;
        if (samples_.size() > max_queued_samples) {
            samples_.erase(samples_.begin(),
                           samples_.begin() + static_cast<std::ptrdiff_t>(sample_rate));
        }
    }
}

std::vector<std::int16_t> apu_t::take_samples() noexcept {
    std::vector<std::int16_t> result;
    result.swap(samples_);
    return result;
}
} // namespace gb
