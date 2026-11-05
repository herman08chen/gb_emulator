#ifndef GB_EMULATOR_APU_H
#define GB_EMULATOR_APU_H

#include <array>
#include <cstdint>
#include <vector>

namespace gb {

// DMG register and audio-clock model. Samples are signed, interleaved stereo
// values at 48 kHz; a frontend may drain them with take_samples().
class apu_t {
  public:
    using u8 = std::uint8_t;
    using u16 = std::uint16_t;
    void reset() noexcept;
    void tick();
    [[nodiscard]] u8 read(u16 address) const noexcept;
    void write(u16 address, u8 value) noexcept;
    [[nodiscard]] std::vector<std::int16_t> take_samples() noexcept;

  private:
    std::array<u8, 0x30> regs_{};
    std::array<bool, 4> active_{};
    std::array<unsigned, 4> phase_{};
    std::array<unsigned, 4> length_{};
    std::array<unsigned, 4> envelope_timer_{};
    std::array<u8, 4> volume_{};
    unsigned frame_divider_{};
    unsigned frame_step_{};
    unsigned sample_phase_{};
    std::uint16_t noise_lfsr_{0x7FFF};
    std::vector<std::int16_t> samples_;
    [[nodiscard]] int channel_output(unsigned channel) const noexcept;
    void clock_frame_sequencer() noexcept;
};
} // namespace gb
#endif
