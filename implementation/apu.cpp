#include "apu.h"

#include <algorithm>

namespace gb {
namespace {
constexpr unsigned sample_rate = 48'000;
constexpr unsigned clock_rate = 4'194'304;
constexpr std::array<unsigned, 4> duty_patterns{0x01, 0x81, 0x87, 0x7E};
constexpr std::array<unsigned, 4> duty_lengths{64, 64, 64, 256};
} // namespace

void apu_t::reset() noexcept {
    regs_.fill(0);
    active_.fill(false);
    phase_.fill(0);
    length_.fill(0);
    envelope_timer_.fill(0);
    volume_.fill(0);
    frame_divider_ = frame_step_ = 0;
    sample_phase_ = 0;
    noise_lfsr_ = 0x7FFF;
    cgb_mode_ = false;
    wave_dac_enabled_ = 0;
    wave_length_counter_ = 0;
    wave_control_ = 0;
    frame_seq_ = 0;
    dma_32_byte_ = false;
    master_volume_ = 0;
    panning_ = 0;
    cgb_audio_ram_ = 0;
    noise_width_ = 15;
    samples_.clear();
}

apu_t::u8 apu_t::read(const u16 address) const noexcept {
    // CGB $FF2A (NR50) - Master volume & channel enables
    if (address == 0xFF2A && cgb_mode_) {
        u8 val = master_volume_;
        // Bit 7: DAC output on/off
        // Bits 6-4: Channel 4-2 enables
        // Bits 3-0: Channel 1-0 enables
        return val;
    }
    // CGB $FF2B (NR51) - Panning
    if (address == 0xFF2B && cgb_mode_) {
        return panning_;
    }
    // CGB $FF23 - DMA 32-byte at power-on status
    if (address == 0xFF23 && cgb_mode_) {
        return dma_32_byte_ ? 1 : 0;
    }
    // CGB Audio RAM $FF30-$FF3F
    if (address >= 0xFF30 && address <= 0xFF3F && cgb_mode_) {
        // CGB audio RAM has different behavior
        // $FF30-$FF33: Output swell, $FF34-$FF3F: Wave RAM bank
        return regs_[address - 0xFF10] | (cgb_audio_ram_ & 0xF0);
    }
    // DMG path - Audio RAM $FF30-$FF3F
    if (address >= 0xFF30 && address <= 0xFF3F)
        return regs_[address - 0xFF10];
    if (address == 0xFF26) {
        return static_cast<u8>(0x70 | (regs_[0x16] & 0x80) | (active_[0] ? 1 : 0) |
                               (active_[1] ? 2 : 0) | (active_[2] ? 4 : 0) | (active_[3] ? 8 : 0));
    }
    if (address < 0xFF10 || address > 0xFF25)
        return 0xFF;
    static constexpr std::array<u8, 0x16> masks{0x80, 0x3F, 0x00, 0xFF, 0xBF, 0xFF, 0x3F, 0x00,
                                                0xFF, 0xBF, 0x7F, 0xFF, 0x9F, 0xFF, 0xBF, 0xFF,
                                                0xFF, 0x00, 0x00, 0xBF, 0x00, 0x00};
    return static_cast<u8>(regs_[address - 0xFF10] | masks[address - 0xFF10]);
}

void apu_t::write(const u16 address, const u8 value) noexcept {
    // CGB $FF2A (NR50) - Master volume & channel enables
    if (address == 0xFF2A && cgb_mode_) {
        master_volume_ = value & 0x7F;
        panning_ = value & 0x70;
        return;
    }
    // CGB $FF2B (NR51) - Panning
    if (address == 0xFF2B && cgb_mode_) {
        panning_ = value;
        return;
    }
    // CGB $FF23 - DMA 32-byte at power-on
    if (address == 0xFF23 && cgb_mode_) {
        dma_32_byte_ = (value != 0);
        return;
    }
    // CGB Audio RAM $FF30-$FF3F
    if (address >= 0xFF30 && address <= 0xFF3F && cgb_mode_) {
        cgb_audio_ram_ = value;
        regs_[address - 0xFF10] = value;
        return;
    }
    // DMG Audio RAM $FF30-$FF3F
    if (address >= 0xFF30 && address <= 0xFF3F) {
        regs_[address - 0xFF10] = value;
        return;
    }
    // CGB $FF2A (NR50) - Master volume & channel enables (DMG path)
    if (address == 0xFF2A) {
        const bool power = (regs_[0x16] & 0x80) != 0;
        const bool next = (value & 0x80) != 0;
        if (power && !next) {
            for (unsigned i = 0; i < 0x16; ++i)
                regs_[i] = 0;
            active_.fill(false);
            length_.fill(0);
            volume_.fill(0);
        }
        regs_[0x16] = next ? 0x80 : 0;
        return;
    }
    // CGB $FF2B (NR51) - Panning (DMG path - just store)
    if (address == 0xFF2B) {
        regs_[address - 0xFF10] = value;
        return;
    }
    // CGB $FF23 - DMA 32-byte at power-on (DMG path - just store)
    if (address == 0xFF23) {
        regs_[address - 0xFF10] = value;
        return;
    }
    if (address == 0xFF26) {
        const bool power = (regs_[0x16] & 0x80) != 0;
        const bool next = (value & 0x80) != 0;
        if (power && !next) {
            for (unsigned i = 0; i < 0x16; ++i)
                regs_[i] = 0;
            active_.fill(false);
            length_.fill(0);
            volume_.fill(0);
        }
        regs_[0x16] = next ? 0x80 : 0;
        return;
    }
    if (address >= 0xFF30 && address <= 0xFF3F) {
        regs_[address - 0xFF10] = value;
        return;
    }
    if (address < 0xFF10 || address > 0xFF25)
        return;
    const unsigned index = address - 0xFF10;
    if ((regs_[0x16] & 0x80) == 0 && address != 0xFF11 && address != 0xFF16 && address != 0xFF1B &&
        address != 0xFF20)
        return;
    regs_[index] = value;
    if ((address == 0xFF12 && (value & 0xF8) == 0) || (address == 0xFF17 && (value & 0xF8) == 0) ||
        (address == 0xFF1A && (value & 0x80) == 0) || (address == 0xFF21 && (value & 0xF8) == 0)) {
        const unsigned channel = address == 0xFF12   ? 0
                                 : address == 0xFF17 ? 1
                                 : address == 0xFF1A ? 2
                                                     : 3;
        active_[channel] = false;
    }
    if (address == 0xFF11)
        length_[0] = 64 - (value & 0x3F);
    if (address == 0xFF16)
        length_[1] = 64 - (value & 0x3F);
    if (address == 0xFF1B)
        length_[2] = 256 - value;
    if (address == 0xFF20)
        length_[3] = 64 - (value & 0x3F);
    const bool trigger =
        (address == 0xFF14 || address == 0xFF19 || address == 0xFF1E || address == 0xFF23) &&
        (value & 0x80);
    if (!trigger)
        return;
    const unsigned channel = address == 0xFF14   ? 0
                             : address == 0xFF19 ? 1
                             : address == 0xFF1E ? 2
                                                 : 3;
    const bool dac_enabled = channel == 0   ? (regs_[2] & 0xF8) != 0
                             : channel == 1 ? (regs_[7] & 0xF8) != 0
                             : channel == 2 ? (regs_[0x0A] & 0x80) != 0
                                            : (regs_[0x11] & 0xF8) != 0;
    active_[channel] = dac_enabled;
    if (length_[channel] == 0)
        length_[channel] = duty_lengths[channel];
    phase_[channel] = 0;
    const unsigned envreg = channel == 0 ? 2 : channel == 1 ? 7 : channel == 2 ? 0x0C : 0x11;
    volume_[channel] = channel == 2 ? 15 : static_cast<u8>(regs_[envreg] >> 4);
    envelope_timer_[channel] = regs_[envreg] & 7;
    if (channel == 3)
        noise_lfsr_ = 0x7FFF;
}

void apu_t::clock_frame_sequencer() noexcept {
    if ((frame_step_ & 1) == 0) {
        for (unsigned ch = 0; ch < 4; ++ch) {
            const unsigned control = ch == 0 ? 4 : ch == 1 ? 9 : ch == 2 ? 0x0E : 0x13;
            if ((regs_[control] & 0x40) && length_[ch] != 0) {
                --length_[ch];
                if (length_[ch] == 0)
                    active_[ch] = false;
            }
        }
    }
    if (frame_step_ == 2 || frame_step_ == 6) {
        const unsigned sweep = regs_[0] >> 4;
        if (sweep && active_[0]) {
            const unsigned freq =
                static_cast<unsigned>(regs_[3]) | (static_cast<unsigned>(regs_[4] & 7u) << 8);
            const unsigned delta = freq >> (regs_[0] & 7);
            const int next = (regs_[0] & 8) ? static_cast<int>(freq) - static_cast<int>(delta)
                                            : static_cast<int>(freq + delta);
            if (next > 2047)
                active_[0] = false;
            else {
                regs_[3] = static_cast<u8>(next);
                regs_[4] = static_cast<u8>((regs_[4] & 0xF8) | (next >> 8));
            }
        }
    }
    if (frame_step_ == 7) {
        for (unsigned ch = 0; ch < 4; ++ch) {
            const unsigned envreg = ch == 0 ? 2 : ch == 1 ? 7 : ch == 2 ? 0x0C : 0x11;
            const unsigned period = regs_[envreg] & 7;
            if (period && envelope_timer_[ch] != 0) {
                --envelope_timer_[ch];
                if (envelope_timer_[ch] == 0) {
                    envelope_timer_[ch] = period;
                    if (regs_[envreg] & 8)
                        volume_[ch] = std::min<u8>(15, volume_[ch] + 1);
                    else if (volume_[ch])
                        --volume_[ch];
                }
            }
        }
    }
    frame_step_ = (frame_step_ + 1) & 7;
}

int apu_t::channel_output(const unsigned ch) const noexcept {
    if (!active_[ch])
        return 0;
    if (ch == 2) {
        const unsigned lo = 0x0D;
        const unsigned hi = 0x0E;
        const unsigned frequency =
            static_cast<unsigned>(regs_[lo]) | (static_cast<unsigned>(regs_[hi] & 7u) << 8);
        const unsigned period = std::max(1u, 2 * (2048 - frequency));
        const unsigned sample = (phase_[2] / period) & 31;
        const u8 packed = regs_[0x20 + sample / 2];
        const unsigned nibble = (sample & 1) ? (packed & 15) : (packed >> 4);
        const unsigned level = (regs_[0x0C] >> 5) & 3;
        if (level == 0)
            return 0;
        return static_cast<int>(nibble >> (level - 1)) - 7;
    }
    if (ch == 3)
        return (noise_lfsr_ & 1) ? -static_cast<int>(volume_[3]) : volume_[3];
    const unsigned dutyreg = ch == 0 ? 1 : 6;
    const unsigned lo = ch == 0 ? 3 : 8;
    const unsigned hi = ch == 0 ? 4 : 9;
    const unsigned frequency =
        static_cast<unsigned>(regs_[lo]) | (static_cast<unsigned>(regs_[hi] & 7u) << 8);
    const unsigned step_period = std::max(1u, 4 * (2048 - frequency));
    const unsigned bit = (phase_[ch] / step_period) & 7;
    return (duty_patterns[regs_[dutyreg] >> 6] & (1u << bit)) ? static_cast<int>(volume_[ch])
                                                              : -static_cast<int>(volume_[ch]);
}

void apu_t::tick() {
    if ((regs_[0x16] & 0x80) != 0 && ++frame_divider_ == 8192) {
        frame_divider_ = 0;
        clock_frame_sequencer();
    }
    if ((regs_[0x16] & 0x80) != 0) {
        for (unsigned ch = 0; ch < 3; ++ch) {
            if (!active_[ch])
                continue;
            const unsigned lo = ch == 0 ? 3 : ch == 1 ? 8 : 0x0D;
            const unsigned hi = ch == 0 ? 4 : ch == 1 ? 9 : 0x0E;
            const unsigned frequency =
                static_cast<unsigned>(regs_[lo]) | (static_cast<unsigned>(regs_[hi] & 7u) << 8);
            const unsigned period = ch == 2 ? (2048 - frequency) * 2 : 8 * 4 * (2048 - frequency);
            const unsigned cycle = ch == 2 ? std::max(1u, period) * 32 : std::max(1u, period);
            if (++phase_[ch] >= cycle)
                phase_[ch] = 0;
        }
        if (active_[3]) {
            const unsigned divisor = regs_[0x12] & 7;
            const unsigned shift = regs_[0x12] >> 4;
            const unsigned period = (divisor ? divisor * 16 : 8) << shift;
            if (++phase_[3] >= std::max(1u, period)) {
                phase_[3] = 0;
                const unsigned feedback = (noise_lfsr_ ^ (noise_lfsr_ >> 1)) & 1;
                noise_lfsr_ = static_cast<std::uint16_t>((noise_lfsr_ >> 1) | (feedback << 14));
                if (regs_[0x12] & 8)
                    noise_lfsr_ =
                        static_cast<std::uint16_t>((noise_lfsr_ & ~(1u << 6)) | (feedback << 6));
            }
        }
        // CGB: second wave channel (channel 3) - only when cgb_mode_
        if (cgb_mode_ && active_[3]) {
            // CGB wave channel: 7-step length counter, DAC output
            if (wave_dac_enabled_ && wave_length_counter_ > 0) {
                --wave_length_counter_;
            }
            // Advance wave channel phase
            const unsigned period = regs_[0x0C] & 7;
            if (period && ++phase_[3] >= std::max(1u, period)) {
                phase_[3] = 0;
                if (--wave_length_counter_ == 0) {
                    active_[3] = false;
                }
            }
        }
    }
    sample_phase_ += sample_rate;
    if (sample_phase_ >= clock_rate) {
        sample_phase_ -= clock_rate;
        int left = 0, right = 0;
        for (unsigned ch = 0; ch < 4; ++ch) {
            const int out = channel_output(ch);
            if (regs_[0x15] & (1u << ch))
                right += out;
            if (regs_[0x15] & (1u << (ch + 4)))
                left += out;
        }
        const unsigned volume = (regs_[0x14] & 7) + 1;
        samples_.push_back(static_cast<std::int16_t>(left * static_cast<int>(volume) * 64));
        samples_.push_back(static_cast<std::int16_t>(right * static_cast<int>(volume) * 64));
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
