#ifndef GB_EMULATOR_PPU_H
#define GB_EMULATOR_PPU_H

#include <array>
#include <cstddef>
#include <cstdint>

#include "hardware.h"
#include "save_state.h"

namespace gb {
class memory_bus_t;

// DMG/CGB pixel processing unit.
//
// On CGB hardware the same pipeline additionally fetches BG map attributes
// from VRAM bank 1 (palette, tile bank, flips, BG-to-OBJ priority), fetches
// object tiles from either VRAM bank, resolves object-vs-object priority by
// OAM index or X coordinate (OPRI) and looks colours up in CGB palette RAM.
// In DMG compatibility mode it renders like a DMG whose four shades index
// CGB palettes 0 (BG) and 0/1 (objects).
//
// The PPU advances one dot (one 4.194304 MHz T-cycle) per tick() and renders
// with a hardware-style pipeline: an OAM scan selects up to ten objects
// during mode 2, and mode 3 runs a background/window tile fetcher feeding a
// background pixel FIFO, an object fetcher feeding an object pixel FIFO, and a
// pixel mixer that emits at most one pixel per dot. Mode 3 therefore lasts
// exactly as long as the pipeline needs (SCX fine scroll, window start and
// object fetch stalls), and every rendering register is sampled at the dot at
// which the hardware uses it, so mid-scanline register writes have their
// observable effect.
//
class ppu_t {
  public:
    using u8 = std::uint8_t;
    using u16 = std::uint16_t;

    // DMG revisions differ in a few mid-scanline details (Mealybug Tearoom
    // tests: expected/DMG-blob vs expected/DMG-CPU B):
    //  * blob:  BG enable keeps its old value for the conflict dot of an
    //           LCDC write; a window activated one position late (WX equal
    //           to position + 6) is drawn one column late.
    //  * cpu_b: BG enable reads old | new for that dot; the late window is
    //           drawn in place and the LCD falls one column behind the PPU
    //           for the rest of the line (SameBoy's "LCD-PPU desync").
    enum class dmg_revision : u8 { blob, cpu_b };
    static constexpr dmg_revision revision = dmg_revision::blob;
    // CGB revisions differ in a few mid-scanline glitches (Mealybug Tearoom
    // expected/CPU CGB C vs CPU CGB D). Revision D is modelled.
    enum class cgb_revision : u8 { c, d };
    static constexpr cgb_revision cgb_rev = cgb_revision::d;
    static constexpr unsigned width = 160;
    static constexpr unsigned height = 144;
    // One shade (0 = lightest .. 3 = darkest) per pixel, after palette lookup.
    using framebuffer = std::array<u8, static_cast<std::size_t>(width) * height>;
    // RGB555 colour per pixel (bits 0-4 red, 5-9 green, 10-14 blue). Filled
    // on CGB hardware only; on a DMG every entry stays 0.
    using color_framebuffer = std::array<u16, static_cast<std::size_t>(width) * height>;
    static constexpr u16 cgb_white = 0x7FFF;

    explicit ppu_t(memory_bus_t& bus) noexcept;
    void reset() noexcept;
    // Advance the PPU by one dot.
    void tick() noexcept;

    // The last completed frame, i.e. the image the LCD is showing. It is
    // blank while the LCD is off and during the first frame after the LCD is
    // switched on (the DMG does not display that frame).
    [[nodiscard]] const framebuffer& frame() const noexcept {
        return front_;
    }
    // CGB hardware: the last completed frame in RGB555. In DMG compatibility
    // mode `frame()` additionally holds the DMG shades before the palette
    // lookup; in CGB mode `frame()` holds the colour indices (0-3).
    [[nodiscard]] const color_framebuffer& color_frame() const noexcept {
        return front_rgb_;
    }
    // Save states: every member except the bus reference.
    void serialize(state_io& io) {
        io.section("PPU ");
        io.value(front_);
        io.value(back_);
        io.value(front_rgb_);
        io.value(back_rgb_);
        io.value(frame_ready_);
        io.value(cgb_hw_);
        io.value(cgb_mode_);
        io.value(last_stat_mode_);
        io.value(tile_sel_glitch_);
        io.value(tile_sel_set_glitch_);
        io.value(lcdc_);
        io.value(lcdc_fetch_);
        io.value(obj_size_tall_);
        for (u8* reg : {&scy_, &scx_, &bgp_, &obp0_, &obp1_, &wy_, &wx_}) {
            io.value(*reg);
        }
        io.value(wx_just_changed_);
        io.value(pending_);
        io.value(pending_count_);
        io.value(dot_);
        io.value(ly_);
        io.value(lcd_on_);
        io.value(startup_line_);
        io.value(startup_frame_);
        io.value(skip_frame_);
        io.value(mode3_end_);
        io.value(last_mode3_length_);
        io.value(oam_scan_row_);
        io.value(stat_line_);
        io.value(lyc_match_);
        io.value(objects_);
        io.value(object_count_);
        io.value(t_);
        io.value(pipeline_last_dot_);
        io.value(wy_triggered_);
    }
    [[nodiscard]] bool cgb_hardware() const noexcept {
        return cgb_hw_;
    }
    [[nodiscard]] bool frame_ready() const noexcept {
        return frame_ready_;
    }
    void clear_frame_ready() noexcept {
        frame_ready_ = false;
    }
    // Number of dots of the current scanline that have elapsed (0 in the dot
    // in which LY changed).
    [[nodiscard]] unsigned dot() const noexcept {
        return dot_;
    }
    // Row of OAM that the PPU is currently scanning (0-19), or no_oam_scan_row
    // (0xFF) when the PPU is not scanning OAM. The DMG OAM corruption bug depends on the row
    // that is being read when the CPU accesses the bus.
    [[nodiscard]] unsigned oam_scan_row() const noexcept {
        return oam_scan_row_;
    }
    // Length in dots of mode 3 of the most recently completed visible
    // scanline, counted from the first pipeline dot minus the 4 dots of
    // mode 3 that precede it (172 + SCX % 8 without objects or window).
    [[nodiscard]] unsigned last_mode3_length() const noexcept {
        return last_mode3_length_;
    }

    // --- Hardware timing constants (dots) -----------------------------------
    static constexpr unsigned dots_per_line = timing::dots_per_line;
    static constexpr unsigned lines_per_frame = timing::lines_per_frame;
    static constexpr unsigned first_vblank_line = 144;
    // Line dot of line 144 at which the VBlank interrupt is requested and the
    // mode 1 STAT source becomes active.
    static constexpr unsigned vblank_irq_dot = 2;
    // The first scanline after the LCD is switched on is four dots shorter
    // and reports no OAM scan (STAT mode 0 until mode 3).
    static constexpr unsigned startup_line_dots = 452;
    // STAT reports mode 2 from this line dot (it reads mode 0 right after LY
    // changes), while the OAM scan owns the OAM bus from line dot 0.
    static constexpr unsigned stat_mode2_start = 4;
    // CGB double speed (Mealybug hdma_timing-C, which real CGBs pass): STAT
    // reports mode 2 from line dot 2, and keeps reporting mode 3 for one dot
    // after mode3_end_ (SameBoy GB_display_run only clears the STAT mode
    // bits before its one-dot state-22 sleep at normal speed).
    static constexpr unsigned double_speed_stat_mode2_start = 2;
    static constexpr unsigned double_speed_mode0_delay = 1;
    // The OAM scan reads one OAM entry every two dots, 40 entries in 80 dots.
    static constexpr unsigned oam_scan_end = 80;
    static constexpr unsigned oam_scan_first_entry_dot = 3;
    static constexpr unsigned oam_entries = oam_entry::count;
    static constexpr unsigned no_oam_scan_row = 0xFF;
    static constexpr unsigned max_objects_per_line = 10;
    // Line dot from which STAT reports mode 3.
    static constexpr unsigned mode3_start = 84;
    // The pixel pipeline runs `pipeline_lag` dots behind the schedule that
    // CPU reads and interrupts observe.
    // Mode 0 as seen by STAT therefore starts `pipeline_lag` dots before the
    // pipeline emits its last pixel; the end is found by running the pipeline
    // ahead on a copy of its state.
    static constexpr unsigned pipeline_lag = 2;
    // Line dot (pipeline frame) of the first pixel-pipeline dot. The
    // background FIFO starts with 8 junk pixels that are shifted out together
    // with SCX % 8 pixels of the first tile, so pixel 0 is emitted 8 + SCX % 8
    // dots later. On a line without objects or window the last pixel is
    // emitted at line dot 255 + SCX % 8 and STAT reports mode 0 from line dot
    // 253 + SCX % 8: 172 + SCX % 8 dots of mode 3 counted from line dot 81.
    static constexpr unsigned pipeline_start = 88;
    static constexpr unsigned mode3_reference_dot = 81;
    // The start-up line's pipeline starts one dot earlier (relative to its
    // own line dots) while STAT reports mode 3 from line dot 80.
    static constexpr unsigned startup_pipeline_start = 87;
    static constexpr unsigned startup_mode3_start = 80;
    // Mode 2 interrupt: requested at the dot in which LY changes (line dot 0)
    // on lines 1-143, one dot later on line 0. The mode 0 interrupt follows
    // STAT mode 0 by one dot.
    static constexpr unsigned line0_mode2_irq_dot = 1;
    static constexpr unsigned mode0_irq_delay = 1;
    // On line 153 LY reads 153 only for the first dots, then reads 0.
    static constexpr unsigned line153_ly_dots = 4;
    // LY=LYC comparator schedule on line 153: 153 is compared on line dots
    // 3-4, 0 from line dot 9 on (nothing in between).
    static constexpr unsigned line153_lyc_153_dot = 3;
    static constexpr unsigned line153_lyc_zero_dot = 9;

    // CPU writes reach the PPU's view of a register this many dots after the
    // CPU's bus access in this emulator (which happens at the end of the
    // machine cycle; 0 = visible from the next dot). Palettes, LCDC, SCX and
    // SCY are used by the pipeline from the next dot (palettes and LCDC with
    // a one-dot access-conflict value, see apply_register_write), WX and WY
    // two dots later. Each value is the only one for which the Mealybug
    // Tearoom, dmg-acid2 and Mooneye PPU tests all pass.
    static constexpr unsigned latency_lcdc = 0;
    static constexpr unsigned latency_palette = 0;
    static constexpr unsigned latency_scx = 0;
    static constexpr unsigned latency_scy = 0;
    static constexpr unsigned latency_window = 2;
    // CGB write latencies, same convention. LCDC, SCX and SCY reach the CGB
    // pipeline two dots later than the DMG's; palettes do not. Each value is
    // the only one in 0-3 for which the Mealybug Tearoom tests match the CPU
    // CGB D references. WX/WY writes in mode 3 are not covered
    // by any CGB reference image; the DMG value is kept (unverified).
    static constexpr unsigned cgb_latency_lcdc = 2;
    static constexpr unsigned cgb_latency_palette = 0;
    static constexpr unsigned cgb_latency_scx = 2;
    static constexpr unsigned cgb_latency_scy = 2;
    static constexpr unsigned cgb_latency_window = 2;
    // The object fetcher sees LCDC.2 (OBJ size) one dot later than the BG
    // fetcher sees LCDC: 3 is the only value in 0-4 for which
    // m3_lcdc_obj_size_change and m3_lcdc_obj_size_change_scx match the CPU
    // CGB D captures (SameBoy: "Which T-cycle actually reads this?").
    static constexpr unsigned cgb_latency_obj_size = 3;

  private:
    struct object {
        u8 y;
        u8 x;
        u8 index; // OAM index (0-39)
    };
    struct object_pixel {
        u8 color;   // 0 = transparent
        u8 palette; // DMG/compat: 0 = OBP0, 1 = OBP1; CGB mode: 0-7
        bool behind_bg;
        u8 oam_index; // CGB object-to-object priority (lower wins)
    };
    // Background FIFO entries pack the colour index with the CGB attributes
    // that the mixer needs: bits 0-1 colour, bits 2-4 CGB palette, bit 7 the
    // BG-to-OBJ priority attribute. Outside CGB mode only bits 0-1 are used.
    static constexpr u8 bg_color_mask = 0x03;
    static constexpr unsigned bg_palette_shift = 2;
    static constexpr u8 bg_priority_bit = 0x80;
    // Background/window tile fetcher steps. Each VRAM read takes two dots:
    // the address is formed on the first dot and the data read on the second.
    enum class fetch_step : u8 { tile_1, tile_2, low_1, low_2, high_1, high_2, push };
    // Object fetch: `wait` until the background fetcher has reached the
    // second dot of its "tile data high" step with pixels in the background
    // FIFO, then six dots that read the attributes and the two bitplanes.
    enum class object_step : u8 { idle, wait, read_attr, gap_1, read_low, gap_2, read_high, merge };
    struct pending_write {
        u8 index;
        u8 value;
        u8 delay;
        bool settle; // second dot of a DMG palette/LCDC access conflict
    };

    // Non-owning; never null (see cpu_t::bus_).
    memory_bus_t* bus_;
    [[nodiscard]] memory_bus_t& bus() const noexcept {
        return *bus_;
    }
    framebuffer front_{};
    framebuffer back_{};
    color_framebuffer front_rgb_{};
    color_framebuffer back_rgb_{};
    bool frame_ready_{};
    bool cgb_hw_{};   // CGB hardware (fixed at reset)
    bool cgb_mode_{}; // CGB mode (KEY0); sampled at the start of each line
    u8 last_stat_mode_{};
    // CGB: an LCDC write that clears TILE_SEL lands in this dot (the
    // bitplane read of this dot is affected, see fetcher_dot()).
    bool tile_sel_glitch_{};     // TILE_SEL cleared in this dot
    bool tile_sel_set_glitch_{}; // TILE_SEL set in this dot

    // --- PPU view of the rendering registers -------------------------------
    u8 lcdc_{};       // LCDC as seen by window activation, object match, mixing
    u8 lcdc_fetch_{}; // LCDC as seen by the fetchers and the OAM scan
    bool obj_size_tall_{}; // CGB: LCDC.2 as seen by the object fetcher
    u8 scy_{};
    u8 scx_{};
    u8 bgp_{};
    u8 obp0_{};
    u8 obp1_{};
    u8 wy_{};
    u8 wx_{};
    bool wx_just_changed_{};
    // Capacity for register writes waiting out their latency, including the
    // second stages (DMG settle dot, CGB OBJ size) that they schedule.
    static constexpr std::size_t max_pending_writes = 16;
    std::array<pending_write, max_pending_writes> pending_{};
    std::size_t pending_count_{};

    // --- Line/frame timing --------------------------------------------------
    unsigned dot_{};
    u8 ly_{};
    bool lcd_on_{true};
    bool startup_line_{};  // first scanline after the LCD was switched on
    bool startup_frame_{}; // first frame after the LCD was switched on
    bool skip_frame_{};    // the current frame is not displayed
    unsigned mode3_end_{}; // line dot at which mode 0 starts (dot_ < end: mode 3)
    unsigned last_mode3_length_{};
    unsigned oam_scan_row_{no_oam_scan_row};

    // --- STAT ---------------------------------------------------------------
    bool stat_line_{};
    bool lyc_match_{};

    // --- OAM scan (objects sorted by X, ties in OAM order) ------------------
    std::array<object, max_objects_per_line> objects_{};
    unsigned object_count_{};

    // --- Mode 3 pipeline ----------------------------------------------------
    // Everything mode 3 mutates lives in one copyable struct so that the
    // pipeline can be run ahead on a copy (see transfer_lookahead).
    struct transfer_state {
        bool transferring;
        int position;   // pixel position (negative: junk / fine scroll)
        unsigned lcd_x; // next LCD column written
        std::array<u8, tiles::size_px> bg_fifo; // packed, see bg_color_mask
        unsigned bg_fifo_size;
        unsigned bg_fifo_head;
        bool insert_bg_pixel;
        std::array<object_pixel, tiles::size_px> obj_fifo;
        unsigned obj_fifo_size;
        fetch_step fetcher;
        u16 fetch_address;
        u8 fetch_tile;
        u8 fetch_attr; // CGB BG map attributes (0 outside CGB mode)
        bool fetch_tileset_8000; // LCDC.4 when the tile data address was formed
        u8 fetch_y; // CGB D: fetcher Y latched at the tile index fetch
        u8 last_bitplane1; // CGB TILE_SEL glitch latch (see fetcher_dot)
        u8 last_vram_read; // last byte the PPU read from VRAM (its data bus)
        u8 fetch_low;
        u8 fetch_high;
        object_step obj_step;
        u8 object_tile;
        u8 object_flags;
        u8 object_low;
        u8 object_high;
        unsigned next_object;
        bool object_fetch_aborted;
        bool in_object_fetch; // fetcher advanced by an object fetch (CGB column)
        bool wx_triggered; // the fetcher is fetching window tiles
        bool window_being_fetched;
        bool window_insertion_glitch_disabled;
        bool window_stall; // one-dot stall after a WX = 0 activation
        u8 window_y;       // window tile map row (incremented per activation)
        u8 window_tile_x;
    };
    transfer_state t_{};
    unsigned pipeline_last_dot_{}; // line dot of the last pixel (pipeline frame)

    // --- Window -------------------------------------------------------------
    bool wy_triggered_{}; // the "WY condition", latched for the frame

    // --- Helpers ------------------------------------------------------------
    [[nodiscard]] u8 vram(unsigned bank, u16 address) const noexcept;
    void write_pixel(unsigned x, u8 bg_pixel, const object_pixel& obj, unsigned control) noexcept;
    [[nodiscard]] u8 oam(unsigned offset) const noexcept;
    void load_registers() noexcept;
    void receive_register_writes() noexcept;
    void apply_register_write(const pending_write& write) noexcept;

    void lcd_switched_off() noexcept;
    void lcd_switched_on() noexcept;
    void start_line() noexcept;
    void wy_check() noexcept;
    void vblank_mode2_irq() noexcept;
    void visible_line_dot() noexcept;
    void scan_oam_entry(unsigned index) noexcept;

    // Mode 3. All functions operate on a transfer_state; `commit` is false
    // while running ahead on a copy (no framebuffer writes).
    void begin_transfer() noexcept;
    void transfer_dot(transfer_state& t, bool commit) noexcept;
    void transfer_lookahead() noexcept;
    void end_transfer() noexcept;
    [[nodiscard]] bool window_check(transfer_state& t) const noexcept;
    [[nodiscard]] u8 object_match_x(const transfer_state& t) const noexcept;
    [[nodiscard]] bool object_matches(const transfer_state& t) const noexcept;
    [[nodiscard]] bool object_dot(transfer_state& t) const noexcept;
    void fetcher_dot(transfer_state& t) const noexcept;
    [[nodiscard]] u8 fetcher_y(const transfer_state& t) const noexcept;
    [[nodiscard]] u16 tile_data_address(const transfer_state& t, bool high) const noexcept;
    void render_pixel(transfer_state& t, bool commit) noexcept;

    // STAT, interrupts and bus access windows.
    void update_status() noexcept;
    [[nodiscard]] u8 stat_mode() const noexcept;
    [[nodiscard]] u8 interrupt_mode() const noexcept;
    [[nodiscard]] int ly_for_comparison() const noexcept;
};
} // namespace gb

#endif
