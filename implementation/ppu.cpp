#include "ppu.h"

#include <algorithm>
#include <utility>

#include "memory_bus.h"

// DMG PPU — see ppu.h for the overview and docs/ppu.md for the timing model.
//
// Conventions used in this file
// -----------------------------
// * `dot_` is the number of dots of the current scanline that have elapsed
//   after the current tick ("line dot"). It is 0 in the tick in which LY
//   changes; the line's remaining dots are 1..455 (1..451 on the start-up
//   line after the LCD is switched on).
// * The CPU performs its bus access at the end of each machine cycle, after
//   the PPU has processed the four dots of that machine cycle. On every
//   scanline the CPU therefore samples the PPU at line dots 0, 4, 8, ...
//   A CPU read observes what update_status() published after the last dot.
// * CPU writes to rendering registers reach the PPU's own copy of the
//   register after a register-specific latency (ppu_t::latency_*).

namespace gb {
namespace {
using u8 = std::uint8_t;
using u16 = std::uint16_t;

// Register indices (address - 0xFF00) and addresses.
constexpr u8 io_lcdc = 0x40;
constexpr u8 io_scy = 0x42;
constexpr u8 io_scx = 0x43;
constexpr u8 io_bgp = 0x47;
constexpr u8 io_obp0 = 0x48;
constexpr u8 io_obp1 = 0x49;
constexpr u8 io_wy = 0x4A;
constexpr u8 io_wx = 0x4B;
// Pseudo register: the CGB object fetcher's copy of LCDC.2 (OBJ size).
constexpr u8 io_obj_size = 0xF0;
constexpr u16 reg_lcdc = 0xFF40;
constexpr u16 reg_stat = 0xFF41;
constexpr u16 reg_ly = 0xFF44;
constexpr u16 reg_lyc = 0xFF45;

// LCDC bits.
constexpr unsigned lcdc_bg_enable = 0x01;
constexpr unsigned lcdc_obj_enable = 0x02;
constexpr unsigned lcdc_obj_size = 0x04;
constexpr unsigned lcdc_bg_map = 0x08;
constexpr unsigned lcdc_tile_data = 0x10;
constexpr unsigned lcdc_win_enable = 0x20;
constexpr unsigned lcdc_win_map = 0x40;
constexpr unsigned lcdc_lcd_enable = 0x80;

// STAT bits.
constexpr unsigned stat_mode0_irq = 0x08;
constexpr unsigned stat_mode1_irq = 0x10;
constexpr unsigned stat_mode2_irq = 0x20;
constexpr unsigned stat_lyc_irq = 0x40;
constexpr unsigned stat_lyc_flag = 0x04;

// OAM attribute bits.
constexpr unsigned attr_palette = 0x10;
constexpr unsigned attr_xflip = 0x20;
constexpr unsigned attr_yflip = 0x40;
constexpr unsigned attr_behind_bg = 0x80;
// CGB OAM attribute and BG map attribute bits.
constexpr unsigned attr_cgb_palette = 0x07;
constexpr unsigned attr_bank = 0x08;
constexpr unsigned attr_bg_priority = 0x80;

constexpr u8 irq_vblank = 0x01;
constexpr u8 irq_stat = 0x02;

constexpr unsigned no_mode3_end = ~0u;
// Pixel position at the start of mode 3: 8 junk pixels plus the fine scroll
// are shifted out before position 0.
constexpr int junk_start_position = -16;
// CGB-D/E: LY reads 0 two dots later on line 153 than on the DMG (SameBoy).
constexpr unsigned cgb_line153_ly_dots = 6;
// Window X values: 166 and above never activate the window during mode 3.
constexpr unsigned wx_no_activation = 166;
// On a CGB WX = 166 still activates the window (SameBoy: "166 on the CGB
// behaves a bit weird", unverified); 167 and above never do.
constexpr unsigned cgb_wx_no_activation = 167;

[[nodiscard]] constexpr u8 palette_shade(const u8 palette, const unsigned color) noexcept {
    return static_cast<u8>((static_cast<unsigned>(palette) >> (color * 2u)) & 3u);
}

// Color of pixel `i` (0 = leftmost) of a tile row given its two bitplanes.
[[nodiscard]] constexpr u8 tile_pixel(const u8 low, const u8 high, const unsigned i) noexcept {
    const unsigned bit = 7u - i;
    return static_cast<u8>((((static_cast<unsigned>(high) >> bit) & 1u) << 1u) |
                           ((static_cast<unsigned>(low) >> bit) & 1u));
}

// The 8-bit comparison the PPU makes between WX and a pixel position.
[[nodiscard]] constexpr bool wx_matches(const u8 wx, const int position, const int offset) noexcept {
    return static_cast<unsigned>(wx) == (static_cast<unsigned>(position + offset) & 0xFFu);
}
} // namespace

ppu_t::ppu_t(memory_bus_t& bus) noexcept : bus_(bus) {
    reset();
}

ppu_t::u8 ppu_t::vram(const unsigned bank, const u16 address) const noexcept {
    // The PPU addresses VRAM banks directly; VBK only affects the CPU.
    return bus_.vram_byte(bank, static_cast<u16>(address - 0x8000u));
}

ppu_t::u8 ppu_t::oam(const unsigned offset) const noexcept {
    // While OAM DMA runs it owns the OAM bus and the PPU reads 0xFF.
    if (bus_.dma_active()) {
        return 0xFF;
    }
    return bus_.read_ppu(static_cast<u16>(0xFE00u + offset));
}

void ppu_t::load_registers() noexcept {
    lcdc_ = bus_.read_ppu(reg_lcdc);
    lcdc_fetch_ = lcdc_;
    obj_size_tall_ = (static_cast<unsigned>(lcdc_) & lcdc_obj_size) != 0;
    scy_ = bus_.read_ppu(0xFF42);
    scx_ = bus_.read_ppu(0xFF43);
    bgp_ = bus_.read_ppu(0xFF47);
    obp0_ = bus_.read_ppu(0xFF48);
    obp1_ = bus_.read_ppu(0xFF49);
    wy_ = bus_.read_ppu(0xFF4A);
    wx_ = bus_.read_ppu(0xFF4B);
    wx_just_changed_ = false;
    pending_count_ = 0;
    std::array<memory_bus_t::ppu_register_write, memory_bus_t::max_ppu_register_writes> discard{};
    (void)bus_.take_ppu_register_writes(discard);
}

// ---------------------------------------------------------------------------
// Register writes
// ---------------------------------------------------------------------------
void ppu_t::receive_register_writes() noexcept {
    wx_just_changed_ = false;
    tile_sel_glitch_ = false;
    tile_sel_set_glitch_ = false;

    std::array<memory_bus_t::ppu_register_write, memory_bus_t::max_ppu_register_writes> writes{};
    const std::size_t count = bus_.take_ppu_register_writes(writes);
    for (std::size_t i = 0; i < count && pending_count_ < pending_.size(); ++i) {
        unsigned latency = cgb_hw_ ? cgb_latency_window : latency_window;
        switch (writes.at(i).index) {
        case io_lcdc:
            latency = cgb_hw_ ? cgb_latency_lcdc : latency_lcdc;
            break;
        case io_scy:
            latency = cgb_hw_ ? cgb_latency_scy : latency_scy;
            break;
        case io_scx:
            latency = cgb_hw_ ? cgb_latency_scx : latency_scx;
            break;
        case io_bgp:
        case io_obp0:
        case io_obp1:
            latency = cgb_hw_ ? cgb_latency_palette : latency_palette;
            break;
        default:
            break;
        }
        pending_.at(pending_count_++) = {writes.at(i).index, writes.at(i).value,
                                         static_cast<u8>(latency), false,};
        if (cgb_hw_ && writes.at(i).index == io_lcdc && pending_count_ < pending_.size()) {
            // The object fetcher's view of LCDC.2 has its own latency.
            pending_.at(pending_count_++) = {io_obj_size, writes.at(i).value,
                                             static_cast<u8>(cgb_latency_obj_size), false,};
        }
    }

    // Apply the writes that land in this dot. A write may schedule a second
    // stage for the next dot, which must not be applied in this one.
    const std::size_t pending = pending_count_;
    std::size_t kept = 0;
    std::array<pending_write, 16> next{};
    for (std::size_t i = 0; i < pending; ++i) {
        pending_write write = pending_.at(i);
        if (write.delay == 0) {
            const std::size_t before = pending_count_;
            apply_register_write(write);
            // A settle stage appended by apply_register_write() lands next dot.
            for (std::size_t j = before; j < pending_count_; ++j) {
                next.at(kept++) = pending_.at(j);
            }
            pending_count_ = before;
        } else {
            --write.delay;
            next.at(kept++) = write;
        }
    }
    pending_ = next;
    pending_count_ = kept;
}

void ppu_t::apply_register_write(const pending_write& write) noexcept {
    switch (write.index) {
    case io_lcdc: {
        if (write.settle) {
            lcdc_ = write.value;
            break;
        }
        if (cgb_hw_) {
            // The CGB has none of the DMG's LCDC access-conflict effects.
            // Clearing TILE_SEL glitches a bitplane read in the same dot.
            tile_sel_glitch_ = (lcdc_fetch_ & lcdc_tile_data) != 0 && (write.value & lcdc_tile_data) == 0;
            if (tile_sel_glitch_) {
                // Clearing TILE_SEL latches the byte on the PPU's VRAM data
                // bus (the last byte it read) as the source of the "set"
                // glitch; a bitplane 1 read in this very dot latches the old
                // tile's data instead (fetcher_dot).
                t_.last_bitplane1 = t_.last_vram_read;
            }
            tile_sel_set_glitch_ = (lcdc_fetch_ & lcdc_tile_data) == 0 && (write.value & lcdc_tile_data) != 0;
            lcdc_ = write.value;
            lcdc_fetch_ = write.value;
            break;
        }
        // DMG access conflict. The fetchers (background/window tile fetch,
        // object tile fetch, OAM scan) see the new value from this dot on.
        // Window activation, object matching and pixel mixing see the old
        // value for one more dot, as if the write landed in the middle of
        // the dot, after those stages and before the fetcher step. Two
        // exceptions: while pixel 0 is about to be drawn, BG enable and a
        // cleared OBJ enable apply at once, and clearing OBJ enable during
        // an object fetch applies at once and aborts the fetch.
        // (DMG-blob; on DMG CPU B the mixer sees BG enable as old | new.)
        const unsigned old = lcdc_;
        // Window enable reads as old & new: clearing it stops a window
        // activation at once, setting it is delayed by the conflict dot.
        unsigned glitch = (old & ~lcdc_win_enable) | (old & write.value & lcdc_win_enable);
        const bool at_pixel_0 = t_.transferring && t_.position == 0;
        if (at_pixel_0) {
            glitch = (glitch & ~lcdc_bg_enable) | (write.value & lcdc_bg_enable);
        } else if constexpr (revision == dmg_revision::cpu_b) {
            glitch |= write.value & lcdc_bg_enable;
        }
        // An object fetch counts as in progress until its high bitplane read.
        const bool fetching_object =
            t_.obj_step != object_step::idle && t_.obj_step != object_step::merge;
        if ((old & lcdc_obj_enable) != 0 && (write.value & lcdc_obj_enable) == 0) {
            if (at_pixel_0 || fetching_object) {
                glitch &= ~lcdc_obj_enable;
            }
            if (fetching_object) {
                t_.object_fetch_aborted = true;
            }
        }
        if ((old & lcdc_win_enable) != 0 && (write.value & lcdc_win_enable) == 0 &&
            t_.window_being_fetched) {
            t_.window_insertion_glitch_disabled = true;
        }
        lcdc_fetch_ = write.value;
        lcdc_ = static_cast<u8>(glitch);
        pending_.at(pending_count_++) = {write.index, write.value, 0, true};
        break;
    }
    case io_bgp:
    case io_obp0:
    case io_obp1: {
        u8* palette_register = &obp1_;
        if (write.index == io_bgp) {
            palette_register = &bgp_;
        } else if (write.index == io_obp0) {
            palette_register = &obp0_;
        }
        u8& palette = *palette_register;
        if (write.settle || cgb_hw_) {
            // The old | new conflict value is a DMG effect.
            palette = write.value;
            break;
        }
        // DMG access conflict: for one dot the palette reads as old | new.
        palette = static_cast<u8>(palette | write.value);
        pending_.at(pending_count_++) = {write.index, write.value, 0, true};
        break;
    }
    case io_scy:
        scy_ = write.value;
        break;
    case io_scx:
        scx_ = write.value;
        break;
    case io_wy:
        wy_ = write.value;
        break;
    case io_obj_size:
        obj_size_tall_ = (static_cast<unsigned>(write.value) & lcdc_obj_size) != 0;
        break;
    case io_wx:
        wx_ = write.value;
        wx_just_changed_ = true;
        break;
    default:
        break;
    }
    if ((write.index == io_wy || write.index == io_lcdc) && lcd_on_ && ly_ < first_vblank_line) {
        wy_check();
    }
}

// ---------------------------------------------------------------------------
// Frame and line sequencing
// ---------------------------------------------------------------------------

// The state after reset is the post-boot-ROM state: the LCD is on and the PPU
// is at the start of line 0 of a normal (not start-up) frame.
void ppu_t::reset() noexcept {
    cgb_hw_ = bus_.cgb_hardware();
    cgb_mode_ = bus_.cgb_mode();
    last_stat_mode_ = 0;
    front_.fill(0);
    back_.fill(0);
    front_rgb_.fill(cgb_hw_ ? cgb_white : u16{0});
    back_rgb_.fill(cgb_hw_ ? cgb_white : u16{0});
    frame_ready_ = false;
    load_registers();
    dot_ = 0;
    ly_ = 0;
    lcd_on_ = true;
    startup_line_ = false;
    startup_frame_ = false;
    skip_frame_ = false;
    last_mode3_length_ = 0;
    stat_line_ = false;
    lyc_match_ = false;
    wy_triggered_ = false;
    t_ = {};
    t_.window_y = 0xFF;
    bus_.write_ppu(reg_ly, 0);
    bus_.write_ppu(reg_stat, 0x80);
    start_line();
    update_status();
}

void ppu_t::lcd_switched_off() noexcept {
    lcd_on_ = false;
    dot_ = 0;
    ly_ = 0;
    t_.transferring = false;
    object_count_ = 0;
    oam_scan_row_ = 0xFF;
    // The LCD shows a blank (white) screen while it is off.
    front_.fill(0);
    if (cgb_hw_) {
        front_rgb_.fill(cgb_white);
    }
    bus_.write_ppu(reg_ly, 0);
    update_status();
}

void ppu_t::lcd_switched_on() noexcept {
    lcd_on_ = true;
    startup_line_ = true;
    startup_frame_ = true;
    skip_frame_ = true; // the first frame after switching on is not shown
    dot_ = 0;
    ly_ = 0;
    wy_triggered_ = false;
    t_ = {};
    t_.window_y = 0xFF;
    bus_.write_ppu(reg_ly, 0);
    start_line();
}

void ppu_t::start_line() noexcept {
    // KEY0 only changes while the CGB boot ROM runs; sampling it per line is
    // enough to follow the switch to DMG compatibility mode.
    cgb_mode_ = bus_.cgb_mode();
    object_count_ = 0;
    t_.transferring = false;
    mode3_end_ = no_mode3_end;
}

// Entering VBlank also triggers the mode 2 STAT source when it is enabled:
// once in the last dot of line 143 and again together with the VBlank
// interrupt. It is an edge on the combined STAT line, so it only fires if the
// line is low at that moment.
void ppu_t::vblank_mode2_irq() noexcept {
    if (!stat_line_ && (static_cast<unsigned>(bus_.read_ppu(reg_stat)) & stat_mode2_irq) != 0) {
        bus_.request_interrupt(irq_stat);
    }
}

void ppu_t::wy_check() noexcept {
    if ((static_cast<unsigned>(lcdc_fetch_) & lcdc_win_enable) != 0 && wy_ == ly_) {
        wy_triggered_ = true;
    }
}

void ppu_t::tick() noexcept {
    receive_register_writes();
    const bool lcd_enabled = (static_cast<unsigned>(bus_.read_ppu(reg_lcdc)) & lcdc_lcd_enable) != 0;
    if (!lcd_enabled) {
        if (lcd_on_) {
            lcd_switched_off();
        }
        return;
    }
    if (!lcd_on_) {
        lcd_switched_on();
    }

    ++dot_;
    if (ly_ < first_vblank_line) {
        visible_line_dot();
    }

    const unsigned line_length = startup_line_ ? startup_line_dots : dots_per_line;
    if (dot_ >= line_length) {
        dot_ = 0;
        startup_line_ = false;
        ly_ = static_cast<u8>(ly_ + 1u);
        if (ly_ == lines_per_frame) {
            ly_ = 0;
            wy_triggered_ = false;
        }
        start_line();
        // On line 0 LY was already reset to 0 during line 153.
        bus_.write_ppu(reg_ly, ly_);
        if (ly_ < first_vblank_line) {
            wy_check();
        }
        if (ly_ == first_vblank_line) {
            startup_frame_ = false;
            if (skip_frame_) {
                skip_frame_ = false;
            } else {
                front_ = back_;
                if (cgb_hw_) {
                    front_rgb_ = back_rgb_;
                }
            }
            frame_ready_ = true;
        }
    } else if (ly_ == first_vblank_line && dot_ == vblank_irq_dot) {
        bus_.request_interrupt(irq_vblank);
        vblank_mode2_irq();
    } else if (ly_ == first_vblank_line - 1 && dot_ == dots_per_line - 1) {
        // Same dot on DMG and CGB. A halted CGB still sees this source one
        // machine cycle before the VBlank interrupt (Mooneye
        // vblank_stat_intr-C) because of its HALT wake-up sampling
        // (emulator_t::cpu_phase).
        vblank_mode2_irq();
    } else if (ly_ == lines_per_frame - 1 && dot_ == (cgb_hw_ ? cgb_line153_ly_dots : line153_ly_dots)) {
        // LY reads 0 for (almost) all of line 153; LYC=0 matches there.
        bus_.write_ppu(reg_ly, 0);
    }
    update_status();
}

// ---------------------------------------------------------------------------
// Visible scanlines: OAM scan (mode 2) and pixel transfer (mode 3).
// ---------------------------------------------------------------------------
void ppu_t::visible_line_dot() noexcept {
    if (!startup_line_) {
        // The WY condition is checked again right after the line starts.
        if (dot_ == 1) {
            wy_check();
        }
        // OAM scan: entry i is examined at line dot 3 + 2i. The start-up line
        // performs no OAM scan, so it shows no objects.
        if (dot_ >= oam_scan_first_entry_dot && (dot_ - oam_scan_first_entry_dot) % 2 == 0) {
            const unsigned entry = (dot_ - oam_scan_first_entry_dot) / 2;
            if (entry < oam_entries) {
                scan_oam_entry(entry);
            }
        }
    }
    if (dot_ == (startup_line_ ? startup_pipeline_start : pipeline_start)) {
        begin_transfer();
    }
    if (t_.transferring) {
        transfer_dot(t_, true);
        if (t_.transferring) {
            transfer_lookahead();
        } else {
            end_transfer();
        }
    }
}

void ppu_t::scan_oam_entry(const unsigned index) noexcept {
    if (object_count_ >= max_objects_per_line) {
        return;
    }
    const unsigned height_px = (static_cast<unsigned>(lcdc_fetch_) & lcdc_obj_size) != 0 ? 16u : 8u;
    const u8 y = oam(index * 4u);
    // The object covers the line when LY + 16 is in [Y, Y + height).
    const unsigned line = static_cast<unsigned>(ly_) + 16u;
    if (line < y || line >= static_cast<unsigned>(y) + height_px) {
        return;
    }
    const object entry{y, oam((index * 4u) + 1u), static_cast<u8>(index)};
    // Keep the list sorted by X; objects with equal X stay in OAM order.
    unsigned slot = object_count_;
    while (slot > 0 && objects_.at(slot - 1).x > entry.x) {
        objects_.at(slot) = objects_.at(slot - 1);
        --slot;
    }
    objects_.at(slot) = entry;
    ++object_count_;
}

void ppu_t::begin_transfer() noexcept {
    // The window state carries over from the previous line (WX = 166 quirk).
    const bool wx_triggered = t_.wx_triggered;
    const u8 window_y = t_.window_y;
    const u8 window_tile_x = t_.window_tile_x;
    const u8 last_bitplane1 = t_.last_bitplane1;
    const u8 last_vram_read = t_.last_vram_read;
    t_ = {};
    t_.last_bitplane1 = last_bitplane1;
    t_.last_vram_read = last_vram_read;
    t_.transferring = true;
    t_.position = junk_start_position;
    // The background FIFO starts with 8 junk pixels that are shifted out.
    t_.bg_fifo_size = 8;
    t_.fetcher = fetch_step::tile_1;
    t_.obj_step = object_step::idle;
    t_.wx_triggered = wx_triggered;
    t_.window_y = window_y;
    t_.window_tile_x = window_tile_x;
}

// Finds the dot at which STAT reports mode 0: `pipeline_lag` dots before the
// pipeline emits its last pixel. The pipeline is run ahead on a copy of its
// state; register writes that would land within those dots are not taken
// into account (they cannot change the outcome unless they change the
// remaining mode 3 duration, see docs/ppu.md).
void ppu_t::transfer_lookahead() noexcept {
    if (mode3_end_ != no_mode3_end ||
        t_.position < static_cast<int>(width) - static_cast<int>(pipeline_lag)) {
        return;
    }
    transfer_state ahead = t_;
    for (unsigned k = 1; k <= pipeline_lag; ++k) {
        transfer_dot(ahead, false);
        if (!ahead.transferring) {
            mode3_end_ = dot_ + k - pipeline_lag;
            return;
        }
    }
}

void ppu_t::end_transfer() noexcept {
    pipeline_last_dot_ = dot_;
    if (mode3_end_ == no_mode3_end) {
        mode3_end_ = dot_ - pipeline_lag;
    }
    const unsigned reference =
        startup_line_ ? mode3_reference_dot - (pipeline_start - startup_pipeline_start)
                      : mode3_reference_dot;
    last_mode3_length_ = mode3_end_ - reference;

    // If the window activation desynchronised the LCD from the pixel
    // position, the LCD repeats its last color for the remaining columns.
    const std::size_t row = static_cast<std::size_t>(ly_) * width;
    while (t_.lcd_x < width) {
        back_.at(row + t_.lcd_x) = t_.lcd_x == 0 ? palette_shade(bgp_, 0) : back_.at(row + t_.lcd_x - 1);
        if (cgb_hw_) {
            back_rgb_.at(row + t_.lcd_x) =
                t_.lcd_x == 0 ? bus_.cram_color(false, 0, back_.at(row)) : back_rgb_.at(row + t_.lcd_x - 1);
        }
        ++t_.lcd_x;
    }

    if (ly_ == first_vblank_line - 1) {
        t_.window_y = 0xFF;
    }
    // DMG WX = 166 quirk: the window is already triggered for the next line.
    if (!cgb_hw_ && wy_triggered_ && (static_cast<unsigned>(lcdc_fetch_) & lcdc_win_enable) != 0 &&
        wx_ == wx_no_activation) {
        t_.wx_triggered = true;
        t_.window_tile_x = 1;
        t_.window_y = static_cast<u8>(t_.window_y + 1u);
    } else {
        t_.wx_triggered = false;
    }
}

// One dot of mode 3, in the order the hardware evaluates it: window
// activation, object fetches, then pixel output and one fetcher step.
void ppu_t::transfer_dot(transfer_state& t, const bool commit) noexcept {
    if (t.obj_step != object_step::idle) {
        if (!object_dot(t)) {
            return;
        }
    } else if (t.window_stall) {
        t.window_stall = false;
    } else if (window_check(t)) {
        return;
    }

    for (;;) {
        // Objects whose X has been passed are dropped.
        const u8 match_x = object_match_x(t);
        while (t.next_object < object_count_ && objects_.at(t.next_object).x < match_x) {
            ++t.next_object;
        }
        // The CGB fetches objects (and pays the fetch penalty) even with
        // LCDC.1 clear; LCDC.1 only hides them when pixels are mixed.
        if ((!cgb_hw_ && (static_cast<unsigned>(lcdc_) & lcdc_obj_enable) == 0) || !object_matches(t)) {
            break;
        }
        t.obj_step = object_step::wait;
        if (!object_dot(t)) {
            return;
        }
    }

    render_pixel(t, commit);
    fetcher_dot(t);
    if (std::cmp_equal(t.position, width)) {
        t.transferring = false;
    }
}

// ---------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------

// Returns true when the activation stalls the rest of this dot.
bool ppu_t::window_check(transfer_state& t) const noexcept {
    if (!t.wx_triggered && wy_triggered_ && (static_cast<unsigned>(lcdc_) & lcdc_win_enable) != 0) {
        bool activate = false;
        if (wx_ == 0) {
            // WX = 0 activates during the junk/fine-scroll phase.
            activate = t.position == -7 ||
                       (t.position == junk_start_position && (scx_ & 7u) != 0) ||
                       (t.position >= junk_start_position + 1 && t.position <= -8);
        } else if (wx_ < (cgb_hw_ ? cgb_wx_no_activation : wx_no_activation)) {
            if (wx_matches(wx_, t.position, 7)) {
                activate = true;
            } else if (!cgb_hw_ && wx_matches(wx_, t.position, 6) && !wx_just_changed_) {
                // DMG: a window that is reached one position late still
                // activates. On DMG CPU B the LCD steps back one column to
                // compensate, desynchronising the LCD from the pixel position.
                activate = true;
                if constexpr (revision == dmg_revision::cpu_b) {
                    if (t.lcd_x > 0) {
                        --t.lcd_x;
                    }
                }
            }
        }
        if (activate) {
            t.window_y = static_cast<u8>(t.window_y + 1u);
            t.window_tile_x = 0;
            t.bg_fifo_size = 0;
            t.bg_fifo_head = 0;
            t.wx_triggered = true;
            t.fetcher = fetch_step::tile_1;
            t.window_being_fetched = true;
            // WX = 0 with a fine scroll costs one extra dot, on the CGB too
            // (Mealybug m3_window_timing_wx_0, CGB C and D references).
            if (wx_ == 0 && (scx_ & 7u) != 0) {
                t.window_stall = true;
                return true;
            }
        } else if (!cgb_hw_ && wx_ == wx_no_activation && wx_matches(wx_, t.position, 7)) {
            t.window_y = static_cast<u8>(t.window_y + 1u);
        }
    }

    // Reaching WX again after the window started inserts one color-0 pixel
    // in front of the background FIFO. This happens on the CGB as well
    // (Mealybug m3_wx_4_change_sprites, CPU CGB C and D captures), although
    // SameBoy limits it to WX = 0 there.
    if (wx_matches(wx_, t.position, 7) && t.wx_triggered &&
        !t.window_being_fetched &&
        t.fetcher == fetch_step::tile_1 && t.bg_fifo_size == 8) {
        t.insert_bg_pixel = true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Objects
// ---------------------------------------------------------------------------
ppu_t::u8 ppu_t::object_match_x(const transfer_state& t) const noexcept {
    // Objects are matched against position + 8; during the junk phase
    // (position < -8) the comparison value is 0.
    const unsigned value = static_cast<unsigned>(t.position + 8) & 0xFFu;
    return static_cast<u8>(value > 240u ? 0u : value);
}

bool ppu_t::object_matches(const transfer_state& t) const noexcept {
    return t.next_object < object_count_ && objects_.at(t.next_object).x == object_match_x(t);
}

// Runs one dot of the object fetch. Returns true when the dot continues with
// the rest of the mode 3 iteration (object merged or fetch aborted).
bool ppu_t::object_dot(transfer_state& t) const noexcept {
    if (t.obj_step == object_step::idle) {
        return true;
    }
    // Clearing LCDC.1 during the fetch aborts it; the abort is noticed when
    // the fetch next wakes up (each wait dot and the attribute, low and high
    // reads). The object stays pending.
    if (t.object_fetch_aborted &&
        (t.obj_step == object_step::wait || t.obj_step == object_step::read_attr ||
         t.obj_step == object_step::read_low || t.obj_step == object_step::read_high)) {
        t.object_fetch_aborted = false;
        t.obj_step = object_step::idle;
        return true;
    }
    const object& obj = objects_.at(t.next_object);
    switch (t.obj_step) {
    case object_step::wait: {
        const bool ready = t.fetcher >= fetch_step::high_2 && t.bg_fifo_size != 0;
        t.in_object_fetch = true;
        fetcher_dot(t);
        t.in_object_fetch = false;
        if (ready) {
            t.obj_step = object_step::read_attr;
        }
        return false;
    }
    case object_step::read_attr:
        t.in_object_fetch = true;
        fetcher_dot(t);
        t.in_object_fetch = false;
        t.object_tile = oam((static_cast<unsigned>(obj.index) * 4u) + 2u);
        t.object_flags = oam((static_cast<unsigned>(obj.index) * 4u) + 3u);
        t.obj_step = object_step::gap_1;
        return false;
    case object_step::gap_1:
        t.obj_step = object_step::read_low;
        return false;
    case object_step::gap_2:
        t.obj_step = object_step::read_high;
        return false;
    case object_step::read_low:
    case object_step::read_high: {
        // The object height (LCDC.2) is sampled at each bitplane read.
        const bool tall = cgb_hw_ ? obj_size_tall_ : (static_cast<unsigned>(lcdc_fetch_) & lcdc_obj_size) != 0;
        unsigned row = (static_cast<unsigned>(ly_) - obj.y) & (tall ? 15u : 7u);
        if ((t.object_flags & attr_yflip) != 0) {
            row ^= tall ? 15u : 7u;
        }
        const unsigned tile = tall ? (t.object_tile & 0xFEu) : t.object_tile;
        const auto address = static_cast<u16>(0x8000u + (tile * 16u) + (row * 2u));
        // CGB mode: OAM attribute bit 3 selects the VRAM bank of the tile.
        const unsigned bank = (cgb_mode_ && (t.object_flags & attr_bank) != 0) ? 1u : 0u;
        if (t.obj_step == object_step::read_low) {
            t.object_low = vram(bank, address);
            t.last_vram_read = t.object_low;
            t.obj_step = object_step::gap_2;
        } else {
            t.object_high = vram(bank, static_cast<u16>(address + 1u));
            t.last_vram_read = t.object_high;
            t.last_bitplane1 = t.object_high;
            t.obj_step = object_step::merge;
        }
        return false;
    }
    case object_step::merge:
        // Merge into the object FIFO (padded with transparent pixels).
        // Objects are fetched in X order, so with X-coordinate priority
        // (DMG, or OPRI = 1 on a CGB) an existing non-transparent pixel keeps
        // priority: it belongs to an object with a smaller X or, for equal
        // X, an earlier OAM entry. With CGB priority (OPRI = 0) the object
        // with the lower OAM index wins wherever both are opaque.
        while (t.obj_fifo_size < 8) {
            t.obj_fifo.at(t.obj_fifo_size++) = {};
        }
        {
            const bool by_x = bus_.object_priority_by_x();
            const u8 palette = cgb_mode_ ? static_cast<u8>(t.object_flags & attr_cgb_palette)
                                         : static_cast<u8>((t.object_flags & attr_palette) != 0);
            for (unsigned i = 0; i < 8; ++i) {
                const unsigned source = (t.object_flags & attr_xflip) != 0 ? 7u - i : i;
                const u8 color = tile_pixel(t.object_low, t.object_high, source);
                object_pixel& slot = t.obj_fifo.at(i);
                if (color == 0) {
                    continue;
                }
                if (slot.color == 0 || (!by_x && obj.index < slot.oam_index)) {
                    slot = {color, palette, (t.object_flags & attr_behind_bg) != 0, obj.index};
                }
            }
        }
        ++t.next_object;
        t.obj_step = object_step::idle;
        t.object_fetch_aborted = false;
        return true;
    case object_step::idle:
        break;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Background/window fetcher
// ---------------------------------------------------------------------------
ppu_t::u8 ppu_t::fetcher_y(const transfer_state& t) const noexcept {
    return t.wx_triggered ? t.window_y : static_cast<u8>(ly_ + scy_);
}

ppu_t::u16 ppu_t::tile_data_address(const transfer_state& t, const bool high) const noexcept {
    unsigned base = 0;
    // The CGB D (and later) uses the Y latched at the tile index fetch; the
    // DMG and earlier CGBs recompute it, so SCY writes between the index and
    // the bitplane reads mix rows (SameBoy display.c).
    const unsigned y = (cgb_hw_ && cgb_rev == cgb_revision::d) ? t.fetch_y : fetcher_y(t);
    // CGB BG attribute bit 6 flips the tile vertically.
    const unsigned row = (t.fetch_attr & attr_yflip) != 0 ? 7u - (y & 7u) : (y & 7u);
    if ((static_cast<unsigned>(lcdc_fetch_) & lcdc_tile_data) != 0) {
        base = 0x8000u + (static_cast<unsigned>(t.fetch_tile) * 16u);
    } else {
        base = static_cast<unsigned>(0x9000 + (static_cast<int>(static_cast<std::int8_t>(t.fetch_tile)) * 16));
    }
    return static_cast<u16>(base + (row * 2u) + (high ? 1u : 0u));
}

void ppu_t::fetcher_dot(transfer_state& t) const noexcept {
    switch (t.fetcher) {
    case fetch_step::tile_1: {
        const unsigned lcdc = lcdc_fetch_;
        if ((lcdc & lcdc_win_enable) == 0) {
            t.wx_triggered = false;
        }
        const bool high_map = t.wx_triggered ? (lcdc & lcdc_win_map) != 0 : (lcdc & lcdc_bg_map) != 0;
        unsigned x = 0;
        if (t.wx_triggered) {
            x = t.window_tile_x;
        } else if (t.position < -8) {
            x = static_cast<unsigned>(scx_) >> 3u;
        } else {
            // The background column follows the pixel position, so SCX
            // writes during mode 3 move the remaining tiles.
            // The CGB computes the column one pixel earlier, except while an
            // object fetch advances the fetcher (SameBoy display.c).
            const int cgb_adjust = (cgb_hw_ && !t.in_object_fetch) ? 1 : 0;
            x = ((static_cast<unsigned>(scx_ + t.position + 8 - cgb_adjust) & 0xFFu) / 8u) & 31u;
        }
        t.fetch_y = fetcher_y(t);
        t.fetch_address = static_cast<u16>((high_map ? 0x9C00u : 0x9800u) + x +
                                           ((static_cast<unsigned>(t.fetch_y) / 8u) * 32u));
        t.fetcher = fetch_step::tile_2;
        return;
    }
    case fetch_step::tile_2:
        // The CGB reads the tile number (bank 0) and its attributes (bank 1)
        // in the same dot. Outside CGB mode the attributes are not used.
        t.fetch_tile = vram(0, t.fetch_address);
        t.last_vram_read = t.fetch_tile;
        t.fetch_attr = cgb_mode_ ? vram(1, t.fetch_address) : u8{0};
        t.fetcher = fetch_step::low_1;
        return;
    case fetch_step::low_1:
        t.fetch_tileset_8000 = (static_cast<unsigned>(lcdc_fetch_) & lcdc_tile_data) != 0;
        t.fetch_address = tile_data_address(t, false);
        t.fetcher = fetch_step::low_2;
        return;
    case fetch_step::low_2:
        t.fetch_low = vram((t.fetch_attr & attr_bank) != 0 ? 1u : 0u, t.fetch_address);
        if (tile_sel_glitch_ && t.fetch_tileset_8000) {
            if constexpr (cgb_rev == cgb_revision::d) {
                // CGB D: the read already uses the new TILE_SEL value.
                t.fetch_low = vram((t.fetch_attr & attr_bank) != 0 ? 1u : 0u, tile_data_address(t, false));
            } else if ((t.fetch_tile & 0x80u) == 0) {
                // CGB (not D): the tile index is used as bitplane data.
                t.fetch_low = t.fetch_tile;
            }
        }
        if (tile_sel_set_glitch_) {
            // CGB: setting TILE_SEL during a bitplane read yields the
            // bitplane 1 data of the most recently drawn object, or of the
            // tile that was being read when TILE_SEL was last cleared,
            // whichever came last (Matt Currie's PPU documentation).
            t.fetch_low = t.last_bitplane1;
        }
        t.last_vram_read = t.fetch_low;
        t.fetcher = fetch_step::high_1;
        return;
    case fetch_step::high_1:
        t.fetch_tileset_8000 = (static_cast<unsigned>(lcdc_fetch_) & lcdc_tile_data) != 0;
        t.fetch_address = tile_data_address(t, true);
        t.fetcher = fetch_step::high_2;
        return;
    case fetch_step::high_2:
        if (tile_sel_glitch_ && t.fetch_tileset_8000) {
            // The bitplane 1 data of the tile being read when TILE_SEL is
            // cleared is latched as the source of the "set" glitch below.
            t.last_bitplane1 = vram((t.fetch_attr & attr_bank) != 0 ? 1u : 0u, t.fetch_address);
            if constexpr (cgb_rev == cgb_revision::d) {
                // CGB D: bitplane 1 is read from the bitplane 0 address,
                // formed with the new TILE_SEL value.
                t.fetch_high = vram((t.fetch_attr & attr_bank) != 0 ? 1u : 0u, tile_data_address(t, false));
            } else {
                t.fetch_high = (t.fetch_tile & 0x80u) == 0
                                   ? t.fetch_tile
                                   : vram((t.fetch_attr & attr_bank) != 0 ? 1u : 0u, t.fetch_address);
            }
        } else if (tile_sel_set_glitch_) {
            t.fetch_high = t.last_bitplane1;
        } else {
            t.fetch_high = vram((t.fetch_attr & attr_bank) != 0 ? 1u : 0u, t.fetch_address);
        }
        t.last_vram_read = t.fetch_high;
        if (t.wx_triggered) {
            t.window_tile_x = static_cast<u8>((t.window_tile_x + 1u) & 31u);
        }
        t.fetcher = fetch_step::push;
        [[fallthrough]];
    case fetch_step::push:
        if (t.bg_fifo_size != 0) {
            return;
        }
        if (!cgb_hw_ && wy_triggered_ && (static_cast<unsigned>(lcdc_fetch_) & lcdc_win_enable) == 0 &&
            !t.window_insertion_glitch_disabled) {
            // DMG: with the window disabled, a push at the position where the
            // window would have started inserts a single color-0 pixel.
            unsigned logical = static_cast<unsigned>(t.position + 7) & 0xFFu;
            if (logical > 167u) {
                logical = 0;
            }
            if (wx_ == logical) {
                t.bg_fifo.at(0) = 0;
                t.bg_fifo_head = 0;
                t.bg_fifo_size = 1;
                return;
            }
        }
        {
            // CGB attributes travel with each pixel: palette, priority and
            // horizontal flip (applied when the row enters the FIFO).
            const bool xflip = (t.fetch_attr & attr_xflip) != 0;
            const unsigned extra = ((t.fetch_attr & attr_cgb_palette) << 2u) |
                                   (t.fetch_attr & attr_bg_priority);
            for (unsigned i = 0; i < 8; ++i) {
                t.bg_fifo.at(i) =
                    static_cast<u8>(tile_pixel(t.fetch_low, t.fetch_high, xflip ? 7u - i : i) | extra);
            }
        }
        t.bg_fifo_head = 0;
        t.bg_fifo_size = 8;
        t.fetcher = fetch_step::tile_1;
        return;
    }
}

// ---------------------------------------------------------------------------
// Pixel mixing and output
// ---------------------------------------------------------------------------
void ppu_t::render_pixel(transfer_state& t, const bool commit) noexcept {
    const unsigned lcdc = lcdc_;
    // Nothing is shifted out while an object at X = 0 is waiting.
    if (t.next_object < object_count_ && (cgb_hw_ || (lcdc & lcdc_obj_enable) != 0) &&
        objects_.at(t.next_object).x == 0) {
        return;
    }
    if (t.bg_fifo_size == 0) {
        return;
    }
    u8 bg_color = 0;
    if (t.insert_bg_pixel) {
        t.insert_bg_pixel = false;
    } else {
        bg_color = t.bg_fifo.at(t.bg_fifo_head);
        t.bg_fifo_head = (t.bg_fifo_head + 1u) & 7u;
        --t.bg_fifo_size;
    }
    object_pixel obj{};
    if (t.obj_fifo_size != 0) {
        obj = t.obj_fifo.front();
        // std::ranges::shift_left is missing from libstdc++ 15 (the minimum).
        std::shift_left(t.obj_fifo.begin(), t.obj_fifo.end(), 1); // NOLINT(modernize-use-ranges)
        --t.obj_fifo_size;
    }

    if (t.position < -8) {
        // Junk pixels and SCX fine scroll: the junk phase ends when the low
        // bits of the position match SCX % 8 (compared live).
        if ((static_cast<unsigned>(t.position) & 7u) == (scx_ & 7u)) {
            t.position = -8;
        } else if (t.window_being_fetched && (static_cast<unsigned>(t.position) & 7u) == 6u &&
                   (scx_ & 7u) == 7u) {
            t.position = -8;
        } else if (t.position == -9) {
            t.position = junk_start_position;
            return;
        }
    }
    t.window_being_fetched = false;
    if (t.position < 0 || std::cmp_greater_equal(t.position, width)) {
        ++t.position;
        return;
    }

    if (commit && t.lcd_x < width) {
        write_pixel(t.lcd_x, bg_color, obj, lcdc);
    }
    ++t.position;
    ++t.lcd_x;
}

// Mixes one background and one object pixel and writes the result.
void ppu_t::write_pixel(const unsigned x, const u8 bg_pixel, const object_pixel& obj,
                        const unsigned lcdc) noexcept {
    const std::size_t index = (static_cast<std::size_t>(ly_) * width) + x;
    const unsigned bg_color = bg_pixel & bg_color_mask;
    const bool obj_visible = obj.color != 0 && (lcdc & lcdc_obj_enable) != 0;
    if (cgb_mode_) {
        // CGB mode: LCDC.0 is the BG/window master priority. With it clear
        // objects are always drawn on top; otherwise BG colours 1-3 cover the
        // object when either the BG map attribute or the OAM attribute
        // requests BG priority (Pan Docs, "BG-to-OBJ Priority in CGB Mode").
        bool use_obj = obj_visible;
        if (use_obj && (lcdc & lcdc_bg_enable) != 0 && bg_color != 0 &&
            ((bg_pixel & bg_priority_bit) != 0 || obj.behind_bg)) {
            use_obj = false;
        }
        if (use_obj) {
            back_.at(index) = obj.color;
            back_rgb_.at(index) = bus_.cram_color(true, obj.palette, obj.color);
        } else {
            back_.at(index) = static_cast<u8>(bg_color);
            back_rgb_.at(index) = bus_.cram_color(false, (static_cast<unsigned>(bg_pixel) >> 2u) & 7u, bg_color);
        }
        return;
    }
    // DMG (and DMG compatibility mode): LCDC.0 clear blanks the background
    // and the window (color 0).
    const unsigned bg = (lcdc & lcdc_bg_enable) != 0 ? bg_color : 0u;
    u8 shade = palette_shade(bgp_, bg);
    bool use_obj = false;
    if (obj_visible && (!obj.behind_bg || bg == 0)) {
        shade = palette_shade(obj.palette != 0 ? obp1_ : obp0_, obj.color);
        use_obj = true;
    }
    back_.at(index) = shade;
    if (cgb_hw_) {
        // Compatibility mode: the DMG shade indexes CGB palette RAM, BG
        // palette 0 for the background, OBJ palette 0/1 for OBP0/OBP1.
        back_rgb_.at(index) = bus_.cram_color(use_obj, use_obj ? obj.palette : 0u, shade);
    }
}

// ---------------------------------------------------------------------------
// STAT, interrupts and CPU bus access windows
// ---------------------------------------------------------------------------

// The line number the LY=LYC comparator sees, or -1 while it compares
// nothing. When LY changes the comparator is briefly invalid (SameBoy's DMG
// model): one dot on lines 1-152, and on line 153 the value 153 is compared
// only for two dots before 0 is compared from line dot 9 on. During the
// start-up frame the comparison lags the LY update by four dots.
int ppu_t::ly_for_comparison() const noexcept {
    if (startup_line_) {
        return 0;
    }
    if (ly_ == lines_per_frame - 1) {
        if (dot_ >= line153_lyc_zero_dot) {
            return 0;
        }
        if (cgb_hw_) {
            // CGB-D/E: 153 is compared from one dot after LY changes until
            // 0 is compared (SameBoy; mapped onto this file's line dots).
            return dot_ >= 1 ? static_cast<int>(ly_) : -1;
        }
        if (dot_ >= line153_lyc_153_dot && dot_ < line153_lyc_153_dot + 2) {
            return ly_;
        }
        return -1;
    }
    if (startup_frame_ && ly_ < first_vblank_line && dot_ < stat_mode2_start) {
        return -1;
    }
    if (ly_ != 0 && dot_ == 0) {
        return -1;
    }
    return ly_;
}

// The PPU mode as reported by STAT bits 0-1 to CPU reads.
ppu_t::u8 ppu_t::stat_mode() const noexcept {
    if (!lcd_on_) {
        return 0;
    }
    if (ly_ >= first_vblank_line) {
        // STAT reports mode 1 from line dot 4 of line 144 on (and mode 0
        // during the first dots of line 144).
        return (ly_ == first_vblank_line && dot_ < stat_mode2_start) ? 0 : 1;
    }
    if (dot_ >= (startup_line_ ? startup_mode3_start : mode3_start)) {
        return dot_ < mode3_end_ ? 3 : 0;
    }
    // No OAM scan is reported on the LCD start-up line. On line 0 the CGB
    // goes from mode 1 straight to mode 2; the DMG shows mode 0 in between.
    if (cgb_hw_ && ly_ == 0 && !startup_line_ && !startup_frame_ && dot_ < stat_mode2_start) {
        return 1;
    }
    return (!startup_line_ && dot_ >= stat_mode2_start) ? 2 : 0;
}

// The mode that drives the mode 0/1/2 STAT interrupt sources (4: none).
ppu_t::u8 ppu_t::interrupt_mode() const noexcept {
    constexpr u8 none = 4;
    if (!lcd_on_) {
        return none;
    }
    if (ly_ >= first_vblank_line) {
        return (ly_ == first_vblank_line && dot_ < vblank_irq_dot) ? 0 : 1;
    }
    const unsigned mode3_from = startup_line_ ? startup_mode3_start : mode3_start;
    if (dot_ < mode3_from) {
        if (startup_line_) {
            return 0;
        }
        // Lines 1-143 request the mode 2 interrupt in the dot LY changes;
        // line 0 one dot later (until then VBlank continues).
        return (ly_ == 0 && dot_ < line0_mode2_irq_dot) ? 1 : 2;
    }
    if (mode3_end_ == no_mode3_end || dot_ < mode3_end_ + mode0_irq_delay) {
        return 3;
    }
    return 0;
}

void ppu_t::update_status() noexcept {
    const bool lcd_enabled = (static_cast<unsigned>(bus_.read_ppu(reg_lcdc)) & lcdc_lcd_enable) != 0;
    const u8 mode = stat_mode();

    if (lcd_on_) {
        const int compared = ly_for_comparison();
        if (compared >= 0) {
            lyc_match_ = std::cmp_equal(compared, bus_.read_ppu(reg_lyc));
        } else if (!cgb_hw_) {
            // While the comparator is invalid the DMG clears the flag; the
            // CGB-D/E keeps the previous value (SameBoy GB_STAT_update).
            lyc_match_ = false;
        }
    }

    unsigned stat = bus_.read_ppu(reg_stat);
    stat = (stat & 0x78u) | 0x80u | (lyc_match_ ? stat_lyc_flag : 0u) | mode;
    bus_.write_ppu(reg_stat, static_cast<u8>(stat));

    // CPU bus access windows. The OAM scan owns OAM from line dot 0 to 80 and
    // the pixel transfer owns VRAM (and OAM) from line dot 80 until mode 0.
    u8 bus_mode = mode;
    unsigned oam_row = 0xFF;
    bool oam_write_blocked = false;
    bool vram_write_blocked = false;
    if (lcd_on_ && ly_ < first_vblank_line) {
        if (!startup_line_) {
            // The DMG blocks VRAM reads from the end of the OAM scan (4
            // dots before STAT mode 3), the CGB only from STAT mode 3.
            const unsigned vram_read_from = cgb_hw_ ? mode3_start : oam_scan_end;
            if (dot_ < vram_read_from) {
                bus_mode = 2;
            } else if (dot_ < mode3_end_) {
                bus_mode = 3;
            } else {
                bus_mode = 0;
            }
            // The OAM scan reads one row of eight OAM bytes per machine cycle.
            if (dot_ >= stat_mode2_start && dot_ < oam_scan_end) {
                oam_row = dot_ / 4u;
            }
            // Writes are blocked during slightly different windows than reads:
            // OAM writes are accepted in the gap between the end of the OAM
            // scan and the STAT mode 3 window, VRAM writes until STAT mode 3.
            oam_write_blocked = (dot_ >= stat_mode2_start && dot_ < oam_scan_end) ||
                                (dot_ >= mode3_start && dot_ < mode3_end_);
            if (cgb_hw_) {
                // CGB: OAM writes are blocked from the start of the line
                // (2 dots later in double speed) until mode 0, including the
                // gap the DMG leaves open after the OAM scan.
                oam_write_blocked = dot_ >= (bus_.double_speed() ? 2u : 0u) && dot_ < mode3_end_;
            }
            vram_write_blocked = dot_ >= mode3_start && dot_ < mode3_end_;
        } else {
            oam_write_blocked = dot_ >= startup_mode3_start && dot_ < mode3_end_;
            vram_write_blocked = oam_write_blocked;
        }
    }
    oam_scan_row_ = oam_row;
    bus_.set_ppu_state(bus_mode, lcd_enabled, oam_row);
    bus_.set_ppu_write_blocking(oam_write_blocked, vram_write_blocked);
    if (cgb_hw_) {
        // Palette RAM is blocked in the same window as VRAM (mode 3).
        bus_.set_cram_blocking(vram_write_blocked);
        // An HBlank DMA block starts when STAT reports mode 0 on lines 0-143.
        if (lcd_on_ && ly_ < first_vblank_line && mode == 0 && last_stat_mode_ == 3) {
            bus_.ppu_hblank_started();
        }
        last_stat_mode_ = mode;
    }

    // STAT interrupt line: the OR of the enabled conditions. An interrupt is
    // requested on its rising edge only.
    unsigned enabled = stat;
    // The CGB has no spurious STAT interrupt on STAT writes (its one-cycle
    // old-bit-6 effect is not modelled).
    if (bus_.take_stat_write_glitch() && !cgb_hw_) {
        // DMG quirk: a STAT write behaves as if 0xFF was written for one
        // cycle, so every condition is briefly enabled.
        enabled |= 0x78u;
    }
    const u8 irq_mode = interrupt_mode();
    bool line = (irq_mode == 0 && (enabled & stat_mode0_irq) != 0) ||
                (irq_mode == 1 && (enabled & stat_mode1_irq) != 0) ||
                (irq_mode == 2 && (enabled & stat_mode2_irq) != 0);
    if (lyc_match_ && (enabled & stat_lyc_irq) != 0) {
        line = true;
    }
    if (line && !stat_line_) {
        bus_.request_interrupt(irq_stat);
    }
    stat_line_ = line;
}
} // namespace gb
