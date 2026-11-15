#include "ppu.h"

#include <algorithm>
#include <utility>

#include "memory_bus.h"

namespace gb {

ppu_t::ppu_t(memory_bus_t& bus) noexcept : bus_(bus) {
    reset();
}

void ppu_t::reset() noexcept {
    dot_ = 0;
    mode3_end_ = 252;
    window_line_ = 0;
    frame_ready_ = false;
    last_stat_signal_ = 0;
    lyc_coincidence_ = false;
    first_scanline_ = false;
    post_first_scanline_ = false;
    lcd_enabled_ = true;
    frame_.fill(0);
    bus_.write_ppu(0xFF44, 0);
    bus_.write_ppu(0xFF41, 0x80);
    update_stat();
}

void ppu_t::tick() noexcept {
    const u8 lcdc = bus_.read_ppu(0xFF40);
    const bool lcd_on = (static_cast<unsigned>(lcdc) & 0x80u) != 0;
    if (!lcd_on) {
        if (lcd_enabled_) {
            lcd_enabled_ = false;
            first_scanline_ = false;
            post_first_scanline_ = false;
            dot_ = 0;
            window_line_ = 0;
            bus_.write_ppu(0xFF44, 0);
            update_stat();
        }
        return;
    }

    if (!lcd_enabled_) {
        lcd_enabled_ = true;
        first_scanline_ = true;
        post_first_scanline_ = true;
        dot_ = 0;
        window_line_ = 0;
        bus_.write_ppu(0xFF44, 0);
        update_stat();
    }

    const u8 ly = bus_.read_ppu(0xFF44);
    ++dot_;

    const bool is_line0 = (first_scanline_ && ly == 0);
    // The OAM scan of a scanline ends at dot 84. The first scanline after the
    // LCD is enabled has no OAM scan at all: it starts in mode 0 and ends its
    // mode 3 four dots earlier so that the line is four dots shorter.
    const unsigned mode2_end = is_line0 ? 80u : 84u;

    if (dot_ == mode2_end && ly < 144) {
        const u8 active_lcdc = bus_.read_ppu(0xFF40);
        const u8 scx = bus_.read_ppu(0xFF43);
        const u8 wx = bus_.read_ppu(0xFF4B);
        const u8 wy = bus_.read_ppu(0xFF4A);
        const bool window =
            (static_cast<unsigned>(active_lcdc) & 0x21u) == 0x21u && ly >= wy && wx < 167u;

        unsigned sprite_penalty_dots = 0;
        if ((static_cast<unsigned>(active_lcdc) & 0x02u) != 0u) {
            const unsigned sprite_height =
                (static_cast<unsigned>(active_lcdc) & 0x04u) != 0u ? 16u : 8u;
            std::array<int, 10> sprites_x{};
            unsigned sprite_count = 0;
            for (unsigned i = 0; i < 40 && sprite_count < 10; ++i) {
                const int sy =
                    static_cast<int>(bus_.read_ppu(static_cast<u16>(0xFE00 + (i * 4)))) - 16;
                if (std::cmp_greater_equal(ly, sy) &&
                    static_cast<int>(ly) < sy + static_cast<int>(sprite_height)) {
                    sprites_x.at(sprite_count++) =
                        static_cast<int>(bus_.read_ppu(static_cast<u16>(0xFE00 + (i * 4) + 1)));
                }
            }
            std::array<int, 23> buckets{};
            const auto fine_scx = static_cast<unsigned>(scx) & 7u;
            unsigned total = 0;
            for (unsigned i = 0; i < sprite_count; ++i) {
                const int x = sprites_x.at(i);
                if (x >= 168) {
                    continue;
                }
                const int bucket = static_cast<int>((static_cast<unsigned>(x) + fine_scx) >> 3u);
                if (bucket >= 0 && static_cast<std::size_t>(bucket) < buckets.size()) {
                    const int stall = 5 - static_cast<int>((static_cast<unsigned>(x) + fine_scx) & 7u);
                    buckets.at(static_cast<std::size_t>(bucket)) =
                        std::max(stall, buckets.at(static_cast<std::size_t>(bucket)));
                }
                total += 6;
            }
            for (const int b : buckets) {
                total += static_cast<unsigned>(b);
            }
            sprite_penalty_dots = (total / 4) * 4;
        }
        // The mode 3 window is 172 dots plus the SCX penalty, the sprite
        // penalty and the window penalty. It ends at dot 256 plus the SCX
        // penalty on a normal scanline.
        const unsigned mode3_length = 172 + (scx & 7u) + sprite_penalty_dots + (window ? 6 : 0);
        mode3_end_ = std::min(369u, mode2_end + mode3_length);
    }

    if (dot_ == mode3_end_ && ly < 144) {
        render_scanline(ly);
    }

    const unsigned line_dots = is_line0 ? 452u : 456u;
    if (dot_ >= line_dots) {
        dot_ = 0;
        first_scanline_ = false;
        const u8 next = static_cast<u8>(ly + 1);
        bus_.write_ppu(0xFF44, next >= 154 ? 0 : next);
        if (next == 144) {
            post_first_scanline_ = false;
            window_line_ = 0;
            bus_.request_interrupt(0x01);
            frame_ready_ = true;
            // Entering VBlank also triggers the mode-2 (OAM) STAT source when
            // it is enabled, at the same time as the VBlank interrupt. It is
            // an edge on the combined STAT line, so it only fires if the line
            // was low before the transition.
            if (!last_stat_signal_ && (bus_.read_ppu(0xFF41) & 0x20u)) {
                request_stat_interrupt();
            }
        }
    }
    update_stat();
}

void ppu_t::update_stat() noexcept {
    const u8 ly = bus_.read_ppu(0xFF44);
    u8 stat = bus_.read_ppu(0xFF41);
    const bool lcd_enabled = (bus_.read_ppu(0xFF40) & 0x80u) != 0;

    const bool is_line0 = (first_scanline_ && ly == 0);

    const u8 mode = determine_stat_mode();

    stat = static_cast<u8>((static_cast<unsigned>(stat) & 0xFCu) | mode);

    update_lyc_coincidence();

    stat = static_cast<u8>((static_cast<unsigned>(stat) & ~0x04u) |
                           (lyc_coincidence_ ? 0x04u : 0x00u));
    bus_.write_ppu(0xFF41, static_cast<u8>(static_cast<unsigned>(stat) | 0x80u));

    // The STAT mode register lags the actual PPU mode by one machine cycle:
    // the OAM scan blocks the bus from dot 0, but the STAT mode 2 window is
    // only reported from dot 4 and mode 3 from dot 84.
    u8 bus_mode = mode;
    if (lcd_enabled && ly < 144) {
        if (!is_line0) {
            if (dot_ < 80) {
                bus_mode = 2;
            } else if (dot_ < mode3_end_) {
                bus_mode = 3;
            } else {
                bus_mode = 0;
            }
        }
    }

    // The OAM scan covers the first eighty dots of the line. During the scan
    // the PPU reads one row of eight OAM bytes per machine cycle, so the row
    // the OAM address register points at is determined by the number of dots
    // of the line that have been processed. The CPU accesses the bus at the
    // end of a machine cycle, after `dot_` dots of the line have been
    // processed, and the register then points at row `dot_ / 4`. The first
    // scanline after enabling the LCD has no OAM scan at all, and the scan of
    // a line ends with dot 80.
    unsigned oam_row = 0xFF;
    if (lcd_enabled && ly < 144 && !is_line0 && dot_ >= 4 && dot_ < 80) {
        oam_row = dot_ / 4;
    }
    oam_scan_row_ = oam_row;

    bus_.set_ppu_state(bus_mode, lcd_enabled, oam_row);

    update_write_blocking_windows();
    update_stat_interrupts();
}

ppu_t::u8 ppu_t::determine_stat_mode() noexcept {
    const u8 ly = bus_.read_ppu(0xFF44);
    const bool lcd_enabled = (bus_.read_ppu(0xFF40) & 0x80u) != 0;
    const bool is_line0 = (first_scanline_ && ly == 0);
    // The OAM scan of a scanline ends at dot 84. The first scanline after the
    // LCD is enabled has no OAM scan at all and ends its mode 3 four dots
    // earlier so that the line is four dots shorter.
    const unsigned mode2_end = is_line0 ? 80u : 84u;

    if (!lcd_enabled) {
        return 0;
    }
    if (ly >= 144) {
        // The STAT mode register lags the actual PPU mode by one machine
        // cycle, so the VBlank mode is only reported from dot 4 onwards.
        return dot_ < 4 ? 0 : 1;
    }
    if (is_line0) {
        if (dot_ < 80) {
            return 0;
        }
        if (dot_ < mode3_end_) {
            return 3;
        }
        return 0;
    }
    // The STAT mode register lags the actual PPU mode by one machine cycle:
    // the OAM scan blocks the bus from dot 0, but the STAT mode 2 window is
    // only reported from dot 4 and mode 3 from dot 84.
    if (dot_ < 4) {
        return 0;
    }
    if (dot_ < mode2_end) {
        return 2;
    }
    if (dot_ < mode3_end_) {
        return 3;
    }
    return 0;
}

void ppu_t::update_lyc_coincidence() noexcept {
    const u8 ly = bus_.read_ppu(0xFF44);
    const bool lcd_enabled = (bus_.read_ppu(0xFF40) & 0x80u) != 0;
    const bool is_line0 = (first_scanline_ && ly == 0);
    const bool is_startup_line = (post_first_scanline_ && ly < 144 && !is_line0);
    if (lcd_enabled) {
        // During the startup frame the LY/STAT comparison lags the counter
        // update, so the LYC coincidence is not reported in the first dots of
        // a line.
        if (is_startup_line && dot_ < 4) {
            lyc_coincidence_ = false;
        } else {
            lyc_coincidence_ = (ly == bus_.read_ppu(0xFF45));
        }
    }
}

void ppu_t::update_write_blocking_windows() noexcept {
    const u8 ly = bus_.read_ppu(0xFF44);
    const bool lcd_enabled = (bus_.read_ppu(0xFF40) & 0x80u) != 0;
    const bool is_line0 = (first_scanline_ && ly == 0);
    // On DMG hardware the CPU bus blocking for writes does not use the same
    // windows as for reads: the OAM scan ends at dot 80, but the STAT mode 3
    // window only starts at dot 84. OAM writes therefore become accessible
    // again in that gap while OAM reads stay blocked, and VRAM writes are
    // accepted until mode 3 starts while VRAM reads are blocked from the end
    // of the OAM scan onwards.
    unsigned stat_mode2_start = 4;
    unsigned stat_mode3_start = 84;
    if (is_line0) {
        // The first scanline after enabling the LCD has no OAM scan at all.
        stat_mode2_start = 80;
        stat_mode3_start = 80;
    }
    const bool rendering = lcd_enabled && ly < 144;
    const bool oam_write_blocked =
        rendering && ((dot_ >= stat_mode2_start && dot_ < 80u) ||
                      (dot_ >= stat_mode3_start && dot_ < mode3_end_));
    const bool vram_write_blocked =
        rendering && dot_ >= stat_mode3_start && dot_ < mode3_end_;
    bus_.set_ppu_write_blocking(oam_write_blocked, vram_write_blocked);
}

void ppu_t::update_stat_interrupts() noexcept {
    const u8 stat = bus_.read_ppu(0xFF41);
    const u8 mode = static_cast<u8>(static_cast<unsigned>(stat) & 0x03u);
    u8 signal = 0;
    if (lcd_enabled_) {
        if ((mode == 0) && (static_cast<unsigned>(stat) & 0x08u)) {
            signal = 1;
        }
        if ((mode == 1) && (static_cast<unsigned>(stat) & 0x10u)) {
            signal = 1;
        }
        if ((mode == 2) && (static_cast<unsigned>(stat) & 0x20u)) {
            signal = 1;
        }
    }
    if (lyc_coincidence_ && (static_cast<unsigned>(stat) & 0x40u)) {
        signal = 1;
    }

    if (signal && !last_stat_signal_) {
        request_stat_interrupt();
    }
    last_stat_signal_ = signal;
}

void ppu_t::request_stat_interrupt() noexcept {
    bus_.request_interrupt(0x02);
}

void ppu_t::render_scanline(const u8 line) noexcept {
    std::array<u8, width> background_color{};
    render_background(line, background_color);
    render_sprites(line, background_color);
}

void ppu_t::render_background(const u8 line, std::array<u8, width>& background_color) noexcept {
    const u8 lcdc = bus_.read_ppu(0xFF40);
    const u8 scy = bus_.read_ppu(0xFF42);
    const u8 scx = bus_.read_ppu(0xFF43);
    const u8 bg_palette = bus_.read_ppu(0xFF47);
    const bool unsigned_tiles = (static_cast<unsigned>(lcdc) & 0x10u) != 0;
    const u16 tile_map = (static_cast<unsigned>(lcdc) & 0x08u) ? 0x9C00 : 0x9800;
    const u16 tile_data = unsigned_tiles ? 0x8000 : 0x9000;
    const bool window_enabled = (static_cast<unsigned>(lcdc) & 0x20u) != 0;
    const u8 wy = bus_.read_ppu(0xFF4A);
    const u8 wx = bus_.read_ppu(0xFF4B);
    const u16 window_map = (static_cast<unsigned>(lcdc) & 0x40u) ? 0x9C00 : 0x9800;
    bool window_used = false;
    for (unsigned x = 0; x < width; ++x) {
        const unsigned px = (x + static_cast<unsigned>(scx)) & 0xFFu;
        const unsigned py = (static_cast<unsigned>(line) + static_cast<unsigned>(scy)) & 0xFFu;
        const bool background_enabled = (static_cast<unsigned>(lcdc) & 0x01u) != 0;
        const bool in_window =
            background_enabled && window_enabled && line >= wy && wx < 167 && x + 7 >= wx;
        if (!background_enabled) {
            background_color.at(x) = 0;
            frame_.at((line * width) + x) = 0;
            continue;
        }
        const unsigned window_x = in_window ? x + 7 - wx : px;
        const unsigned window_y = in_window ? window_line_ : py;
        window_used = window_used || in_window;
        const u16 map = static_cast<u16>((in_window ? window_map : tile_map) +
                                         ((window_y / 8) * 32) + (window_x / 8));
        const u8 tile = bus_.read_ppu(map);
        const u16 tile_address =
            unsigned_tiles ? static_cast<u16>(tile_data + (tile * 16))
                           : static_cast<u16>(0x9000 + (static_cast<std::int8_t>(tile) * 16));
        const u8 low = bus_.read_ppu(static_cast<u16>(tile_address + ((window_y & 7u) * 2u)));
        const u8 high = bus_.read_ppu(static_cast<u16>(tile_address + ((window_y & 7u) * 2u) + 1u));
        const unsigned bit = 7u - (window_x & 7u);
        const u8 color = static_cast<u8>(((static_cast<unsigned>(high) >> bit) & 2u) |
                                         ((static_cast<unsigned>(low) >> bit) & 1u));
        background_color.at(x) = color;
        frame_.at((line * width) + x) =
            static_cast<u8>((static_cast<unsigned>(bg_palette) >> (static_cast<unsigned>(color) * 2u)) & 3u);
    }

    if (window_used) {
        ++window_line_;
    }
}

void ppu_t::render_sprites(const u8 line, const std::array<u8, width>& background_color) noexcept {
    const u8 lcdc = bus_.read_ppu(0xFF40);
    if ((static_cast<unsigned>(lcdc) & 0x02u) == 0) {
        return;
    }
    const unsigned sprite_height = (static_cast<unsigned>(lcdc) & 0x04u) ? 16 : 8;
    struct sprite {
        int x;
        unsigned index;
    };
    std::array<sprite, 10> selected{};
    unsigned selected_count = 0;
    for (unsigned i = 0; i < 40 && selected_count < selected.size(); ++i) {
        const int sy = static_cast<int>(bus_.read_ppu(static_cast<u16>(0xFE00 + (i * 4)))) - 16;
        const int sx = static_cast<int>(bus_.read_ppu(static_cast<u16>(0xFE01 + (i * 4)))) - 8;
        if (std::cmp_less(line, sy) ||
            static_cast<int>(line) >= sy + static_cast<int>(sprite_height)) {
            continue;
        }
        selected.at(selected_count++) = {sx, i};
    }

    // Draw lower-priority sprites first. On DMG, the smallest X coordinate
    // wins, with OAM order breaking ties.
    std::sort(selected.begin(), selected.begin() + selected_count,
              [](const sprite& lhs, const sprite& rhs) noexcept {
                  return lhs.x != rhs.x ? lhs.x > rhs.x : lhs.index > rhs.index;
              });
    for (unsigned n = 0; n < selected_count; ++n) {
        const unsigned i = selected.at(n).index;
        const int sx = selected.at(n).x;
        const int sy = static_cast<int>(bus_.read_ppu(static_cast<u16>(0xFE00 + (i * 4)))) - 16;
        const u8 tile = bus_.read_ppu(static_cast<u16>(0xFE02 + (i * 4)));
        const u8 flags = bus_.read_ppu(static_cast<u16>(0xFE03 + (i * 4)));
        auto row = static_cast<unsigned>(static_cast<int>(line) - sy);
        if (static_cast<unsigned>(flags) & 0x40u) {
            row = sprite_height - 1 - row;
        }
        const u8 sprite_tile = static_cast<u8>((static_cast<unsigned>(lcdc) & 0x04u)
                                                   ? (static_cast<unsigned>(tile) & 0xFEu)
                                                   : static_cast<unsigned>(tile));
        const u16 address =
            static_cast<u16>(0x8000u + (static_cast<unsigned>(sprite_tile) * 16u) + (row * 2u));
        const u8 low = bus_.read_ppu(address);
        const u8 high = bus_.read_ppu(static_cast<u16>(address + 1u));
        const u8 palette = bus_.read_ppu((static_cast<unsigned>(flags) & 0x10u) ? 0xFF49u : 0xFF48u);
        for (unsigned px = 0; px < 8; ++px) {
            const int screen_x = sx + static_cast<int>(px);
            if (screen_x < 0 || std::cmp_greater_equal(screen_x, width)) {
                continue;
            }
            const unsigned bit = (static_cast<unsigned>(flags) & 0x20u) ? px : (7u - px);
            const u8 color = static_cast<u8>(((static_cast<unsigned>(high) >> bit) & 2u) |
                                             ((static_cast<unsigned>(low) >> bit) & 1u));
            if (color == 0) {
                continue;
            }
            const auto pixel_x = static_cast<std::size_t>(screen_x);
            const auto pixel_index = (static_cast<std::size_t>(line) * width) + pixel_x;
            if ((static_cast<unsigned>(lcdc) & 0x01u) &&
                (static_cast<unsigned>(flags) & 0x80u) && background_color.at(pixel_x) != 0) {
                continue;
            }
            frame_.at(pixel_index) = static_cast<u8>(
                (static_cast<unsigned>(palette) >> (static_cast<unsigned>(color) * 2u)) & 3u);
        }
    }
}
} // namespace gb
