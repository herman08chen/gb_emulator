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
    // CGB mode state
    bool cgb_mode_{false};
    // CGB: second wave channel (channel 3) - NR33-NR3F registers
    u8 wave_dac_enabled_{};
    u8 wave_length_counter_{};
    u8 wave_control_{};
    // CGB: 7-step frame sequencer vs DMG's 6-step
    u8 frame_seq_{};
    // CGB: DMA 32-byte transfer at power-on from WRAM to OAM ($FF23)
    bool dma_32_byte_{};
    // CGB: master volume ($FF2A / NR50) and panning ($FF2B / NR51)
    u8 master_volume_{};
    u8 panning_{};
    // CGB: audio RAM $FF30-$FF3F differentiation
    u8 cgb_audio_ram_{};
    // CGB: noise LFSR width differentiation (7-bit vs 15-bit)
    u8 noise_width_{};
    std::vector<std::int16_t> samples_;
    [[nodiscard]] int channel_output(unsigned channel) const noexcept;
    void clock_frame_sequencer() noexcept;
};
} // namespace gb
#endif
