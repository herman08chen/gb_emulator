#ifndef GB_EMULATOR_PPU_H
#define GB_EMULATOR_PPU_H

#include <array>
#include <cstddef>
#include <cstdint>

namespace gb {
class memory_bus_t;

class ppu_t {
  public:
    using u8 = std::uint8_t;
    using u16 = std::uint16_t;
    static constexpr unsigned width = 160;
    static constexpr unsigned height = 144;
    using framebuffer = std::array<u8, static_cast<std::size_t>(width) * height>;

    explicit ppu_t(memory_bus_t& bus) noexcept;
    void reset() noexcept;
    void tick() noexcept;
    [[nodiscard]] bool cgb_mode() const noexcept {
        return cgb_mode_;
    }
    [[nodiscard]] const framebuffer& frame() const noexcept {
        return frame_;
    }
    [[nodiscard]] bool frame_ready() const noexcept {
        return frame_ready_;
    }
    void clear_frame_ready() noexcept {
        frame_ready_ = false;
    }

  private:
    memory_bus_t& bus_;
    framebuffer frame_{};
    unsigned dot_{};
    unsigned mode3_end_{252};
    u8 window_line_{};
    bool frame_ready_{};
    u8 last_stat_signal_{};

    // CGB mode state
    bool cgb_mode_{false};
    // CGB: 3 background palettes (each up to 5 colors)
    std::array<u8, 3> bg_palette_{};
    // CGB: 3 sprite palettes (each up to 5 colors)
    std::array<u8, 3> sprite_palette_{};
    // CGB: tile set 1 switching ($FF40 bit 1)
    bool tile_set_{};
    // CGB: window overflow flag ($FF4C)
    u8 sprite_overflow_{};
    // CGB: background palette select ($FF48-$FF4B)
    u8 bg_palette_select_{};
    // CGB: sprite palette select ($FF48-$FF4B)
    u8 sprite_palette_select_{};
    // CGB: double speed mode ($FF40 bit 7)
    bool double_speed_{};

    void render_scanline(u8 line) noexcept;
    void update_stat() noexcept;
    void request_stat_interrupt() noexcept;
};
} // namespace gb

#endif
