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
    [[nodiscard]] const framebuffer& frame() const noexcept {
        return frame_;
    }
    [[nodiscard]] bool frame_ready() const noexcept {
        return frame_ready_;
    }
    void clear_frame_ready() noexcept {
        frame_ready_ = false;
    }
    [[nodiscard]] unsigned dot() const noexcept {
        return dot_;
    }
    // Row of OAM that the PPU is currently scanning (0-19), or 0xFF when the
    // PPU is not scanning OAM. The DMG OAM corruption bug depends on the row
    // that is being read when the CPU accesses the bus.
    [[nodiscard]] unsigned oam_scan_row() const noexcept {
        return oam_scan_row_;
    }

  private:
    memory_bus_t& bus_;
    framebuffer frame_{};
    unsigned dot_{};
    unsigned oam_scan_row_{0xFF};
    unsigned mode3_end_{252};
    u8 window_line_{};
    bool frame_ready_{};
    u8 last_stat_signal_{};
    bool lyc_coincidence_{false};
    bool first_scanline_{false};
    bool post_first_scanline_{false};
    bool lcd_enabled_{true};

    void render_scanline(u8 line) noexcept;
    void update_stat() noexcept;
    void request_stat_interrupt() noexcept;
};
} // namespace gb

#endif
