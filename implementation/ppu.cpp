#include "ppu.h"

#include <algorithm>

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
    lcd_enabled_ = true;
    frame_.fill(0);
    bus_.write_ppu(0xFF44, 0);
    bus_.write_ppu(0xFF41, 0x80);
    update_stat();
}

void ppu_t::tick() noexcept {
    const u8 lcdc = bus_.read_ppu(0xFF40);
    const bool lcd_on = (lcdc & 0x80) != 0;
    if (!lcd_on) {
        if (lcd_enabled_) {
            lcd_enabled_ = false;
            first_scanline_ = false;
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
        dot_ = 0;
        window_line_ = 0;
        bus_.write_ppu(0xFF44, 0);
        update_stat();
    }

    const u8 ly = bus_.read_ppu(0xFF44);
    ++dot_;

    if (dot_ == 80 && ly < 144) {
        const u8 active_lcdc = bus_.read_ppu(0xFF40);
        const u8 scx = bus_.read_ppu(0xFF43);
        const u8 wx = bus_.read_ppu(0xFF4B);
        const u8 wy = bus_.read_ppu(0xFF4A);
        const bool window =
            (active_lcdc & 0x21) == 0x21 && ly >= wy && wx < 167;

        unsigned sprite_penalty_dots = 0;
        if (active_lcdc & 0x02) {
            const unsigned sprite_height = (active_lcdc & 0x04) ? 16 : 8;
            std::array<int, 10> sprites_x{};
            unsigned sprite_count = 0;
            for (unsigned i = 0; i < 40 && sprite_count < 10; ++i) {
                const int sy =
                    static_cast<int>(bus_.read_ppu(static_cast<u16>(0xFE00 + i * 4))) - 16;
                if (static_cast<int>(ly) >= sy &&
                    static_cast<int>(ly) < sy + static_cast<int>(sprite_height)) {
                    sprites_x[sprite_count++] =
                        static_cast<int>(bus_.read_ppu(static_cast<u16>(0xFE00 + i * 4 + 1)));
                }
            }
            std::array<int, 23> buckets{};
            const int fine_scx = scx & 7;
            unsigned total = 0;
            for (unsigned i = 0; i < sprite_count; ++i) {
                const int x = sprites_x[i];
                if (x >= 168)
                    continue;
                const int bucket = (x + fine_scx) >> 3;
                if (bucket >= 0 && static_cast<std::size_t>(bucket) < buckets.size()) {
                    const int stall = 5 - ((x + fine_scx) & 7);
                    if (stall > buckets[static_cast<std::size_t>(bucket)])
                        buckets[static_cast<std::size_t>(bucket)] = stall;
                }
                total += 6;
            }
            for (const int b : buckets)
                total += static_cast<unsigned>(b);
            sprite_penalty_dots = (total / 4) * 4;
        }
        const unsigned mode3_length = 172 + (scx & 7) + sprite_penalty_dots + (window ? 6 : 0);
        mode3_end_ = std::min(369u, 80u + mode3_length);
    }

    if (dot_ == mode3_end_ && ly < 144)
        render_scanline(ly);

    const unsigned line_dots = (first_scanline_ && ly == 0) ? 452u : 456u;
    if (dot_ >= line_dots) {
        dot_ = 0;
        first_scanline_ = false;
        const u8 next = static_cast<u8>(ly + 1);
        bus_.write_ppu(0xFF44, next >= 154 ? 0 : next);
        if (next == 144) {
            window_line_ = 0;
            bus_.request_interrupt(0x01);
            frame_ready_ = true;
        }
    }
    update_stat();
}

void ppu_t::update_stat() noexcept {
    const u8 ly = bus_.read_ppu(0xFF44);
    u8 stat = bus_.read_ppu(0xFF41);
    const bool lcd_enabled = (bus_.read_ppu(0xFF40) & 0x80) != 0;

    u8 mode = 0;
    if (!lcd_enabled) {
        mode = 0;
    } else if (ly >= 144) {
        mode = 1;
    } else if (first_scanline_ && dot_ < 80) {
        mode = 0;
    } else if (dot_ < 80) {
        mode = 2;
    } else if (dot_ < mode3_end_) {
        mode = 3;
    } else {
        mode = 0;
    }

    stat = static_cast<u8>((stat & 0xFC) | mode);

    if (lcd_enabled) {
        lyc_coincidence_ = (ly == bus_.read_ppu(0xFF45));
    }

    stat = static_cast<u8>((stat & ~0x04) | (lyc_coincidence_ ? 0x04 : 0x00));
    bus_.write_ppu(0xFF41, static_cast<u8>(stat | 0x80));
    bus_.set_ppu_state(mode, lcd_enabled);

    u8 signal = 0;
    if (lcd_enabled) {
        if ((mode == 0) && (stat & 0x08))
            signal = 1;
        if ((mode == 1) && (stat & 0x10))
            signal = 1;
        if ((mode == 2) && (stat & 0x20))
            signal = 1;
    }
    if (lyc_coincidence_ && (stat & 0x40))
        signal = 1;

    if (signal && !last_stat_signal_)
        request_stat_interrupt();
    last_stat_signal_ = signal;
}

void ppu_t::request_stat_interrupt() noexcept {
    bus_.request_interrupt(0x02);
}

void ppu_t::render_scanline(const u8 line) noexcept {
    const u8 lcdc = bus_.read_ppu(0xFF40);
    const u8 scy = bus_.read_ppu(0xFF42);
    const u8 scx = bus_.read_ppu(0xFF43);
    const u8 bg_palette = bus_.read_ppu(0xFF47);
    const bool unsigned_tiles = (lcdc & 0x10) != 0;
    const u16 tile_map = (lcdc & 0x08) ? 0x9C00 : 0x9800;
    const u16 tile_data = unsigned_tiles ? 0x8000 : 0x9000;
    const bool window_enabled = (lcdc & 0x20) != 0;
    const u8 wy = bus_.read_ppu(0xFF4A);
    const u8 wx = bus_.read_ppu(0xFF4B);
    const u16 window_map = (lcdc & 0x40) ? 0x9C00 : 0x9800;
    bool window_used = false;
    std::array<u8, width> background_color{};
    for (unsigned x = 0; x < width; ++x) {
        const unsigned px = (x + scx) & 0xFF;
        const unsigned py = (line + scy) & 0xFF;
        const bool background_enabled = (lcdc & 0x01) != 0;
        const bool in_window =
            background_enabled && window_enabled && line >= wy && wx < 167 && x + 7 >= wx;
        if (!background_enabled) {
            background_color[x] = 0;
            frame_[line * width + x] = 0;
            continue;
        }
        const unsigned window_x = in_window ? x + 7 - wx : px;
        const unsigned window_y = in_window ? window_line_ : py;
        window_used = window_used || in_window;
        const u16 map = static_cast<u16>((in_window ? window_map : tile_map) + (window_y / 8) * 32 +
                                         window_x / 8);
        const u8 tile = bus_.read_ppu(map);
        const u16 tile_address =
            unsigned_tiles ? static_cast<u16>(tile_data + tile * 16)
                           : static_cast<u16>(0x9000 + static_cast<std::int8_t>(tile) * 16);
        const u8 low = bus_.read_ppu(static_cast<u16>(tile_address + (window_y & 7) * 2));
        const u8 high = bus_.read_ppu(static_cast<u16>(tile_address + (window_y & 7) * 2 + 1));
        const unsigned bit = 7 - (window_x & 7);
        const u8 color = static_cast<u8>(((high >> bit) & 2) | ((low >> bit) & 1));
        background_color[x] = color;
        frame_[line * width + x] = static_cast<u8>((bg_palette >> (color * 2)) & 3);
    }

    if (window_used)
        ++window_line_;

    if ((lcdc & 0x02) == 0)
        return;
    const unsigned sprite_height = (lcdc & 0x04) ? 16 : 8;
    struct sprite {
        int x;
        unsigned index;
    };
    std::array<sprite, 10> selected{};
    unsigned selected_count = 0;
    for (unsigned i = 0; i < 40 && selected_count < selected.size(); ++i) {
        const int sy = static_cast<int>(bus_.read_ppu(static_cast<u16>(0xFE00 + i * 4))) - 16;
        const int sx = static_cast<int>(bus_.read_ppu(static_cast<u16>(0xFE01 + i * 4))) - 8;
        if (static_cast<int>(line) < sy ||
            static_cast<int>(line) >= sy + static_cast<int>(sprite_height))
            continue;
        selected[selected_count++] = {sx, i};
    }

    // Draw lower-priority sprites first. On DMG, the smallest X coordinate
    // wins, with OAM order breaking ties.
    std::sort(selected.begin(), selected.begin() + selected_count,
              [](const sprite& lhs, const sprite& rhs) noexcept {
                  return lhs.x != rhs.x ? lhs.x > rhs.x : lhs.index > rhs.index;
              });
    for (unsigned n = 0; n < selected_count; ++n) {
        const unsigned i = selected[n].index;
        const int sx = selected[n].x;
        const int sy = static_cast<int>(bus_.read_ppu(static_cast<u16>(0xFE00 + i * 4))) - 16;
        const u8 tile = bus_.read_ppu(static_cast<u16>(0xFE02 + i * 4));
        const u8 flags = bus_.read_ppu(static_cast<u16>(0xFE03 + i * 4));
        unsigned row = static_cast<unsigned>(static_cast<int>(line) - sy);
        if (flags & 0x40)
            row = sprite_height - 1 - row;
        const u8 sprite_tile = static_cast<u8>((lcdc & 0x04) ? tile & 0xFE : tile);
        const u16 address =
            static_cast<u16>(0x8000u + static_cast<unsigned>(sprite_tile) * 16u + row * 2u);
        const u8 low = bus_.read_ppu(address);
        const u8 high = bus_.read_ppu(static_cast<u16>(address + 1));
        const u8 palette = bus_.read_ppu((flags & 0x10) ? 0xFF49 : 0xFF48);
        for (unsigned px = 0; px < 8; ++px) {
            const int screen_x = sx + static_cast<int>(px);
            if (screen_x < 0 || screen_x >= static_cast<int>(width))
                continue;
            const unsigned bit = (flags & 0x20) ? px : 7 - px;
            const u8 color = static_cast<u8>(((high >> bit) & 2) | ((low >> bit) & 1));
            if (color == 0)
                continue;
            const auto pixel_x = static_cast<std::size_t>(screen_x);
            const auto pixel_index = static_cast<std::size_t>(line) * width + pixel_x;
            if ((lcdc & 0x01) && (flags & 0x80) && background_color[pixel_x] != 0)
                continue;
            frame_[pixel_index] = static_cast<u8>((palette >> (color * 2)) & 3);
        }
    }
}
} // namespace gb
