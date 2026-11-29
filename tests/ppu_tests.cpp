#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "../implementation/emulator.h"

namespace {
using gb::emulator_t;

// Advances the emulator until the PPU reaches the given dot of the given
// scanline. The LY counter is updated at the scanline boundary, so waiting for
// the LY to become `line` also aligns the PPU to the start of that line.
void advance_to(emulator_t& emulator, const unsigned line, const unsigned dot) {
    // LY reads 0 for most of line 153, so that line is reached from line 152.
    if (line == 153) {
        advance_to(emulator, 152, 455);
        emulator.run_cycles(1);
        while (emulator.ppu().dot() < dot) {
            emulator.run_cycles(1);
        }
        return;
    }
    for (unsigned guard = 0; emulator.bus().read(0xFF44) != line || emulator.ppu().dot() < dot; ++guard) {
        assert(guard < 70224u * 4u);
        emulator.run_cycles(1);
    }
}

// Records the dots at which the STAT mode register changes during the next
// `dots` T-cycles.
std::vector<std::pair<unsigned, unsigned>> stat_mode_transitions(emulator_t& emulator,
                                                                   const unsigned dots) {
    std::vector<std::pair<unsigned, unsigned>> transitions;
    unsigned previous = emulator.bus().read(0xFF41) & 0x03u;
    for (unsigned i = 0; i < dots; ++i) {
        emulator.run_cycles(1);
        const unsigned mode = emulator.bus().read(0xFF41) & 0x03u;
        if (mode != previous) {
            transitions.emplace_back(emulator.ppu().dot(), mode);
            previous = mode;
        }
    }
    return transitions;
}

// STAT mode as seen by CPU reads on a line without objects or window. The CPU
// samples the PPU at line dots 0, 4, 8, ... (end of each machine cycle), so
// only those dots are observable; the dots below are the ones the model
// uses. Mode 0 is reported from line dot 253 + SCX % 8: together with the
// mode 0 interrupt at line dot 254 + SCX % 8 this reproduces Mooneye's
// intr_2_mode0_timing(_sprites) and hblank_ly_scx_timing measurements.
void test_stat_mode_windows_on_a_normal_line() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(0xFF40, 0x91);
    bus.write(0xFF43, 0x00);

    advance_to(emulator, 60, 0);
    const auto transitions = stat_mode_transitions(emulator, 455);
    assert((transitions == std::vector<std::pair<unsigned, unsigned>>{{4, 2}, {84, 3}, {253, 0}}));
    assert(emulator.ppu().last_mode3_length() == 172);

    // The mode 3 window grows with the SCX fine scroll.
    bus.write(0xFF43, 0x03);
    advance_to(emulator, 62, 0);
    const auto scx_transitions = stat_mode_transitions(emulator, 455);
    assert((scx_transitions == std::vector<std::pair<unsigned, unsigned>>{{4, 2}, {84, 3}, {256, 0}}));
    assert(emulator.ppu().last_mode3_length() == 175);
}

// The first scanline after the LCD is enabled reports no OAM scan: it starts
// in mode 0, switches to mode 3 at dot 80 and is four dots shorter than a
// normal scanline.
void test_lcd_startup_line_timing() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(0xFF40, 0x11); // LCD off
    emulator.run_cycles(4);   // let the PPU notice that the LCD is off
    bus.write(0xFF40, 0x91); // LCD on

    assert(bus.read(0xFF44) == 0);
    const auto transitions = stat_mode_transitions(emulator, 451);
    assert((transitions == std::vector<std::pair<unsigned, unsigned>>{{80, 3}, {252, 0}}));

    // The startup scanline is 452 dots long: the LY counter changes after
    // 452 T-cycles instead of 456.
    emulator.run_cycles(1);
    assert(emulator.ppu().dot() == 0);
    assert(bus.read(0xFF44) == 1);
}

void test_ly_counter_increments_at_scanline_end() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(0xFF40, 0x91);

    advance_to(emulator, 40, 0);
    assert(bus.read(0xFF44) == 40);
    // The counter still shows the same line at the last dot of the line.
    for (unsigned i = 0; i < 455; ++i) {
        emulator.run_cycles(1);
    }
    assert(emulator.ppu().dot() == 455);
    assert(bus.read(0xFF44) == 40);
    emulator.run_cycles(1);
    assert(emulator.ppu().dot() == 0);
    assert(bus.read(0xFF44) == 41);
}

// The CPU samples the bus at the end of its machine cycle, so a read whose
// machine cycle ends exactly at the scanline boundary observes the new line
// number.
void test_cpu_observes_ly_at_machine_cycle_end() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(0xFF40, 0x91);
    // NOP ; LDH A,($FF44) ; LD ($C000),A ; JR $0100
    bus.write(0x0100, 0x00);
    bus.write(0x0101, 0xF0);
    bus.write(0x0102, 0x44);
    bus.write(0x0103, 0xEA);
    bus.write(0x0104, 0x00);
    bus.write(0x0105, 0xC0);
    bus.write(0x0106, 0x18);
    bus.write(0x0107, 0xF8);

    // Record the iterations at which the scanline ends and at which the CPU
    // stores a new line number.
    std::vector<unsigned> line_ends;
    std::vector<unsigned> stores;
    unsigned previous_dot = emulator.ppu().dot();
    unsigned previous_stored = bus.read(0xC000);
    for (unsigned iteration = 0; iteration < 2000; ++iteration) {
        emulator.run_cycles(1);
        const unsigned dot = emulator.ppu().dot();
        if (dot == 0 && previous_dot == 455) {
            line_ends.push_back(iteration);
        }
        previous_dot = dot;
        const unsigned stored = bus.read(0xC000);
        if (stored != previous_stored) {
            stores.push_back(iteration);
            previous_stored = stored;
        }
    }
    assert(!line_ends.empty());
    assert(!stores.empty());

    // The LDH reads LY in its second machine cycle and the store happens four
    // machine cycles later, so a read that completes exactly at the scanline
    // boundary stores the new line number 16 T-cycles after the boundary. A
    // CPU that sampled the bus one T-cycle earlier would still see the old
    // line number and store it one loop later.
    bool coincident = false;
    for (const unsigned line_end : line_ends) {
        for (const unsigned store : stores) {
            if (store == line_end + 16) {
                coincident = true;
            }
        }
    }
    assert(coincident);
}

// DMG hardware blocks CPU writes to OAM and VRAM in slightly different
// windows than CPU reads: the OAM scan ends at dot 80, but mode 3 only starts
// at dot 84, so writes are still accepted in between while reads are blocked.
void test_oam_vram_write_blocking_windows() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(0xFF40, 0x91);
    bus.write(0xFF43, 0x00);

    // During the OAM scan (mode 2) OAM writes are blocked.
    advance_to(emulator, 70, 10);
    bus.write(0xFE00, 0x11);
    bus.write(0x8000, 0x22);

    // At dot 80 the mode 3 window starts for the bus, but the writes are only
    // blocked from dot 84 onwards.
    advance_to(emulator, 70, 82);
    bus.write(0xFE00, 0x5A);
    bus.write(0x8000, 0xA5);
    // Reads are blocked while mode 3 is active.
    assert(bus.read(0xFE00) == 0xFF);
    assert(bus.read(0x8000) == 0xFF);

    // During mode 3 the writes are blocked as well.
    advance_to(emulator, 70, 120);
    bus.write(0xFE00, 0x77);
    bus.write(0x8000, 0x88);

    // In the HBlank the bus is accessible again.
    advance_to(emulator, 70, 260);
    assert(bus.read(0xFE00) == 0x5A);
    assert(bus.read(0x8000) == 0xA5);
}

// The bus blocking is evaluated at the machine cycle in which the CPU access
// happens, not at the start of the instruction.
void test_cpu_write_blocking_uses_access_phase() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(0xFF40, 0x91);
    // LD B,$00 ; LD A,B ; LD ($8000),A ; INC B ; JR $0100
    bus.write(0x0100, 0x06);
    bus.write(0x0101, 0x00);
    bus.write(0x0102, 0x78);
    bus.write(0x0103, 0xEA);
    bus.write(0x0104, 0x00);
    bus.write(0x0105, 0x80);
    bus.write(0x0106, 0x04);
    bus.write(0x0107, 0x18);
    bus.write(0x0108, 0xF7);

    // Collect the dots at which the writes reached VRAM.
    std::vector<unsigned> accepted;
    unsigned previous = bus.read(0x8000);
    for (unsigned iteration = 0; iteration < 4000; ++iteration) {
        emulator.run_cycles(1);
        const unsigned value = bus.read(0x8000);
        if (value != previous) {
            previous = value;
            accepted.push_back(emulator.ppu().dot());
        }
    }
    assert(!accepted.empty());
    bool before_mode3 = false;
    bool after_mode3 = false;
    for (const unsigned dot : accepted) {
        // VRAM writes are blocked while mode 3 is active, that is from dot
        // 84 until the start of the HBlank at dot 253 (observed by the CPU at
        // its next access, dot 256).
        assert(dot < 84 || dot >= 253);
        before_mode3 = before_mode3 || dot < 84;
        after_mode3 = after_mode3 || dot >= 253;
    }
    assert(before_mode3);
    assert(after_mode3);
}
// Fills the OAM with a deterministic pattern. The LCD has to be off, or the
// OAM scan has to be over, because the OAM is not accessible while the PPU
// scans it.
void fill_oam(emulator_t& emulator) {
    auto& bus = emulator.bus();
    for (unsigned index = 0; index < 0xA0; ++index) {
        bus.write(static_cast<std::uint16_t>(0xFE00 + index),
                  static_cast<std::uint8_t>(0x0B + index));
    }
}

[[nodiscard]] std::vector<std::uint8_t> read_oam(emulator_t& emulator) {
    std::vector<std::uint8_t> oam;
    oam.reserve(0xA0);
    for (unsigned index = 0; index < 0xA0; ++index) {
        oam.push_back(emulator.bus().read_unrestricted(static_cast<std::uint16_t>(0xFE00 + index)));
    }
    return oam;
}

// The DMG OAM corruption bug. While the PPU scans OAM, an access to the OAM
// address range corrupts the row of OAM the PPU is reading: the first word of
// the row is replaced by a bitwise combination of the words around it and the
// rest of the row is copied from the preceding row. The first row holds the
// first two objects and is never affected.
void test_oam_corruption_write_pattern() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    fill_oam(emulator);

    // The PPU scans the fifth row of OAM.
    bus.set_ppu_state(2, true, 5);
    bus.write(0xFE00, 0xFF);
    bus.set_ppu_state(0, true, 0xFF);

    const auto oam = read_oam(emulator);
    // Row 5 becomes the copy of row 4 with a replaced first word; the rows
    // before it are untouched.
    const std::vector<std::uint8_t> expected_row5{0x2B, 0x34, 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x32};
    for (unsigned index = 0; index < 8; ++index) {
        assert(oam.at(5 * 8 + index) == expected_row5.at(index));
    }
    for (unsigned index = 0; index < 5 * 8; ++index) {
        assert(oam.at(index) == static_cast<std::uint8_t>(0x0B + index));
    }
    for (unsigned index = 6 * 8; index < 0xA0; ++index) {
        assert(oam.at(index) == static_cast<std::uint8_t>(0x0B + index));
    }
}

// A read of the OAM address range corrupts the scanned row like a write, but
// the first word of the row is combined differently.
void test_oam_corruption_read_pattern() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    fill_oam(emulator);

    bus.set_ppu_state(2, true, 5);
    assert(bus.read(0xFE00) == 0xFF);
    bus.set_ppu_state(0, true, 0xFF);

    const auto oam = read_oam(emulator);
    const std::vector<std::uint8_t> expected_row5{0x2B, 0x3C, 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x32};
    for (unsigned index = 0; index < 8; ++index) {
        assert(oam.at(5 * 8 + index) == expected_row5.at(index));
    }
    for (unsigned index = 0; index < 5 * 8; ++index) {
        assert(oam.at(index) == static_cast<std::uint8_t>(0x0B + index));
    }
}

// The first row of the OAM holds the first two objects and is never
// corrupted.
void test_oam_corruption_skips_the_first_row() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    fill_oam(emulator);

    bus.set_ppu_state(2, true, 0);
    bus.write(0xFE00, 0xFF);
    bus.set_ppu_state(0, true, 0xFF);

    const auto oam = read_oam(emulator);
    for (unsigned index = 0; index < 0xA0; ++index) {
        assert(oam.at(index) == static_cast<std::uint8_t>(0x0B + index));
    }
}

// The 16-bit increment/decrement unit of the CPU drives the address bus even
// when the instruction performs no memory access of its own. An increment or
// decrement of a 16-bit register that holds an address in the OAM range
// therefore corrupts the scanned row while the PPU scans OAM.
void test_oam_corruption_from_increment_decrement() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    fill_oam(emulator);
    bus.write(0xFF40, 0x91);

    // LD DE,$FE00 ; INC DE ; LD DE,$FE00 ; JR $0100
    bus.write(0x0100, 0x11);
    bus.write(0x0101, 0x00);
    bus.write(0x0102, 0xFE);
    bus.write(0x0103, 0x13);
    bus.write(0x0104, 0x11);
    bus.write(0x0105, 0x00);
    bus.write(0x0106, 0xFE);
    bus.write(0x0107, 0x18);
    bus.write(0x0108, 0xF7);

    // The loop runs until the increment lands inside the OAM scan of a
    // scanline, which corrupts one row of the OAM.
    emulator.run_cycles(70224 * 4);
    bool corrupted = false;
    for (unsigned index = 0; index < 0xA0; ++index) {
        if (bus.read_unrestricted(static_cast<std::uint16_t>(0xFE00 + index)) !=
            static_cast<std::uint8_t>(0x0B + index)) {
            corrupted = true;
        }
    }
    assert(corrupted);
}

// ---------------------------------------------------------------------------
// Helpers for rendering tests: VRAM/OAM are written with the LCD off, then
// the LCD is enabled and complete frames are rendered. The first frame after
// the LCD is switched on is not displayed by the DMG.
// ---------------------------------------------------------------------------
void lcd_off(emulator_t& emulator) {
    emulator.bus().write(0xFF40, 0x00);
    emulator.run_cycles(4);
}

void run_frames(emulator_t& emulator, const unsigned frames) {
    for (unsigned n = 0; n < frames; ++n) {
        emulator.ppu_frame_consumed();
        while (!emulator.ppu().frame_ready()) {
            emulator.run_cycles(1);
        }
    }
    emulator.ppu_frame_consumed();
}

[[nodiscard]] unsigned pixel(const emulator_t& emulator, const unsigned x, const unsigned y) {
    return emulator.frame().at((static_cast<std::size_t>(y) * 160) + x);
}

// Writes an 8x8 tile whose rows all have the given bitplanes.
void solid_tile(emulator_t& emulator, const std::uint16_t address, const std::uint8_t low,
                const std::uint8_t high) {
    for (unsigned row = 0; row < 8; ++row) {
        emulator.bus().write(static_cast<std::uint16_t>(address + (row * 2)), low);
        emulator.bus().write(static_cast<std::uint16_t>(address + (row * 2) + 1), high);
    }
}

void set_object(emulator_t& emulator, const unsigned index, const std::uint8_t y,
                const std::uint8_t x, const std::uint8_t tile, const std::uint8_t flags) {
    auto& bus = emulator.bus();
    const auto base = static_cast<std::uint16_t>(0xFE00 + (index * 4));
    bus.write(base, y);
    bus.write(static_cast<std::uint16_t>(base + 1), x);
    bus.write(static_cast<std::uint16_t>(base + 2), tile);
    bus.write(static_cast<std::uint16_t>(base + 3), flags);
}

void clear_oam(emulator_t& emulator) {
    for (unsigned index = 0; index < 0xA0; ++index) {
        emulator.bus().write(static_cast<std::uint16_t>(0xFE00 + index), 0);
    }
}

// Mode 3 length of line 40 with the given objects (all covering line 40).
[[nodiscard]] unsigned mode3_length_with_objects(const std::vector<std::uint8_t>& xs,
                                                 const std::uint8_t scx) {
    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    for (unsigned i = 0; i < xs.size(); ++i) {
        set_object(emulator, i, 16 + 38, xs.at(i), 0, 0);
    }
    emulator.bus().write(0xFF43, scx);
    emulator.bus().write(0xFF40, 0x93);
    advance_to(emulator, 41, 0);
    return emulator.ppu().last_mode3_length();
}

// The object penalty algorithm of Pan Docs ("OBJ penalty algorithm"): per
// object 6 dots plus, for the first object in each background tile, the
// number of that tile's pixels right of the object's leftmost pixel minus 2.
// An object at X = 0 costs 11 dots. Objects are taken from left to right.
[[nodiscard]] unsigned pandocs_object_penalty(std::vector<std::uint8_t> xs, const std::uint8_t scx) {
    std::sort(xs.begin(), xs.end());
    unsigned penalty = 0;
    std::vector<int> tiles;
    bool first_x0 = true;
    for (const unsigned x : xs) {
        if (x >= 168) {
            continue;
        }
        if (x == 0 && first_x0) {
            // Mooneye intr_2_mode0_timing_sprites: only the first object at
            // X = 0 costs 11 dots; further ones cost the flat 6 dots.
            first_x0 = false;
            penalty += 11;
            tiles.push_back(-2);
            continue;
        }
        if (x == 0) {
            penalty += 6;
            continue;
        }
        const int pixel = static_cast<int>(x) - 8 + static_cast<int>(scx & 7u);
        const int tile = pixel >= 0 ? pixel / 8 : -1;
        if (std::find(tiles.begin(), tiles.end(), tile) == tiles.end()) {
            tiles.push_back(tile);
            const int right = 7 - (((pixel % 8) + 8) % 8);
            penalty += static_cast<unsigned>(std::max(0, right - 2));
        }
        penalty += 6;
    }
    return penalty;
}

void test_object_penalties_follow_pan_docs() {
    const std::vector<std::vector<std::uint8_t>> cases{
        {0},  {1},  {2},  {3},  {4},  {5},  {6},  {7},  {8},  {9},  {12},  {16}, {160},
        {164}, {167}, {168}, {0, 0}, {0, 0, 0}, {0, 8}, {4, 12}, {8, 16}, {4, 4, 4, 4, 4, 4, 4, 4, 4, 4},
        {0, 8, 16, 24, 32, 40, 48, 56, 64, 72}, {1, 9, 17, 25, 33, 41, 49, 57, 65, 73},
        {72, 64, 56, 48, 40, 32, 24, 16, 8, 0}};
    for (const auto& xs : cases) {
        for (const std::uint8_t scx : {std::uint8_t{0}, std::uint8_t{3}, std::uint8_t{7}}) {
            const unsigned length = mode3_length_with_objects(xs, scx);
            assert(length == 172u + (scx & 7u) + pandocs_object_penalty(xs, scx));
        }
    }
}

// Only ten objects are selected per line, in OAM order, regardless of X.
void test_ten_objects_per_line() {
    std::vector<std::uint8_t> xs(12, 80);
    assert(mode3_length_with_objects(xs, 0) == mode3_length_with_objects(
                                                   std::vector<std::uint8_t>(10, 80), 0));
}

// The window costs 6 dots when it starts.
void test_window_penalty() {
    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    auto& bus = emulator.bus();
    bus.write(0xFF4A, 0);   // WY
    bus.write(0xFF4B, 87);  // WX: window from x = 80
    bus.write(0xFF40, 0xA1); // LCD, window, BG
    advance_to(emulator, 41, 0);
    assert(emulator.ppu().last_mode3_length() == 178);
}

// Interrupt request dots: mode 2 at the LY change on lines 1-143 and one dot
// later on line 0, mode 0 one dot after STAT reports mode 0, VBlank at dot 2
// of line 144.
[[nodiscard]] unsigned dot_of_next_request(emulator_t& emulator, const std::uint8_t mask) {
    auto& bus = emulator.bus();
    bus.write(0xFF0F, 0);
    for (unsigned i = 0; i < 70224 * 2; ++i) {
        emulator.run_cycles(1);
        if ((bus.read(0xFF0F) & mask) != 0) {
            return emulator.ppu().dot();
        }
    }
    assert(false);
    return 0;
}

void test_interrupt_request_dots() {
    {
        emulator_t emulator;
        emulator.bus().write(0xFF40, 0x91);
        emulator.bus().write(0xFF41, 0x20); // mode 2 source
        advance_to(emulator, 20, 100);
        assert(dot_of_next_request(emulator, 0x02) == 0);
        assert(emulator.bus().read(0xFF44) == 21);
        advance_to(emulator, 153, 100);
        assert(dot_of_next_request(emulator, 0x02) == 1);
        assert(emulator.bus().read(0xFF44) == 0);
    }
    {
        emulator_t emulator;
        emulator.bus().write(0xFF40, 0x91);
        emulator.bus().write(0xFF41, 0x08); // mode 0 source
        advance_to(emulator, 20, 100);
        assert(dot_of_next_request(emulator, 0x02) == 254);
    }
    {
        emulator_t emulator;
        emulator.bus().write(0xFF40, 0x91);
        advance_to(emulator, 143, 100);
        assert(dot_of_next_request(emulator, 0x01) == 2);
        assert(emulator.bus().read(0xFF44) == 144);
    }
}

// LY reads 153 only for the first dots of line 153; the LY=LYC comparator is
// briefly invalid when LY changes and compares 0 from line dot 9 of line 153.
void test_line_153_and_lyc_comparator() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(0xFF40, 0x91);
    advance_to(emulator, 153, 0);
    assert(bus.read(0xFF44) == 153);
    emulator.run_cycles(4);
    assert(bus.read(0xFF44) == 0);

    bus.write(0xFF45, 0);
    advance_to(emulator, 152, 200);
    while (bus.read(0xFF44) != 0 || emulator.ppu().dot() < 8) {
        emulator.run_cycles(1);
    }
    assert((bus.read(0xFF41) & 0x04u) == 0); // line 153, dot 8: nothing compared
    emulator.run_cycles(1);
    assert((bus.read(0xFF41) & 0x04u) != 0); // dot 9: LY=LYC=0

    bus.write(0xFF45, 30);
    advance_to(emulator, 30, 0);
    assert((bus.read(0xFF41) & 0x04u) == 0); // dot 0 of line 30: invalid
    emulator.run_cycles(1);
    assert((bus.read(0xFF41) & 0x04u) != 0);
}

// Background rendering: palette, unsigned and signed tile addressing, maps.
void test_background_tiles_and_addressing() {
    emulator_t emulator;
    lcd_off(emulator);
    auto& bus = emulator.bus();
    solid_tile(emulator, 0x8010, 0xFF, 0x00); // tile 1 (unsigned): color 1
    solid_tile(emulator, 0x9010, 0x00, 0xFF); // tile 1 (signed):   color 2
    solid_tile(emulator, 0x8800, 0xFF, 0xFF); // tile 0x80 (both):  color 3
    for (unsigned i = 0; i < 0x400; ++i) {
        bus.write(static_cast<std::uint16_t>(0x9800 + i), 1);
        bus.write(static_cast<std::uint16_t>(0x9C00 + i), 0x80);
    }
    bus.write(0xFF47, 0xE4);
    bus.write(0xFF40, 0x91); // $8000 addressing, map $9800
    run_frames(emulator, 2);
    assert(pixel(emulator, 0, 0) == 1 && pixel(emulator, 159, 143) == 1);

    lcd_off(emulator);
    bus.write(0xFF40, 0x81); // $8800 (signed) addressing, map $9800
    run_frames(emulator, 2);
    assert(pixel(emulator, 50, 50) == 2);

    lcd_off(emulator);
    bus.write(0xFF40, 0x89); // signed addressing, map $9C00 (tile 0x80 = $8800)
    run_frames(emulator, 2);
    assert(pixel(emulator, 50, 50) == 3);

    lcd_off(emulator);
    bus.write(0xFF47, 0x1B); // inverted palette
    bus.write(0xFF40, 0x91);
    run_frames(emulator, 2);
    assert(pixel(emulator, 7, 7) == 2);

    // LCDC.0 clear: background and window show color 0.
    lcd_off(emulator);
    bus.write(0xFF47, 0xE4);
    bus.write(0xFF40, 0x90);
    run_frames(emulator, 2);
    assert(pixel(emulator, 7, 7) == 0);
}

// SCX/SCY scrolling, including fine scroll.
void test_background_scrolling() {
    emulator_t emulator;
    lcd_off(emulator);
    auto& bus = emulator.bus();
    // Tile 1: only the leftmost column is set (color 3).
    solid_tile(emulator, 0x8010, 0x80, 0x80);
    // Tile 2: rows 0-3 color 3, rows 4-7 color 0.
    for (unsigned row = 0; row < 8; ++row) {
        const std::uint8_t value = row < 4 ? 0xFF : 0x00;
        bus.write(static_cast<std::uint16_t>(0x8020 + (row * 2)), value);
        bus.write(static_cast<std::uint16_t>(0x8021 + (row * 2)), value);
    }
    for (unsigned i = 0; i < 0x400; ++i) {
        bus.write(static_cast<std::uint16_t>(0x9800 + i), 1);
        bus.write(static_cast<std::uint16_t>(0x9C00 + i), 2);
    }
    bus.write(0xFF47, 0xE4);
    bus.write(0xFF43, 3);
    bus.write(0xFF40, 0x91);
    run_frames(emulator, 2);
    // With SCX = 3 the set column of each tile appears at x = 5, 13, ...
    assert(pixel(emulator, 5, 10) == 3 && pixel(emulator, 4, 10) == 0 && pixel(emulator, 13, 10) == 3);

    lcd_off(emulator);
    bus.write(0xFF43, 0);
    bus.write(0xFF42, 2);
    bus.write(0xFF40, 0x99); // map $9C00
    run_frames(emulator, 2);
    // SCY = 2: screen rows 0-1 show tile rows 2-3 (set), rows 2-5 show 4-7.
    assert(pixel(emulator, 0, 1) == 3 && pixel(emulator, 0, 2) == 0 && pixel(emulator, 0, 6) == 3);
}

// Objects: transparency, palettes, flips, 8x16 tiles, priority.
void test_object_rendering() {
    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    auto& bus = emulator.bus();
    // Tile 1: left half color 1, right half color 2 (top row: color 3 at x0).
    for (unsigned row = 0; row < 8; ++row) {
        bus.write(static_cast<std::uint16_t>(0x8010 + (row * 2)), 0xF0);
        bus.write(static_cast<std::uint16_t>(0x8011 + (row * 2)), row == 0 ? 0x8F : 0x0F);
    }
    solid_tile(emulator, 0x8020, 0xFF, 0xFF); // tile 2: color 3
    solid_tile(emulator, 0x8030, 0xFF, 0x00); // tile 3: color 1
    solid_tile(emulator, 0x8040, 0x00, 0x00); // tile 4: transparent
    for (unsigned i = 0; i < 0x400; ++i) {
        bus.write(static_cast<std::uint16_t>(0x9800 + i), 0); // background tile 0: color 0
    }
    bus.write(0xFF47, 0xE4);
    bus.write(0xFF48, 0xE4); // OBP0 identity
    bus.write(0xFF49, 0x1B); // OBP1 inverted

    set_object(emulator, 0, 16 + 10, 8 + 10, 1, 0x00);  // plain at (10,10)
    set_object(emulator, 1, 16 + 30, 8 + 10, 1, 0x20);  // X flip
    set_object(emulator, 2, 16 + 50, 8 + 10, 1, 0x40);  // Y flip
    set_object(emulator, 3, 16 + 70, 8 + 10, 3, 0x10);  // OBP1: color 1 -> shade 2
    // Priority: lower X wins over OAM order; equal X: lower OAM index wins.
    set_object(emulator, 4, 16 + 90, 8 + 14, 3, 0x00); // X=14, color 1
    set_object(emulator, 5, 16 + 90, 8 + 10, 2, 0x00); // X=10, color 3 (wins at 14..17)
    set_object(emulator, 6, 16 + 110, 8 + 10, 2, 0x00); // same X, index 6 wins
    set_object(emulator, 7, 16 + 110, 8 + 10, 3, 0x00);
    // A transparent object in front does not hide the one behind it.
    set_object(emulator, 8, 16 + 130, 8 + 10, 4, 0x00);
    set_object(emulator, 9, 16 + 130, 8 + 10, 2, 0x00);
    bus.write(0xFF40, 0x93);
    run_frames(emulator, 2);

    assert(pixel(emulator, 10, 10) == 3 && pixel(emulator, 11, 10) == 1 && pixel(emulator, 14, 11) == 2);
    assert(pixel(emulator, 17, 30) == 3 && pixel(emulator, 10, 30) == 2); // X flip
    assert(pixel(emulator, 10, 57) == 3 && pixel(emulator, 10, 50) == 1); // Y flip
    assert(pixel(emulator, 10, 70) == 2);                                 // OBP1
    assert(pixel(emulator, 15, 90) == 3 && pixel(emulator, 20, 90) == 1); // lower X wins
    assert(pixel(emulator, 12, 110) == 3);                                // OAM order
    assert(pixel(emulator, 12, 130) == 3);                                // transparency

    // 8x16: bit 0 of the tile index is ignored; Y flip covers 16 rows.
    lcd_off(emulator);
    clear_oam(emulator);
    set_object(emulator, 0, 16 + 20, 8 + 40, 3, 0x00); // tiles 2 (top) and 3 (bottom)
    set_object(emulator, 1, 16 + 60, 8 + 40, 2, 0x40); // flipped: tile 3 on top
    bus.write(0xFF40, 0x97);
    run_frames(emulator, 2);
    assert(pixel(emulator, 40, 20) == 3 && pixel(emulator, 40, 28) == 1);
    assert(pixel(emulator, 40, 60) == 1 && pixel(emulator, 40, 68) == 3);

    // OBJ-to-BG priority: behind non-zero background colors only.
    lcd_off(emulator);
    clear_oam(emulator);
    solid_tile(emulator, 0x8000, 0xFF, 0x00); // background tile 0: color 1
    for (unsigned i = 0; i < 0x20; ++i) {
        bus.write(static_cast<std::uint16_t>(0x9800 + i), 4); // row 0 of the map: color 0
    }
    set_object(emulator, 0, 16 + 2, 8 + 2, 2, 0x80);   // over color 0 (map row 0)
    set_object(emulator, 1, 16 + 20, 8 + 2, 2, 0x80);  // over color 1
    bus.write(0xFF40, 0x93);
    run_frames(emulator, 2);
    assert(pixel(emulator, 3, 3) == 3);
    assert(pixel(emulator, 3, 21) == 1);

    // LCDC.0 clear: objects are still drawn, and always in front.
    lcd_off(emulator);
    bus.write(0xFF40, 0x92);
    run_frames(emulator, 2);
    assert(pixel(emulator, 3, 21) == 3 && pixel(emulator, 30, 30) == 0);

    // LCDC.1 clear hides objects.
    lcd_off(emulator);
    bus.write(0xFF40, 0x91);
    run_frames(emulator, 2);
    assert(pixel(emulator, 3, 3) == 0);
}

// Window: position, map selection, and the internal line counter, which only
// advances on lines where the window was drawn.
void test_window_rendering_and_line_counter() {
    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    auto& bus = emulator.bus();
    // Window map ($9C00): row r of the map uses tile 1 + (r & 1).
    solid_tile(emulator, 0x8010, 0xFF, 0x00); // color 1
    solid_tile(emulator, 0x8020, 0xFF, 0xFF); // color 3
    for (unsigned i = 0; i < 0x400; ++i) {
        bus.write(static_cast<std::uint16_t>(0x9800 + i), 0);
        bus.write(static_cast<std::uint16_t>(0x9C00 + i), static_cast<std::uint8_t>(1 + ((i / 32) & 1)));
    }
    bus.write(0xFF47, 0xE4);
    bus.write(0xFF4A, 16);  // WY
    bus.write(0xFF4B, 87);  // WX: window from x = 80
    bus.write(0xFF40, 0xF1); // window map $9C00, window on
    run_frames(emulator, 2);
    assert(pixel(emulator, 79, 20) == 0 && pixel(emulator, 80, 20) == 1); // window row 4 (map row 0)
    assert(pixel(emulator, 80, 15) == 0);                                 // above WY
    assert(pixel(emulator, 80, 16 + 8) == 3);                             // map row 1

    // Hiding the window with WX >= 167 for 8 lines does not advance the
    // window line counter: the window continues with map row 1 afterwards.
    lcd_off(emulator);
    bus.write(0xFF4A, 0);
    bus.write(0xFF4B, 7);
    bus.write(0xFF40, 0xF1);
    // Hide the window on lines 8-15 by setting WX during those lines.
    run_frames(emulator, 1);
    for (unsigned frame = 0; frame < 2; ++frame) {
        advance_to(emulator, 8, 300);
        bus.write(0xFF4B, 200);
        advance_to(emulator, 16, 4);
        bus.write(0xFF4B, 7);
        emulator.ppu_frame_consumed();
        while (!emulator.ppu().frame_ready()) {
            emulator.run_cycles(1);
        }
    }
    assert(pixel(emulator, 0, 0) == 1);  // window row 0
    assert(pixel(emulator, 0, 10) == 0); // hidden: background
    assert(pixel(emulator, 0, 16) == 3); // window row 8 -> map row 1
}

// A palette write during mode 3 changes the pixels from a fixed position on,
// with one pixel showing old | new (DMG access conflict).
void test_palette_write_during_mode3() {
    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    auto& bus = emulator.bus();
    for (unsigned i = 0; i < 0x400; ++i) {
        bus.write(static_cast<std::uint16_t>(0x9800 + i), 0); // color 0 everywhere
    }
    solid_tile(emulator, 0x8000, 0x00, 0x00);
    bus.write(0xFF47, 0x01); // color 0 -> shade 1
    bus.write(0xFF40, 0x91);
    run_frames(emulator, 1);
    for (unsigned frame = 0; frame < 2; ++frame) {
        advance_to(emulator, 50, 0);
        bus.write(0xFF47, 0x01);
        // Line dot 120 is a CPU access point; the write lands after it.
        advance_to(emulator, 50, 120);
        bus.write(0xFF47, 0x02); // shade 2; old | new = shade 3
        emulator.ppu_frame_consumed();
        while (!emulator.ppu().frame_ready()) {
            emulator.run_cycles(1);
        }
    }
    // Pixel x is emitted at line dot 96 + x (pipeline frame); the write is
    // seen from line dot 121, so pixel 25 shows old | new.
    assert(pixel(emulator, 24, 50) == 1);
    assert(pixel(emulator, 25, 50) == 3);
    assert(pixel(emulator, 26, 50) == 2);
}

// The LCD shows a blank screen while it is off and during the first frame
// after it is switched on.
void test_lcd_off_and_first_frame_blank() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    lcd_off(emulator);
    solid_tile(emulator, 0x8000, 0xFF, 0xFF);
    for (unsigned i = 0; i < 0x400; ++i) {
        bus.write(static_cast<std::uint16_t>(0x9800 + i), 0);
    }
    bus.write(0xFF47, 0xE4);
    assert(pixel(emulator, 10, 10) == 0);
    assert((bus.read(0xFF41) & 3u) == 0 && bus.read(0xFF44) == 0);
    bus.write(0xFF40, 0x91);
    run_frames(emulator, 1);
    assert(pixel(emulator, 10, 10) == 0); // first frame not shown
    run_frames(emulator, 1);
    assert(pixel(emulator, 10, 10) == 3);
    lcd_off(emulator);
    assert(pixel(emulator, 10, 10) == 0);
}

// During OAM DMA the PPU reads 0xFF from OAM, so the OAM scan finds no
// objects.
void test_oam_dma_hides_objects_from_scan() {
    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    auto& bus = emulator.bus();
    set_object(emulator, 0, 16 + 40, 80, 0, 0);
    bus.write(0xFF40, 0x93);
    advance_to(emulator, 41, 0);
    assert(emulator.ppu().last_mode3_length() > 172);
    // Start a DMA (from WRAM, which holds the same object) just before line
    // 50; it runs for 640 dots and covers the OAM scan of line 50.
    for (unsigned i = 0; i < 0xA0; ++i) {
        bus.write(static_cast<std::uint16_t>(0xC000 + i), bus.read_unrestricted(static_cast<std::uint16_t>(0xFE00 + i)));
    }
    advance_to(emulator, 49, 400);
    bus.write(0xFF46, 0xC0);
    advance_to(emulator, 51, 0);
    assert(emulator.ppu().last_mode3_length() == 172);
}
} // namespace

int main() {
    gb::emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(0xFF40, 0x91);
    bus.write(0xFF47, 0xE4);
    for (unsigned tile = 0; tile < 16; ++tile) {
        bus.write(static_cast<std::uint16_t>(0x8000 + tile), 0xFF);
        bus.write(static_cast<std::uint16_t>(0x8000 + tile + 1), 0x00);
    }
    emulator.run_cycles(70224);
    assert(bus.read(0xFF44) < 154);
    assert((static_cast<unsigned>(bus.read(0xFF0F)) & 1u) != 0);
    assert(emulator.frame().size() == std::size_t{160} * 144);
    assert(emulator.cpu().cycles() == 70224 / 4);

    test_stat_mode_windows_on_a_normal_line();
    test_lcd_startup_line_timing();
    test_ly_counter_increments_at_scanline_end();
    test_cpu_observes_ly_at_machine_cycle_end();
    test_oam_vram_write_blocking_windows();
    test_cpu_write_blocking_uses_access_phase();
    test_oam_corruption_write_pattern();
    test_oam_corruption_read_pattern();
    test_oam_corruption_skips_the_first_row();
    test_oam_corruption_from_increment_decrement();
    test_object_penalties_follow_pan_docs();
    test_ten_objects_per_line();
    test_window_penalty();
    test_interrupt_request_dots();
    test_line_153_and_lyc_comparator();
    test_background_tiles_and_addressing();
    test_background_scrolling();
    test_object_rendering();
    test_window_rendering_and_line_counter();
    test_palette_write_during_mode3();
    test_lcd_off_and_first_frame_blank();
    test_oam_dma_hides_objects_from_scan();
    return 0;
}
