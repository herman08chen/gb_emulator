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
    last_stat_signal_ = false;
    frame_.fill(0);
    bus_.write_ppu(0xFF44, 0);
    bus_.write_ppu(0xFF41, 0x02);
    update_stat();
}

void ppu_t::tick() noexcept {
    const u8 lcdc = bus_.read_ppu(0xFF40);
    if ((lcdc & 0x80) == 0) {
        dot_ = 0;
        window_line_ = 0;
        bus_.write_ppu(0xFF44, 0);
        update_stat();
        return;
    }

    const u8 ly = bus_.read_ppu(0xFF44);
    ++dot_;
    if (dot_ == 80 && ly < 144) {
        const u8 active_lcdc = bus_.read_ppu(0xFF40);
        unsigned sprite_count = 0;
        if (active_lcdc & 0x02) {
            const unsigned sprite_height = (active_lcdc & 0x04) ? 16 : 8;
            for (unsigned i = 0; i < 40 && sprite_count < 10; ++i) {
                const int sy =
                    static_cast<int>(bus_.read_ppu(static_cast<u16>(0xFE00 + i * 4))) - 16;
                if (static_cast<int>(ly) >= sy &&
                    static_cast<int>(ly) < sy + static_cast<int>(sprite_height))
                    ++sprite_count;
            }
        }
        // CGB: sprite overflow flag $FF4C, only when cgb_mode_
        if (bus_.cgb_mode() && sprite_count > 10) {
            bus_.write_ppu(0xFF4C, bus_.read_ppu(0xFF4C) | 0x01); // Set overflow flag
        } else if (bus_.cgb_mode()) {
            bus_.write_ppu(0xFF4C, bus_.read_ppu(0xFF4C) & ~0x01); // Clear overflow flag
        }
        const u8 wx = bus_.read_ppu(0xFF4B);
        const bool window = (active_lcdc & 0x21) == 0x21 && ly >= bus_.read_ppu(0xFF4A) && wx < 167;
        const unsigned mode3_length =
            172 + (bus_.read_ppu(0xFF43) & 7) + sprite_count * 6 + (window ? 6 : 0);
        mode3_end_ = std::min(369u, 80u + mode3_length);
    }
    if (dot_ == mode3_end_ && ly < 144)
        render_scanline(ly);
    if (dot_ >= 456) {
        dot_ = 0;
        const u8 next = static_cast<u8>(ly + 1);
        bus_.write_ppu(0xFF44, next >= 154 ? 0 : next);
        if (next == 144)
            window_line_ = 0;
        if (next == 144) {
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
    const u8 mode = !lcd_enabled ? 0 : ly >= 144 ? 1 : dot_ < 80 ? 2 : dot_ < mode3_end_ ? 3 : 0;
    stat = static_cast<u8>((stat & 0xFC) | mode);
    stat = static_cast<u8>(stat & ~0x04);
    if (ly == bus_.read_ppu(0xFF45))
        stat |= 0x04;
    bus_.write_ppu(0xFF41, static_cast<u8>(stat | 0x80));
    bus_.set_ppu_state(mode, lcd_enabled);

    const u8 signal =
        static_cast<u8>(((mode == 0) && (stat & 0x08)) || ((mode == 1) && (stat & 0x10)) ||
                        ((mode == 2) && (stat & 0x20)) || ((stat & 0x04) && (stat & 0x40)));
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
// CGB: 3 background + 3 sprite palettes via $FF48-$FF4B, active only in CGB mode
    bool cgb_mode = bus_.cgb_mode();
    u8 bg_palette_sel = 0;
    u8 spr_palette_sel = 0;
    if (cgb_mode) {
        bg_palette_sel = bus_.read_ppu(0xFF48);
        spr_palette_sel = bus_.read_ppu(0xFF4B) & 0x03;
    }
    const bool unsigned_tiles = (lcdc & 0x10) != 0;
// CGB: tile set 1 switching via $FF40 bit 1, only when cgb_mode_
    bool cgb_tileset1 = false;
    if (cgb_mode) {
        cgb_tileset1 = (lcdc & 0x02) != 0;
    }
    u16 tile_map = (lcdc & 0x08) ? 0x9C00 : 0x9800;
    // CGB tile set 1: when bit 1 of $FF40 is set, use alternate tile set
    if (cgb_mode && cgb_tileset1) {
        // Swap tile map between 0x9800 and 0x9C00
        if (tile_map == 0x9800)
            tile_map = 0x9C00;
        else if (tile_map == 0x9C00)
            tile_map = 0x9800;
    }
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
// CGB: window enable via $FF4B bit 3, only when cgb_mode_
    bool cgb_window_enabled = false;
    if (cgb_mode) {
        cgb_window_enabled = (bus_.read_ppu(0xFF4B) & 0x08) != 0;
    }
    const bool in_window =
        background_enabled && (window_enabled || cgb_window_enabled) && line >= wy && wx < 167 && x + 7 >= wx;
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
        // CGB: 3 background + 3 sprite palettes via $FF48-$FF4B, only when cgb_mode_
        u8 final_color;
        if (cgb_mode) {
            // Use background palette select to determine which palette to use
            u8 palette_index = bg_palette_sel & 0x03;
            if (palette_index < 3) {
                // Color encoding: color 0 is transparent, colors 1-4 use 2-bit index
                // Simple mapping: the color index from tile determines which color
                final_color = bg_palette_[palette_index * 5 + color]; // placeholder
            } else {
                final_color = bg_palette >> (color * 2) & 3;
            }
        } else {
            final_color = bg_palette >> (color * 2) & 3;
        }
        background_color[x] = color;
        frame_[line * width + x] = final_color;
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
