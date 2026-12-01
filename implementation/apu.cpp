#include "apu.h"

#include <algorithm>

#include "hardware.h"

namespace gb {
namespace {
constexpr unsigned sample_rate = 48'000;
constexpr unsigned clock_rate = timing::master_clock_hz;

// The index of a sound register or wave RAM byte in apu_t::regs_.
[[nodiscard]] constexpr unsigned register_index(const std::uint16_t address) noexcept {
    return address - unsigned{io::nr10};
}

// The sound registers NR10..NR52 at the index (address - 0xFF10) and the wave
// RAM at the index 0x20..0x2F.
enum : unsigned {
    REG_NR10 = register_index(io::nr10),
    REG_NR11 = register_index(io::nr11),
    REG_NR12 = register_index(io::nr12),
    REG_NR13 = register_index(io::nr13),
    REG_NR14 = register_index(io::nr14),
    REG_NR21 = register_index(io::nr21),
    REG_NR22 = register_index(io::nr22),
    REG_NR23 = register_index(io::nr23),
    REG_NR24 = register_index(io::nr24),
    REG_NR30 = register_index(io::nr30),
    REG_NR31 = register_index(io::nr31),
    REG_NR32 = register_index(io::nr32),
    REG_NR33 = register_index(io::nr33),
    REG_NR34 = register_index(io::nr34),
    REG_NR41 = register_index(io::nr41),
    REG_NR42 = register_index(io::nr42),
    REG_NR43 = register_index(io::nr43),
    REG_NR44 = register_index(io::nr44),
    REG_NR50 = register_index(io::nr50),
    REG_NR51 = register_index(io::nr51),
    REG_NR52 = register_index(io::nr52),
    REG_WAVE_RAM = register_index(io::wave_ram_start),
};

// Register bits (Pan Docs, "Audio Registers").
constexpr unsigned nr52_power = 0x80;          // NR52 bit 7: APU on
constexpr unsigned nr30_dac_on = 0x80;         // NR30 bit 7: wave DAC on
constexpr unsigned nr10_decrease = 0x08;       // NR10 bit 3: sweep direction
constexpr unsigned nr10_shift_mask = 0x07;     // NR10 bits 0-2: sweep shift
constexpr unsigned nr10_period_shift = 4;      // NR10 bits 4-6: sweep period
constexpr unsigned nr10_period_mask = 0x07;
// NRx2: bits 4-7 initial volume, bit 3 direction, bits 0-2 period. The DAC
// is off when bits 3-7 are all zero.
constexpr unsigned envelope_dac_bits = 0xF8;
constexpr unsigned envelope_increase = 0x08;
constexpr unsigned envelope_period_mask = 0x07;
constexpr unsigned envelope_volume_shift = 4;
constexpr unsigned nrx4_length_enable = 0x40;  // NRx4 bit 6
constexpr unsigned nrx4_trigger = 0x80;        // NRx4 bit 7
constexpr unsigned frequency_high_mask = 0x07; // NRx4 bits 0-2: frequency bits 8-10
constexpr unsigned frequency_high_shift = 8;
constexpr unsigned nr43_divisor_mask = 0x07;   // NR43 bits 0-2: clock divider
constexpr unsigned nr43_width_7bit = nr43::short_mode; // NR43 bit 3: 7-bit LFSR
constexpr unsigned nr43_shift_shift = 4;       // NR43 bits 4-7: clock shift
constexpr unsigned nr43_shift_mask = 0x0F;
constexpr unsigned nr50_volume_mask = 0x07;    // NR50 bits 0-2 right, 4-6 left
constexpr unsigned nr50_left_shift = 4;
constexpr unsigned nr51_left = 0x10;           // NR51 bits 4-7: channel 1-4 left
constexpr unsigned nr51_right = 0x01;          // NR51 bits 0-3: channel 1-4 right

// Frequencies are 11 bits wide; the timers count up from the frequency to
// 2047 (the hardware reloads them with 2047 - frequency).
constexpr unsigned max_frequency = 0x7FF;
// Volumes are 4 bits wide, as are the values the channels feed their DACs.
constexpr unsigned max_volume = 15;
constexpr unsigned dac_input_mask = 0x0F;
// The wave RAM holds 32 4-bit samples, two per byte (high nibble first).
constexpr unsigned wave_ram_bytes = io::wave_ram_end - io::wave_ram_start;
constexpr unsigned samples_per_byte = 2;
constexpr unsigned wave_samples = wave_ram_bytes * samples_per_byte;
constexpr unsigned wave_sample_bits = 4;
constexpr unsigned wave_sample_mask = 0x0F;
// A wave sample (0-15) is centred on zero by subtracting this.
constexpr int wave_center = 7;
// The DMG retrigger corruption copies blocks of four wave RAM bytes.
constexpr unsigned corruption_block_bytes = 4;
// Each duty pattern has eight steps.
constexpr unsigned duty_steps = 8;
// The frame sequencer runs at 512 Hz and has eight steps: the length
// counters are clocked on even steps, the sweep on steps 2 and 6 and the
// envelopes on step 7 (Pan Docs, "Audio Details").
constexpr unsigned frame_sequencer_period = clock_rate / 512;
constexpr unsigned frame_sequencer_steps = 8;
constexpr std::array<unsigned, 2> sweep_steps{2, 6};
constexpr unsigned envelope_step = 7;
// The sweep timer is a three bit counter.
constexpr unsigned sweep_timer_max = 7;
// Noise: a divider code of 0 counts as half a unit of 16 T-cycles, and clock
// shifts from 14 on stop the LFSR. The feedback bit is written to bit 14 of
// the LFSR and, in 7-bit mode, to bit 6 as well.
constexpr unsigned noise_divisor_unit = 16;
constexpr unsigned noise_divisor_zero = noise_divisor_unit / 2;
constexpr unsigned noise_max_clock_shift = 14;
constexpr unsigned lfsr_top_bit = 14;
constexpr unsigned lfsr_7bit_top_bit = 6;
// Output gain: the largest mix (four channels at volume 15, master volume 8)
// becomes 30720, which fits a 16-bit sample.
constexpr int output_gain = 64;
// What the CPU reads where no sound register or reachable wave RAM byte
// drives the bus.
constexpr apu_t::u8 open_bus_read = 0xFF;

// The 11-bit frequency in a channel's low and high (NRx4) registers.
[[nodiscard]] constexpr unsigned combine_frequency(const std::uint8_t low, const std::uint8_t high) noexcept {
    return static_cast<unsigned>(low) | ((static_cast<unsigned>(high) & frequency_high_mask) << frequency_high_shift);
}

// The regs_ index of the wave RAM byte holding sample `position`.
[[nodiscard]] constexpr unsigned wave_byte_index(const unsigned position) noexcept {
    return REG_WAVE_RAM + (position / samples_per_byte);
}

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
constexpr std::array<unsigned, 4> length_register{REG_NR11, REG_NR21, REG_NR31, REG_NR41};
constexpr std::array<unsigned, 4> control_register{REG_NR14, REG_NR24, REG_NR34, REG_NR44};
constexpr std::array<unsigned, 4> envelope_register{REG_NR12, REG_NR22, REG_NR32, REG_NR42};

// The number of steps of a length counter before it reaches zero.
constexpr std::array<unsigned, 4> length_maximum{64, 64, 256, 64};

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
    noise_lfsr_ = noise_lfsr_seed;
    samples_.clear();
}

bool apu_t::dac_enabled(const unsigned channel) const noexcept {
    switch (channel) {
    case CHANNEL_SQUARE1:
        return (static_cast<unsigned>(regs_.at(REG_NR12)) & envelope_dac_bits) != 0;
    case CHANNEL_SQUARE2:
        return (static_cast<unsigned>(regs_.at(REG_NR22)) & envelope_dac_bits) != 0;
    case CHANNEL_WAVE:
        return (static_cast<unsigned>(regs_.at(REG_NR30)) & nr30_dac_on) != 0;
    case CHANNEL_NOISE:
        return (static_cast<unsigned>(regs_.at(REG_NR42)) & envelope_dac_bits) != 0;
    default:
        return false;
    }
}

apu_t::u8 apu_t::read(const u16 address) const noexcept {
    if (address == io::nr52) {
        // Bit 7 the power, bits 0-3 whether channels 1-4 are active.
        unsigned status = read_masks.at(REG_NR52) | (static_cast<unsigned>(regs_.at(REG_NR52)) & nr52_power);
        for (unsigned channel = 0; channel < active_.size(); ++channel) {
            if (active_.at(channel)) {
                status |= 1u << channel;
            }
        }
        return static_cast<u8>(status);
    }
    if (address >= io::wave_ram_start && address < io::wave_ram_end) {
        // While the wave channel runs, the CPU reaches the byte the channel
        // reads, not the one it addresses. A DMG only connects it in the 2 MHz
        // clock in which the channel read that byte and reads 0xFF otherwise.
        if (active_.at(CHANNEL_WAVE)) {
            if (!cgb_ && !wave_just_read_) {
                return open_bus_read;
            }
            return regs_.at(wave_byte_index(wave_position_));
        }
        return regs_.at(register_index(address));
    }

    if (address < io::nr10 || address > io::nr52) {
        return open_bus_read;
    }
    const unsigned index = register_index(address);
    return static_cast<u8>(regs_.at(index) | read_masks.at(index));
}

void apu_t::write(const u16 address, const u8 value) noexcept {
    if (address == io::nr52) {
        const bool power = (static_cast<unsigned>(regs_.at(REG_NR52)) & nr52_power) != 0;
        const bool next = (static_cast<unsigned>(value) & nr52_power) != 0;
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
            noise_lfsr_ = noise_lfsr_seed;
            frame_divider_ = 0;
            frame_step_ = 0;
        }
        regs_.at(REG_NR52) = next ? nr52_power : 0x00u;
        return;
    }
    if (address >= io::wave_ram_start && address < io::wave_ram_end) {
        // While the wave channel runs, a write goes to the byte the channel
        // reads (see read()); a DMG ignores it outside the 2 MHz clock in
        // which the channel read that byte.
        if (!active_.at(CHANNEL_WAVE)) {
            regs_.at(register_index(address)) = value;
        } else if (cgb_ || wave_just_read_) {
            regs_.at(wave_byte_index(wave_position_)) = value;
        }
        return;
    }
    if (address < io::nr10 || address > io::nr52) {
        return;
    }
    const unsigned index = register_index(address);
    const bool powered = (static_cast<unsigned>(regs_.at(REG_NR52)) & nr52_power) != 0;
    const u8 stored = static_cast<u8>(value & writable_masks.at(index));
    if (!powered) {
        // While the APU is off the sound registers ignore writes. On a DMG
        // the length counters are the exception: their data is written into a
        // separate latch that the registers do not show, and the counter is
        // loaded from it just like it is when the APU is on.
        if (cgb_) {
            return;
        }
        for (unsigned channel = 0; channel < length_register.size(); ++channel) {
            if (index == length_register.at(channel)) {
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
        const bool was_decrease = (static_cast<unsigned>(regs_.at(REG_NR10)) & nr10_decrease) != 0;
        const bool is_decrease = (static_cast<unsigned>(stored) & nr10_decrease) != 0;
        // Leaving the decrease direction repeats the calculation of the
        // decrease direction: the channel is disabled when it overflows.
        if (was_decrease && !is_decrease &&
            sweep_shadow_ + sweep_completed_addend_ + 1u > max_frequency) {
            active_.at(CHANNEL_SQUARE1) = false;
        }
    }
    regs_.at(index) = stored;
    // Turning the DAC of a channel off disables the channel immediately.
    if ((index == REG_NR12 && (static_cast<unsigned>(value) & envelope_dac_bits) == 0) ||
        (index == REG_NR22 && (static_cast<unsigned>(value) & envelope_dac_bits) == 0) ||
        (index == REG_NR42 && (static_cast<unsigned>(value) & envelope_dac_bits) == 0)) {
        unsigned channel = CHANNEL_NOISE;
        if (index == REG_NR12) {
            channel = CHANNEL_SQUARE1;
        } else if (index == REG_NR22) {
            channel = CHANNEL_SQUARE2;
        }
        active_.at(channel) = false;
    }
    if (index == REG_NR30 && (static_cast<unsigned>(value) & nr30_dac_on) == 0) {
        // Turning the wave DAC off disables the wave channel, which makes its
        // RAM accessible again.
        active_.at(CHANNEL_WAVE) = false;
    }

    // The length registers reload their length counter with the value that is
    // written to them. A length of zero loads the maximum length.
    for (unsigned channel = 0; channel < length_register.size(); ++channel) {
        if (index == length_register.at(channel)) {
            load_length(channel, stored);
        }
    }

    // The control registers hold the length enable and the trigger. A trigger
    // is evaluated before the length enable, so a write that sets both
    // triggers the channel and clocks its length counter.
    for (unsigned channel = 0; channel < control_register.size(); ++channel) {
        if (index != control_register.at(channel)) {
            continue;
        }
        const bool enable = (static_cast<unsigned>(value) & nrx4_length_enable) != 0;
        const bool trigger = (static_cast<unsigned>(value) & nrx4_trigger) != 0;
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
                    length_.at(channel) = length_maximum.at(channel) - 1u;
                } else {
                    active_.at(channel) = false;
                }
            }
        }
        length_enabled_.at(channel) = enable;
    }
}

void apu_t::load_length(const unsigned channel, const std::uint8_t value) noexcept {
    const unsigned maximum = length_maximum.at(channel);
    const unsigned data =
        maximum == 256 ? static_cast<unsigned>(value) : (value & 0x3Fu);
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
    const unsigned maximum = length_maximum.at(channel);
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
        const unsigned envelope = regs_.at(envelope_register.at(channel));
        volume_.at(channel) = static_cast<u8>((envelope >> envelope_volume_shift) & max_volume);
        envelope_timer_.at(channel) = envelope & envelope_period_mask;
    }
    if (channel == CHANNEL_SQUARE1) {
        sweep_trigger();
    }
    if (channel == CHANNEL_NOISE) {
        noise_lfsr_ = noise_lfsr_seed;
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
            wave_sample_byte_ = regs_.at(REG_WAVE_RAM);
        }
        // The first read comes three 2 MHz clocks later than a period.
        wave_countdown_ = (wave_frequency() ^ max_frequency) + 3u;
        wave_just_read_ = false;
    }
}

// The wave RAM corruption of a DMG retrigger (SameBoy, measured on DMG and
// MGB): the block of four bytes holding the next sample is copied to the
// start of the wave RAM; within the first block only the byte is copied. The
// first byte of the copied block becomes the bitwise majority of the first
// byte of wave RAM, the block's first byte and the next sample's byte.
void apu_t::corrupt_wave_ram_on_retrigger() noexcept {
    const unsigned offset = ((wave_position_ + 1u) / samples_per_byte) % wave_ram_bytes;
    if (offset < corruption_block_bytes) {
        regs_.at(REG_WAVE_RAM) = regs_.at(REG_WAVE_RAM + offset);
        return;
    }
    const unsigned block = offset & ~(corruption_block_bytes - 1u);
    const unsigned a = regs_.at(REG_WAVE_RAM);
    const unsigned b = regs_.at(REG_WAVE_RAM + block);
    const unsigned c = regs_.at(REG_WAVE_RAM + offset);
    regs_.at(REG_WAVE_RAM + block) = static_cast<u8>((a & b) | (a & c) | (b & c));
    for (unsigned i = 0; i < corruption_block_bytes; ++i) {
        regs_.at(REG_WAVE_RAM + i) = regs_.at(REG_WAVE_RAM + block + i);
    }
}

unsigned apu_t::wave_frequency() const noexcept {
    return combine_frequency(regs_.at(REG_NR33), regs_.at(REG_NR34));
}

// One 2 MHz clock of the wave channel timer.
void apu_t::tick_wave_2mhz() noexcept {
    if (wave_countdown_ != 0u) {
        --wave_countdown_;
        wave_just_read_ = false;
        return;
    }
    wave_countdown_ = wave_frequency() ^ max_frequency;
    wave_position_ = (wave_position_ + 1u) % wave_samples;
    wave_sample_byte_ = regs_.at(wave_byte_index(wave_position_));
    wave_just_read_ = true;
}

unsigned apu_t::sweep_frequency() const noexcept {
    return combine_frequency(regs_.at(REG_NR13), regs_.at(REG_NR14));
}

void apu_t::sweep_trigger() noexcept {
    const unsigned frequency = sweep_frequency();
    const unsigned shift = static_cast<unsigned>(regs_.at(REG_NR10)) & nr10_shift_mask;
    const unsigned period = (static_cast<unsigned>(regs_.at(REG_NR10)) >> nr10_period_shift) & nr10_period_mask;
    // A trigger empties the private copy of the frequency. The copy is only
    // filled again by a calculation, so a trigger with a shift of zero leaves
    // the sweep without a frequency to work from.
    sweep_shadow_ = 0;
    sweep_completed_addend_ = 0;
    // The step of the sweep is the shift of the live frequency.
    sweep_addend_ = shift != 0u ? (frequency >> shift) : 0u;
    // The sweep timer is reloaded with the period. A period of zero counts
    // eight steps.
    sweep_timer_ = (sweep_timer_max - period) & sweep_timer_max;
    // The trigger only checks the calculation for an overflow, it does not
    // change the frequency. The check uses the live frequency, which is the
    // private copy of the frequency as long as no calculation has run.
    if (shift != 0u) {
        sweep_shadow_ = frequency;
        if ((static_cast<unsigned>(regs_.at(REG_NR10)) & nr10_decrease) != 0u) {
            // The decrease direction subtracts with a two's complement.
            sweep_addend_ ^= max_frequency;
        } else if (sweep_shadow_ + sweep_addend_ > max_frequency) {
            // The calculation overflows: the channel is turned off.
            active_.at(CHANNEL_SQUARE1) = false;
        }
        sweep_completed_addend_ = sweep_addend_;
    }
}

void apu_t::sweep_calculate() noexcept {
    const unsigned shift = static_cast<unsigned>(regs_.at(REG_NR10)) & nr10_shift_mask;
    const bool decrease = (static_cast<unsigned>(regs_.at(REG_NR10)) & nr10_decrease) != 0;
    if (shift != 0u) {
        // The new frequency is the addend of the last calculation plus the
        // private copy of the frequency. The addend is complemented while the
        // sweep decreases the frequency, which turns the addition into the two's
        // complement subtraction of the sweep step.
        const unsigned updated =
            (sweep_addend_ + sweep_shadow_ + (decrease ? 1u : 0u)) & max_frequency;
        regs_.at(REG_NR13) = static_cast<u8>(updated); // frequency bits 0-7
        regs_.at(REG_NR14) = static_cast<u8>((static_cast<unsigned>(regs_.at(REG_NR14)) & ~frequency_high_mask) |
                                            ((updated >> frequency_high_shift) & frequency_high_mask));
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
        sweep_addend_ ^= max_frequency;
    } else if (sweep_shadow_ + sweep_addend_ > max_frequency) {
        // The calculation overflows: the channel is turned off.
        active_.at(CHANNEL_SQUARE1) = false;
    }
    sweep_completed_addend_ = sweep_addend_;
}

void apu_t::update_envelope(const unsigned channel) noexcept {
    const unsigned envelope = regs_.at(envelope_register.at(channel));
    const unsigned period = envelope & envelope_period_mask;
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
    if ((envelope & envelope_increase) != 0) {
        volume_.at(channel) = static_cast<u8>(std::min(max_volume, volume_.at(channel) + 1u));
    } else if (volume_.at(channel) != 0) {
        --volume_.at(channel);
    }
}

void apu_t::clock_frame_sequencer() noexcept {
    if ((frame_step_ & 1u) == 0u) {
        // The length counters are clocked at 256 Hz.
        for (unsigned channel = 0; channel < length_enabled_.size(); ++channel) {
            if (length_enabled_.at(channel)) {
                clock_length(channel);
            }
        }
    }
    if (std::ranges::contains(sweep_steps, frame_step_)) {
        // The sweep of channel 1 is clocked at 128 Hz. Every time its timer
        // runs out the sweep calculates and the timer is reloaded with the
        // period again.
        // The sweep timer is a three bit counter that is clocked at 128 Hz.
        // It keeps counting while the sweep is disabled, so a period of zero
        // counts eight steps and a calculation happens at the next expiry once
        // the period is not zero any more.
        const unsigned period = (static_cast<unsigned>(regs_.at(REG_NR10)) >> nr10_period_shift) & nr10_period_mask;
        sweep_timer_ = (sweep_timer_ + 1u) & sweep_timer_max;
        if (sweep_timer_ == sweep_timer_max) {
            // The timer is reloaded with the period of the sweep register.
            sweep_timer_ = (sweep_timer_max - period) & sweep_timer_max;
            if (period != 0u) {
                sweep_calculate();
            }
        }
    }
    if (frame_step_ == envelope_step) {
        // The envelopes are clocked at 64 Hz.
        update_envelope(CHANNEL_SQUARE1);
        update_envelope(CHANNEL_SQUARE2);
        update_envelope(CHANNEL_NOISE);
    }
    frame_step_ = (frame_step_ + 1u) % frame_sequencer_steps;
}

int apu_t::channel_output(const unsigned channel) const noexcept {
    if (!active_.at(channel)) {
        return 0;
    }
    if (channel == CHANNEL_WAVE) {
        const unsigned packed = wave_sample_byte_;
        const unsigned nibble = (wave_position_ & 1u) != 0u ? (packed & wave_sample_mask) : (packed >> wave_sample_bits);
        const unsigned level = (static_cast<unsigned>(regs_.at(REG_NR32)) >> 5u) & 3u;
        if (level == 0) {
            return 0;
        }
        return static_cast<int>(nibble >> (level - 1u)) - wave_center;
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
    const unsigned frequency = combine_frequency(regs_.at(low_register), regs_.at(high_register));
    const unsigned step_period = std::max(1u, 4u * (max_frequency + 1u - frequency));
    const unsigned bit = (phase_.at(channel) / step_period) % duty_steps;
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
        return active_.at(channel) ? static_cast<unsigned>(bipolar + wave_center) & dac_input_mask : 0u;
    }
    return bipolar > 0 ? static_cast<unsigned>(bipolar) : 0u;
}

std::uint8_t apu_t::pcm(const bool high_pair) const noexcept {
    const unsigned low = high_pair ? CHANNEL_WAVE : CHANNEL_SQUARE1;
    return static_cast<std::uint8_t>(digital_output(low) | (digital_output(low + 1u) << 4u));
}

// T-cycles of one full duty cycle of square channel `channel`.
unsigned apu_t::square_period(const unsigned channel) const noexcept {
    const unsigned low = channel == CHANNEL_SQUARE1 ? REG_NR13 : REG_NR23;
    const unsigned high = channel == CHANNEL_SQUARE1 ? REG_NR14 : REG_NR24;
    const unsigned frequency = combine_frequency(regs_.at(low), regs_.at(high));
    return std::max(1u, duty_steps * 4u * (max_frequency + 1u - frequency));
}

// Advances the sound unit by `ticks` powered T-cycles at once. Only valid
// while the wave and noise channels are off and the sweep does not calculate
// (period 0): the frame sequencer and the duty positions then advance
// independently of each other.
void apu_t::skip_ticks(const std::uint32_t ticks) noexcept {
    for (unsigned channel = 0; channel < 2; ++channel) {
        if (active_.at(channel)) {
            phase_.at(channel) = static_cast<unsigned>((phase_.at(channel) + std::uint64_t{ticks}) %
                                                       square_period(channel));
        }
    }
    if ((ticks & 1u) != 0u) {
        clock_2mhz_ = !clock_2mhz_;
    }
    const std::uint64_t divider = std::uint64_t{frame_divider_} + ticks;
    for (std::uint64_t step = divider / frame_sequencer_period; step != 0; --step) {
        clock_frame_sequencer();
    }
    frame_divider_ = static_cast<unsigned>(divider % frame_sequencer_period);
}

// The boot ROMs power the sound unit on, set the master volume and panning
// and play the start-up chime on channel 1: two notes, the second at
// frequency $7C1, with NR11 = $80 (50% duty) and NR12 = $F3 (volume 15,
// decreasing every 3/64 s). The first note leaves nothing behind once the
// second is triggered, and the second has died away by the hand-off: the
// channel is still on (NR52 reads $F1) at volume 0.
void apu_t::load_post_boot_state(const std::uint32_t apu_on, const std::uint32_t chime,
                                 const std::uint32_t handoff) noexcept {
    write(io::nr52, nr52_power);
    write(io::nr11, 0x80);
    write(io::nr12, 0xF3);
    write(io::nr51, 0xF3);
    write(io::nr50, 0x77);
    skip_ticks(chime - apu_on);
    write(io::nr13, 0xC1);
    write(io::nr14, 0x87);
    skip_ticks(handoff - chime);
}

void apu_t::tick() {
    const bool powered = (static_cast<unsigned>(regs_.at(REG_NR52)) & nr52_power) != 0;
    if (powered) {
        if (++frame_divider_ == frame_sequencer_period) {
            frame_divider_ = 0;
            clock_frame_sequencer();
        }
        for (unsigned channel = 0; channel < 2; ++channel) {
            if (!active_.at(channel)) {
                continue;
            }
            if (++phase_.at(channel) >= square_period(channel)) {
                phase_.at(channel) = 0;
            }
        }
        clock_2mhz_ = !clock_2mhz_;
        if (clock_2mhz_ && active_.at(CHANNEL_WAVE)) {
            tick_wave_2mhz();
        }
        if (active_.at(CHANNEL_NOISE)) {
            const unsigned divisor = static_cast<unsigned>(regs_.at(REG_NR43)) & nr43_divisor_mask;
            const unsigned shift = (static_cast<unsigned>(regs_.at(REG_NR43)) >> nr43_shift_shift) & nr43_shift_mask;
            const unsigned period = (divisor ? divisor * noise_divisor_unit : noise_divisor_zero) << shift;
            // A clock shift of 14 or 15 stops the channel from being clocked.
            if (shift < noise_max_clock_shift && ++phase_.at(CHANNEL_NOISE) >= std::max(1u, period)) {
                phase_.at(CHANNEL_NOISE) = 0;
                // The 15-bit linear feedback shift register (Pan Docs, "Noise
                // channel"): the feedback is bit 0 XOR bit 1 in both modes
                // (Pan Docs' XNOR, as this LFSR is stored inverted with the
                // all-ones seed). It shifts right and enters at bit 14; in
                // 7-bit mode it also replaces bit 6, so bits 0-6 form a 7-bit
                // LFSR with a period of 127.
                const bool seven_bit = (static_cast<unsigned>(regs_.at(REG_NR43)) & nr43_width_7bit) != 0;
                auto lfsr = static_cast<unsigned>(noise_lfsr_);
                const unsigned feedback = (lfsr ^ (lfsr >> 1u)) & 1u;
                lfsr = (lfsr >> 1u) | (feedback << lfsr_top_bit);
                if (seven_bit) {
                    lfsr = (lfsr & ~(1u << lfsr_7bit_top_bit)) | (feedback << lfsr_7bit_top_bit);
                }
                noise_lfsr_ = static_cast<std::uint16_t>(lfsr);
            }
        }
    }
    sample_phase_ += sample_rate;
    if (sample_phase_ >= clock_rate) {
        sample_phase_ -= clock_rate;
        // NR50 holds the master volume of both outputs, NR51 selects the
        // outputs every channel is routed to. A volume of zero counts as one.
        const int right_volume =
            static_cast<int>((static_cast<unsigned>(regs_.at(REG_NR50)) & nr50_volume_mask) + 1u);
        const int left_volume =
            static_cast<int>(((static_cast<unsigned>(regs_.at(REG_NR50)) >> nr50_left_shift) & nr50_volume_mask) + 1u);
        int left = 0;
        int right = 0;
        for (unsigned channel = 0; channel < active_.size(); ++channel) {
            const int out = channel_output(channel);
            if (regs_.at(REG_NR51) & (nr51_left << channel)) {
                left += out * left_volume;
            }
            if (regs_.at(REG_NR51) & (nr51_right << channel)) {
                right += out * right_volume;
            }
        }
        samples_.push_back(static_cast<std::int16_t>(left * output_gain));
        samples_.push_back(static_cast<std::int16_t>(right * output_gain));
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
