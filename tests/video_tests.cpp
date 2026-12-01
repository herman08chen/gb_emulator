// Consolidated test suites. Pass one suite name to run a group in isolation.
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <print>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "../implementation/bit_util.h"
#include "../implementation/byte_io.h"
#include "../implementation/cartridge.h"
#include "../implementation/cgb_compat_palettes.h"
#include "../implementation/cpu.h"
#include "../implementation/emulator.h"
#include "../implementation/hardware.h"
#include "../implementation/memory_bus.h"

namespace ppu {
namespace {
using gb::emulator_t;
using gb::ppu_t;

constexpr unsigned last_line = ppu_t::lines_per_frame - 1; // line 153
constexpr unsigned last_dot = ppu_t::dots_per_line - 1;    // line dot 455
constexpr unsigned dots_per_frame = gb::timing::dots_per_frame;
constexpr unsigned t_cycles_per_m_cycle = gb::timing::t_cycles_per_m_cycle;

// CPU reads of OAM/VRAM that the PPU blocks return 0xFF.
constexpr std::uint8_t blocked_read = 0xFF;

// LCD and background on, unsigned tile data at 0x8000, BG map 0x9800: the
// LCDC value the boot ROM leaves behind.
constexpr unsigned lcdc_bg_on = gb::lcdc::lcd_enable | gb::lcdc::tile_data | gb::lcdc::bg_enable;
constexpr unsigned lcdc_bg_obj_on = lcdc_bg_on | gb::lcdc::obj_enable;

// BGP/OBP0/OBP1 values: colour n is shown as shade n, or as shade 3 - n.
constexpr std::uint8_t palette_identity = 0xE4;
constexpr std::uint8_t palette_inverted = 0x1B;

// Bitplane bytes of a tile row; bit 7 is the leftmost pixel.
constexpr std::uint8_t row_all_pixels = 0xFF;
constexpr std::uint8_t row_left_pixel = 0x80;
constexpr std::uint8_t row_left_half = 0xF0;
constexpr std::uint8_t row_right_half = 0x0F;

// Tile index 0x80 addresses 0x8800 with both tile data addressing modes.
constexpr std::uint8_t shared_tile = 0x80;
constexpr unsigned map_tiles = gb::tiles::map_size * gb::tiles::map_size;

// The object timing tests measure the mode 3 length of this line.
constexpr unsigned measured_line = 40;

// Writes `program` at the cartridge entry point.
void write_program(emulator_t& emulator, const std::span<const std::uint8_t> program) {
    std::uint16_t address = gb::cart_header::entry_point;
    for (const std::uint8_t byte : program) {
        emulator.bus().write(address++, byte);
    }
}

// Advances the emulator until the PPU reaches the given dot of the given
// scanline. The LY counter is updated at the scanline boundary, so waiting for
// the LY to become `line` also aligns the PPU to the start of that line.
void advance_to(emulator_t& emulator, const unsigned line, const unsigned dot) {
    // LY reads 0 for most of line 153, so that line is reached from line 152.
    if (line == last_line) {
        advance_to(emulator, last_line - 1, last_dot);
        emulator.run_cycles(1);
        while (emulator.ppu().dot() < dot) {
            emulator.run_cycles(1);
        }
        return;
    }
    for (unsigned guard = 0; emulator.bus().read(gb::io::ly) != line || emulator.ppu().dot() < dot;
         ++guard) {
        assert(guard < dots_per_frame * 4u);
        emulator.run_cycles(1);
    }
}

[[nodiscard]] unsigned stat_mode(emulator_t& emulator) {
    return emulator.bus().read(gb::io::stat) & gb::stat::mode_mask;
}

// Records the dots at which the STAT mode register changes during the next
// `dots` T-cycles.
std::vector<std::pair<unsigned, unsigned>> stat_mode_transitions(emulator_t& emulator,
                                                                   const unsigned dots) {
    std::vector<std::pair<unsigned, unsigned>> transitions;
    unsigned previous = stat_mode(emulator);
    for (unsigned i = 0; i < dots; ++i) {
        emulator.run_cycles(1);
        const unsigned mode = stat_mode(emulator);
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
    constexpr unsigned visible_line = 60;
    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(gb::io::lcdc, lcdc_bg_on);
    bus.write(gb::io::scx, 0);

    advance_to(emulator, visible_line, 0);
    const auto transitions = stat_mode_transitions(emulator, last_dot);
    assert((transitions == std::vector<std::pair<unsigned, unsigned>>{{4, 2}, {84, 3}, {253, 0}}));
    assert(emulator.ppu().last_mode3_length() == 172);

    // The mode 3 window grows with the SCX fine scroll.
    bus.write(gb::io::scx, 3);
    advance_to(emulator, visible_line + 2, 0);
    const auto scx_transitions = stat_mode_transitions(emulator, last_dot);
    assert((scx_transitions == std::vector<std::pair<unsigned, unsigned>>{{4, 2}, {84, 3}, {256, 0}}));
    assert(emulator.ppu().last_mode3_length() == 175);
}

// The first scanline after the LCD is enabled reports no OAM scan: it starts
// in mode 0, switches to mode 3 at dot 80 and is four dots shorter than a
// normal scanline.
void test_lcd_startup_line_timing() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(gb::io::lcdc, gb::lcdc::tile_data | gb::lcdc::bg_enable); // LCD off
    emulator.run_cycles(4); // let the PPU notice that the LCD is off
    bus.write(gb::io::lcdc, lcdc_bg_on); // LCD on

    assert(bus.read(gb::io::ly) == 0);
    const auto transitions = stat_mode_transitions(emulator, ppu_t::startup_line_dots - 1);
    assert((transitions == std::vector<std::pair<unsigned, unsigned>>{{80, 3}, {252, 0}}));

    // The startup scanline is 452 dots long: the LY counter changes after
    // 452 T-cycles instead of 456.
    emulator.run_cycles(1);
    assert(emulator.ppu().dot() == 0);
    assert(bus.read(gb::io::ly) == 1);
}

void test_ly_counter_increments_at_scanline_end() {
    constexpr unsigned line = 40;
    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(gb::io::lcdc, lcdc_bg_on);

    advance_to(emulator, line, 0);
    assert(bus.read(gb::io::ly) == line);
    // The counter still shows the same line at the last dot of the line.
    for (unsigned i = 0; i < last_dot; ++i) {
        emulator.run_cycles(1);
    }
    assert(emulator.ppu().dot() == last_dot);
    assert(bus.read(gb::io::ly) == line);
    emulator.run_cycles(1);
    assert(emulator.ppu().dot() == 0);
    assert(bus.read(gb::io::ly) == line + 1);
}

// The CPU samples the bus at the end of its machine cycle, so a read whose
// machine cycle ends exactly at the scanline boundary observes the new line
// number.
void test_cpu_observes_ly_at_machine_cycle_end() {
    constexpr std::uint16_t stored_ly = gb::memory_map::wram_start;
    constexpr auto program = std::to_array<std::uint8_t>({
        0x00,             // NOP
        0xF0, 0x44,       // LDH A,($FF44)
        0xEA, 0x00, 0xC0, // LD ($C000),A
        0x18, 0xF8,       // JR $0100
    });
    // Long enough to cover several scanline boundaries.
    constexpr unsigned observed_cycles = 2000;
    // The LDH reads LY in its second machine cycle and the store happens four
    // machine cycles later.
    constexpr unsigned read_to_store_cycles = 4 * t_cycles_per_m_cycle;

    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(gb::io::lcdc, lcdc_bg_on);
    write_program(emulator, program);

    // Record the iterations at which the scanline ends and at which the CPU
    // stores a new line number.
    std::vector<unsigned> line_ends;
    std::vector<unsigned> stores;
    unsigned previous_dot = emulator.ppu().dot();
    unsigned previous_stored = bus.read(stored_ly);
    for (unsigned iteration = 0; iteration < observed_cycles; ++iteration) {
        emulator.run_cycles(1);
        const unsigned dot = emulator.ppu().dot();
        if (dot == 0 && previous_dot == last_dot) {
            line_ends.push_back(iteration);
        }
        previous_dot = dot;
        const unsigned stored = bus.read(stored_ly);
        if (stored != previous_stored) {
            stores.push_back(iteration);
            previous_stored = stored;
        }
    }
    assert(!line_ends.empty());
    assert(!stores.empty());

    // A read that completes exactly at the scanline boundary stores the new
    // line number 16 T-cycles after the boundary. A CPU that sampled the bus
    // one T-cycle earlier would still see the old line number and store it
    // one loop later.
    bool coincident = false;
    for (const unsigned line_end : line_ends) {
        for (const unsigned store : stores) {
            if (store == line_end + read_to_store_cycles) {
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
    constexpr unsigned line = 70;
    constexpr unsigned oam_scan_dot = 10;
    constexpr unsigned before_mode3_dot = 82;
    constexpr unsigned mode3_dot = 120;
    constexpr unsigned hblank_dot = 260;
    // Only the values written between the OAM scan and mode 3 are accepted.
    constexpr std::uint8_t oam_scan_oam_value = 0x11;
    constexpr std::uint8_t oam_scan_vram_value = 0x22;
    constexpr std::uint8_t accepted_oam_value = 0x5A;
    constexpr std::uint8_t accepted_vram_value = 0xA5;
    constexpr std::uint8_t mode3_oam_value = 0x77;
    constexpr std::uint8_t mode3_vram_value = 0x88;
    constexpr std::uint16_t oam = gb::memory_map::oam_start;
    constexpr std::uint16_t vram = gb::memory_map::vram_start;

    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(gb::io::lcdc, lcdc_bg_on);
    bus.write(gb::io::scx, 0);

    // During the OAM scan (mode 2) OAM writes are blocked.
    advance_to(emulator, line, oam_scan_dot);
    bus.write(oam, oam_scan_oam_value);
    bus.write(vram, oam_scan_vram_value);

    // At dot 80 the mode 3 window starts for the bus, but the writes are only
    // blocked from dot 84 onwards.
    advance_to(emulator, line, before_mode3_dot);
    bus.write(oam, accepted_oam_value);
    bus.write(vram, accepted_vram_value);
    // Reads are blocked while mode 3 is active.
    assert(bus.read(oam) == blocked_read);
    assert(bus.read(vram) == blocked_read);

    // During mode 3 the writes are blocked as well.
    advance_to(emulator, line, mode3_dot);
    bus.write(oam, mode3_oam_value);
    bus.write(vram, mode3_vram_value);

    // In the HBlank the bus is accessible again.
    advance_to(emulator, line, hblank_dot);
    assert(bus.read(oam) == accepted_oam_value);
    assert(bus.read(vram) == accepted_vram_value);
}

// The bus blocking is evaluated at the machine cycle in which the CPU access
// happens, not at the start of the instruction.
void test_cpu_write_blocking_uses_access_phase() {
    constexpr auto program = std::to_array<std::uint8_t>({
        0x06, 0x00,       // LD B,$00
        0x78,             // LD A,B
        0xEA, 0x00, 0x80, // LD ($8000),A
        0x04,             // INC B
        0x18, 0xF7,       // JR $0100
    });
    constexpr unsigned observed_cycles = 4000;
    // VRAM writes are blocked while mode 3 is active, that is from dot 84
    // until the start of the HBlank at dot 253 (observed by the CPU at its
    // next access, dot 256).
    constexpr unsigned mode3_first_dot = 84;
    constexpr unsigned hblank_first_dot = 253;

    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(gb::io::lcdc, lcdc_bg_on);
    write_program(emulator, program);

    // Collect the dots at which the writes reached VRAM.
    std::vector<unsigned> accepted;
    unsigned previous = bus.read(gb::memory_map::vram_start);
    for (unsigned iteration = 0; iteration < observed_cycles; ++iteration) {
        emulator.run_cycles(1);
        const unsigned value = bus.read(gb::memory_map::vram_start);
        if (value != previous) {
            previous = value;
            accepted.push_back(emulator.ppu().dot());
        }
    }
    assert(!accepted.empty());
    bool before_mode3 = false;
    bool after_mode3 = false;
    for (const unsigned dot : accepted) {
        assert(dot < mode3_first_dot || dot >= hblank_first_dot);
        before_mode3 = before_mode3 || dot < mode3_first_dot;
        after_mode3 = after_mode3 || dot >= hblank_first_dot;
    }
    assert(before_mode3);
    assert(after_mode3);
}

// A deterministic OAM pattern: byte `index` holds oam_pattern(index).
constexpr unsigned oam_pattern_first_byte = 0x0B;
[[nodiscard]] constexpr std::uint8_t oam_pattern(const unsigned index) {
    return static_cast<std::uint8_t>(oam_pattern_first_byte + index);
}

[[nodiscard]] constexpr std::uint16_t oam_address(const unsigned index) {
    return static_cast<std::uint16_t>(gb::memory_map::oam_start + index);
}

// Fills the OAM with the pattern. The LCD has to be off, or the OAM scan has
// to be over, because the OAM is not accessible while the PPU scans it.
void fill_oam(emulator_t& emulator) {
    auto& bus = emulator.bus();
    for (unsigned index = 0; index < gb::memory_map::oam_size; ++index) {
        bus.write(oam_address(index), oam_pattern(index));
    }
}

[[nodiscard]] std::vector<std::uint8_t> read_oam(emulator_t& emulator) {
    std::vector<std::uint8_t> oam;
    oam.reserve(gb::memory_map::oam_size);
    for (unsigned index = 0; index < gb::memory_map::oam_size; ++index) {
        oam.push_back(emulator.bus().read_unrestricted(oam_address(index)));
    }
    return oam;
}

// The OAM scan reads OAM in rows of 8 bytes, two objects per row.
constexpr unsigned oam_row_bytes = 2 * gb::oam_entry::size;
using oam_row = std::array<std::uint8_t, oam_row_bytes>;
// The row the corruption tests let the PPU scan.
constexpr unsigned scanned_row = 5;
// Puts the bus into the state of a PPU that scans OAM row `row`, and back
// into HBlank.
void begin_oam_scan(gb::memory_bus_t& bus, const unsigned row) {
    constexpr std::uint8_t mode = gb::ppu_mode::oam_scan;
    bus.set_ppu_state(mode, true, row);
}
void end_oam_scan(gb::memory_bus_t& bus) {
    bus.set_ppu_state(gb::ppu_mode::hblank, true);
}
// The CPU write that triggers the corruption is itself blocked.
constexpr std::uint8_t ignored_write = 0xFF;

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
    begin_oam_scan(bus, scanned_row);
    bus.write(gb::memory_map::oam_start, ignored_write);
    end_oam_scan(bus);

    const auto oam = read_oam(emulator);
    // Row 5 becomes the copy of row 4 with a replaced first word; the rows
    // before it are untouched.
    constexpr oam_row expected_row5{0x2B, 0x34, 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x32};
    constexpr unsigned row_start = scanned_row * oam_row_bytes;
    for (unsigned index = 0; index < expected_row5.size(); ++index) {
        assert(oam.at(row_start + index) == expected_row5.at(index));
    }
    for (unsigned index = 0; index < row_start; ++index) {
        assert(oam.at(index) == oam_pattern(index));
    }
    for (unsigned index = row_start + oam_row_bytes; index < gb::memory_map::oam_size; ++index) {
        assert(oam.at(index) == oam_pattern(index));
    }
}

// A read of the OAM address range corrupts the scanned row like a write, but
// the first word of the row is combined differently.
void test_oam_corruption_read_pattern() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    fill_oam(emulator);

    begin_oam_scan(bus, scanned_row);
    assert(bus.read(gb::memory_map::oam_start) == blocked_read);
    end_oam_scan(bus);

    const auto oam = read_oam(emulator);
    constexpr oam_row expected_row5{0x2B, 0x3C, 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x32};
    constexpr unsigned row_start = scanned_row * oam_row_bytes;
    for (unsigned index = 0; index < expected_row5.size(); ++index) {
        assert(oam.at(row_start + index) == expected_row5.at(index));
    }
    for (unsigned index = 0; index < row_start; ++index) {
        assert(oam.at(index) == oam_pattern(index));
    }
}

// The first row of the OAM holds the first two objects and is never
// corrupted.
void test_oam_corruption_skips_the_first_row() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    fill_oam(emulator);

    begin_oam_scan(bus, 0);
    bus.write(gb::memory_map::oam_start, ignored_write);
    end_oam_scan(bus);

    const auto oam = read_oam(emulator);
    for (unsigned index = 0; index < gb::memory_map::oam_size; ++index) {
        assert(oam.at(index) == oam_pattern(index));
    }
}

// The 16-bit increment/decrement unit of the CPU drives the address bus even
// when the instruction performs no memory access of its own. An increment or
// decrement of a 16-bit register that holds an address in the OAM range
// therefore corrupts the scanned row while the PPU scans OAM.
void test_oam_corruption_from_increment_decrement() {
    constexpr auto program = std::to_array<std::uint8_t>({
        0x11, 0x00, 0xFE, // LD DE,$FE00
        0x13,             // INC DE
        0x11, 0x00, 0xFE, // LD DE,$FE00
        0x18, 0xF7,       // JR $0100
    });
    emulator_t emulator;
    auto& bus = emulator.bus();
    fill_oam(emulator);
    bus.write(gb::io::lcdc, lcdc_bg_on);
    write_program(emulator, program);

    // The loop runs until the increment lands inside the OAM scan of a
    // scanline, which corrupts one row of the OAM.
    emulator.run_cycles(emulator_t::cycles_t{4} * dots_per_frame);
    bool corrupted = false;
    for (unsigned index = 0; index < gb::memory_map::oam_size; ++index) {
        if (bus.read_unrestricted(oam_address(index)) != oam_pattern(index)) {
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
    emulator.bus().write(gb::io::lcdc, 0x00);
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
    return emulator.frame().at((static_cast<std::size_t>(y) * ppu_t::width) + x);
}

// Address of tile `index` in the tile data that starts at `base`.
[[nodiscard]] constexpr std::uint16_t tile_address(const std::uint16_t base, const unsigned index) {
    return static_cast<std::uint16_t>(base + (index * gb::tiles::bytes));
}

// Writes an 8x8 tile whose rows all have the given bitplanes.
void solid_tile(emulator_t& emulator, const std::uint16_t address, const std::uint8_t low,
                const std::uint8_t high) {
    for (unsigned row = 0; row < gb::tiles::size_px; ++row) {
        const auto row_address =
            static_cast<std::uint16_t>(address + (row * gb::tiles::bytes_per_row));
        emulator.bus().write(row_address, low);
        emulator.bus().write(static_cast<std::uint16_t>(row_address + 1), high);
    }
}

// Sets every entry of the tile map at `map` to `tile`.
void fill_map(emulator_t& emulator, const std::uint16_t map, const std::uint8_t tile) {
    for (unsigned i = 0; i < map_tiles; ++i) {
        emulator.bus().write(static_cast<std::uint16_t>(map + i), tile);
    }
}

// Writes OAM entry `index` with raw OAM coordinates.
void set_object(emulator_t& emulator, const unsigned index, const std::uint8_t y,
                const std::uint8_t x, const std::uint8_t tile, const std::uint8_t flags) {
    auto& bus = emulator.bus();
    const auto base = oam_address(index * gb::oam_entry::size);
    bus.write(base, y);
    bus.write(static_cast<std::uint16_t>(base + gb::oam_entry::x), x);
    bus.write(static_cast<std::uint16_t>(base + gb::oam_entry::tile), tile);
    bus.write(static_cast<std::uint16_t>(base + gb::oam_entry::attributes), flags);
}

// An object at a screen position (top-left pixel).
struct object_spec {
    unsigned y;
    unsigned x;
    std::uint8_t tile;
    unsigned attributes;
};

// Writes `objects` to OAM entries 0, 1, ...
void place_objects(emulator_t& emulator, const std::span<const object_spec> objects) {
    unsigned index = 0;
    for (const object_spec& object : objects) {
        set_object(emulator, index, static_cast<std::uint8_t>(object.y + gb::oam_entry::y_offset),
                   static_cast<std::uint8_t>(object.x + gb::oam_entry::x_offset), object.tile,
                   static_cast<std::uint8_t>(object.attributes));
        ++index;
    }
}

void clear_oam(emulator_t& emulator) {
    for (unsigned index = 0; index < gb::memory_map::oam_size; ++index) {
        emulator.bus().write(oam_address(index), 0);
    }
}

// Mode 3 length of the measured line with objects at the given OAM X
// positions (all covering the measured line).
[[nodiscard]] unsigned mode3_length_with_objects(const std::vector<std::uint8_t>& xs,
                                                 const std::uint8_t scx) {
    constexpr auto object_y =
        static_cast<std::uint8_t>(gb::oam_entry::y_offset + measured_line - 2);
    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    for (unsigned i = 0; i < xs.size(); ++i) {
        set_object(emulator, i, object_y, xs.at(i), 0, 0);
    }
    emulator.bus().write(gb::io::scx, scx);
    emulator.bus().write(gb::io::lcdc, lcdc_bg_obj_on);
    advance_to(emulator, measured_line + 1, 0);
    return emulator.ppu().last_mode3_length();
}

// The object penalty algorithm of Pan Docs ("OBJ penalty algorithm"): per
// object 6 dots plus, for the first object in each background tile, the
// number of that tile's pixels right of the object's leftmost pixel minus 2.
// An object at X = 0 costs 11 dots. Objects are taken from left to right.
[[nodiscard]] unsigned pandocs_object_penalty(std::vector<std::uint8_t> xs, const std::uint8_t scx) {
    constexpr unsigned object_penalty = 6;
    constexpr unsigned first_x0_object_penalty = 11;
    // Objects at OAM X >= 168 are entirely right of the screen.
    constexpr unsigned hidden_x = ppu_t::width + gb::oam_entry::x_offset;
    constexpr int tile_px = static_cast<int>(gb::tiles::size_px);
    std::ranges::sort(xs);
    unsigned penalty = 0;
    std::vector<int> tiles;
    bool first_x0 = true;
    for (const unsigned x : xs) {
        if (x >= hidden_x) {
            continue;
        }
        if (x == 0 && first_x0) {
            // Mooneye intr_2_mode0_timing_sprites: only the first object at
            // X = 0 costs 11 dots; further ones cost the flat 6 dots.
            first_x0 = false;
            penalty += first_x0_object_penalty;
            tiles.push_back(-2);
            continue;
        }
        if (x == 0) {
            penalty += object_penalty;
            continue;
        }
        const int pixel = static_cast<int>(x) - static_cast<int>(gb::oam_entry::x_offset) +
                          static_cast<int>(scx % gb::tiles::size_px);
        const int tile = pixel >= 0 ? pixel / tile_px : -1;
        if (std::ranges::find(tiles, tile) == tiles.end()) {
            tiles.push_back(tile);
            const int right = tile_px - 1 - (((pixel % tile_px) + tile_px) % tile_px);
            penalty += static_cast<unsigned>(std::max(0, right - 2));
        }
        penalty += object_penalty;
    }
    return penalty;
}

void test_object_penalties_follow_pan_docs() {
    const std::vector<std::vector<std::uint8_t>> cases{
        {0},  {1},  {2},  {3},  {4},  {5},  {6},  {7},  {8},  {9},  {12},  {16}, {160},
        {164}, {167}, {168}, {0, 0}, {0, 0, 0}, {0, 8}, {4, 12}, {8, 16}, {4, 4, 4, 4, 4, 4, 4, 4, 4, 4},
        {0, 8, 16, 24, 32, 40, 48, 56, 64, 72}, {1, 9, 17, 25, 33, 41, 49, 57, 65, 73},
        {72, 64, 56, 48, 40, 32, 24, 16, 8, 0},
    };
    for (const auto& xs : cases) {
        for (const std::uint8_t scx : {std::uint8_t{0}, std::uint8_t{3}, std::uint8_t{7}}) {
            const unsigned length = mode3_length_with_objects(xs, scx);
            assert(length == 172u + (scx & 7u) + pandocs_object_penalty(xs, scx));
        }
    }
}

// Only ten objects are selected per line, in OAM order, regardless of X.
void test_ten_objects_per_line() {
    constexpr std::uint8_t object_x = 80;
    std::vector<std::uint8_t> xs(ppu_t::max_objects_per_line + 2, object_x);
    assert(mode3_length_with_objects(xs, 0) ==
           mode3_length_with_objects(
               std::vector<std::uint8_t>(ppu_t::max_objects_per_line, object_x), 0));
}

// The window costs 6 dots when it starts.
void test_window_penalty() {
    constexpr unsigned window_left = 80;
    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    auto& bus = emulator.bus();
    bus.write(gb::io::wy, 0);
    bus.write(gb::io::wx, window_left + gb::wx_offset);
    bus.write(gb::io::lcdc, gb::lcdc::lcd_enable | gb::lcdc::win_enable | gb::lcdc::bg_enable);
    advance_to(emulator, measured_line + 1, 0);
    assert(emulator.ppu().last_mode3_length() == 178);
}

// Interrupt request dots: mode 2 at the LY change on lines 1-143 and one dot
// later on line 0, mode 0 one dot after STAT reports mode 0, VBlank at dot 2
// of line 144.
[[nodiscard]] unsigned dot_of_next_request(emulator_t& emulator, const std::uint8_t mask) {
    auto& bus = emulator.bus();
    bus.write(gb::io::if_, 0);
    for (unsigned i = 0; i < dots_per_frame * 2; ++i) {
        emulator.run_cycles(1);
        if ((bus.read(gb::io::if_) & mask) != 0) {
            return emulator.ppu().dot();
        }
    }
    assert(false);
    return 0;
}

void test_interrupt_request_dots() {
    constexpr unsigned line = 20;
    constexpr unsigned mid_line_dot = 100;
    {
        emulator_t emulator;
        emulator.bus().write(gb::io::lcdc, lcdc_bg_on);
        emulator.bus().write(gb::io::stat, gb::stat::mode2_irq);
        advance_to(emulator, line, mid_line_dot);
        assert(dot_of_next_request(emulator, gb::irq::stat) == 0);
        assert(emulator.bus().read(gb::io::ly) == line + 1);
        advance_to(emulator, last_line, mid_line_dot);
        assert(dot_of_next_request(emulator, gb::irq::stat) == 1);
        assert(emulator.bus().read(gb::io::ly) == 0);
    }
    {
        emulator_t emulator;
        emulator.bus().write(gb::io::lcdc, lcdc_bg_on);
        emulator.bus().write(gb::io::stat, gb::stat::mode0_irq);
        advance_to(emulator, line, mid_line_dot);
        assert(dot_of_next_request(emulator, gb::irq::stat) == 254);
    }
    {
        emulator_t emulator;
        emulator.bus().write(gb::io::lcdc, lcdc_bg_on);
        advance_to(emulator, ppu_t::first_vblank_line - 1, mid_line_dot);
        assert(dot_of_next_request(emulator, gb::irq::vblank) == 2);
        assert(emulator.bus().read(gb::io::ly) == 144);
    }
}

// LY reads 153 only for the first dots of line 153; the LY=LYC comparator is
// briefly invalid when LY changes and compares 0 from line dot 9 of line 153.
void test_line_153_and_lyc_comparator() {
    constexpr unsigned late_dot = 200;
    constexpr unsigned lyc_zero_dot = 9;
    constexpr std::uint8_t lyc_line = 30;
    emulator_t emulator;
    auto& bus = emulator.bus();
    const auto lyc_flag = [&bus] { return (bus.read(gb::io::stat) & gb::stat::lyc_flag) != 0; };
    bus.write(gb::io::lcdc, lcdc_bg_on);
    advance_to(emulator, last_line, 0);
    assert(bus.read(gb::io::ly) == last_line);
    emulator.run_cycles(4);
    assert(bus.read(gb::io::ly) == 0);

    bus.write(gb::io::lyc, 0);
    advance_to(emulator, last_line - 1, late_dot);
    while (bus.read(gb::io::ly) != 0 || emulator.ppu().dot() < lyc_zero_dot - 1) {
        emulator.run_cycles(1);
    }
    assert(!lyc_flag()); // line 153, dot 8: nothing compared
    emulator.run_cycles(1);
    assert(lyc_flag()); // dot 9: LY=LYC=0

    bus.write(gb::io::lyc, lyc_line);
    advance_to(emulator, lyc_line, 0);
    assert(!lyc_flag()); // dot 0 of line 30: invalid
    emulator.run_cycles(1);
    assert(lyc_flag());
}

// Background rendering: palette, unsigned and signed tile addressing, maps.
void test_background_tiles_and_addressing() {
    constexpr std::uint16_t unsigned_base = gb::tiles::data_unsigned_base;
    emulator_t emulator;
    lcd_off(emulator);
    auto& bus = emulator.bus();
    // Tile 1 (unsigned): color 1; tile 1 (signed): color 2; tile 0x80 (both): color 3.
    solid_tile(emulator, tile_address(unsigned_base, 1), row_all_pixels, 0);
    solid_tile(emulator, tile_address(gb::tiles::data_signed_base, 1), 0, row_all_pixels);
    solid_tile(emulator, tile_address(unsigned_base, shared_tile), row_all_pixels, row_all_pixels);
    fill_map(emulator, gb::tiles::map0, 1);
    fill_map(emulator, gb::tiles::map1, shared_tile);
    bus.write(gb::io::bgp, palette_identity);
    bus.write(gb::io::lcdc, lcdc_bg_on); // $8000 addressing, map $9800
    run_frames(emulator, 2);
    assert(pixel(emulator, 0, 0) == 1 && pixel(emulator, 159, 143) == 1);

    lcd_off(emulator);
    // $8800 (signed) addressing, map $9800.
    bus.write(gb::io::lcdc, gb::lcdc::lcd_enable | gb::lcdc::bg_enable);
    run_frames(emulator, 2);
    assert(pixel(emulator, 50, 50) == 2);

    lcd_off(emulator);
    // Signed addressing, map $9C00 (tile 0x80 = $8800).
    bus.write(gb::io::lcdc, gb::lcdc::lcd_enable | gb::lcdc::bg_map | gb::lcdc::bg_enable);
    run_frames(emulator, 2);
    assert(pixel(emulator, 50, 50) == 3);

    lcd_off(emulator);
    bus.write(gb::io::bgp, palette_inverted);
    bus.write(gb::io::lcdc, lcdc_bg_on);
    run_frames(emulator, 2);
    assert(pixel(emulator, 7, 7) == 2);

    // LCDC.0 clear: background and window show color 0.
    lcd_off(emulator);
    bus.write(gb::io::bgp, palette_identity);
    bus.write(gb::io::lcdc, gb::lcdc::lcd_enable | gb::lcdc::tile_data);
    run_frames(emulator, 2);
    assert(pixel(emulator, 7, 7) == 0);
}

// SCX/SCY scrolling, including fine scroll.
void test_background_scrolling() {
    constexpr std::uint16_t unsigned_base = gb::tiles::data_unsigned_base;
    emulator_t emulator;
    lcd_off(emulator);
    auto& bus = emulator.bus();
    // Tile 1: only the leftmost column is set (color 3).
    solid_tile(emulator, tile_address(unsigned_base, 1), row_left_pixel, row_left_pixel);
    // Tile 2: rows 0-3 color 3, rows 4-7 color 0.
    const std::uint16_t tile2 = tile_address(unsigned_base, 2);
    for (unsigned row = 0; row < gb::tiles::size_px; ++row) {
        const std::uint8_t value = row < gb::tiles::size_px / 2 ? row_all_pixels : 0x00;
        const auto row_address =
            static_cast<std::uint16_t>(tile2 + (row * gb::tiles::bytes_per_row));
        bus.write(row_address, value);
        bus.write(static_cast<std::uint16_t>(row_address + 1), value);
    }
    fill_map(emulator, gb::tiles::map0, 1);
    fill_map(emulator, gb::tiles::map1, 2);
    bus.write(gb::io::bgp, palette_identity);
    bus.write(gb::io::scx, 3);
    bus.write(gb::io::lcdc, lcdc_bg_on);
    run_frames(emulator, 2);
    // With SCX = 3 the set column of each tile appears at x = 5, 13, ...
    assert(pixel(emulator, 5, 10) == 3 && pixel(emulator, 4, 10) == 0 && pixel(emulator, 13, 10) == 3);

    lcd_off(emulator);
    bus.write(gb::io::scx, 0);
    bus.write(gb::io::scy, 2);
    bus.write(gb::io::lcdc, lcdc_bg_on | gb::lcdc::bg_map); // map $9C00
    run_frames(emulator, 2);
    // SCY = 2: screen rows 0-1 show tile rows 2-3 (set), rows 2-5 show 4-7.
    assert(pixel(emulator, 0, 1) == 3 && pixel(emulator, 0, 2) == 0 && pixel(emulator, 0, 6) == 3);
}

// Objects: transparency, palettes, flips, 8x16 tiles, priority.
void test_object_rendering() {
    constexpr std::uint16_t unsigned_base = gb::tiles::data_unsigned_base;
    constexpr std::uint8_t split_tile = 1;
    constexpr std::uint8_t color3_tile = 2;
    constexpr std::uint8_t color1_tile = 3;
    constexpr std::uint8_t transparent_tile = 4;
    constexpr unsigned x_flip = gb::tile_attr::x_flip;
    constexpr unsigned y_flip = gb::tile_attr::y_flip;
    constexpr unsigned obp1 = gb::tile_attr::dmg_palette;
    constexpr unsigned behind_bg = gb::tile_attr::priority;

    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    auto& bus = emulator.bus();
    // Tile 1: left half color 1, right half color 2 (top row: color 3 at x0).
    constexpr auto top_row_high =
        static_cast<std::uint8_t>(static_cast<unsigned>(row_left_pixel) | row_right_half);
    const std::uint16_t split = tile_address(unsigned_base, split_tile);
    for (unsigned row = 0; row < gb::tiles::size_px; ++row) {
        const auto row_address =
            static_cast<std::uint16_t>(split + (row * gb::tiles::bytes_per_row));
        bus.write(row_address, row_left_half);
        bus.write(static_cast<std::uint16_t>(row_address + 1),
                  row == 0 ? top_row_high : row_right_half);
    }
    solid_tile(emulator, tile_address(unsigned_base, color3_tile), row_all_pixels, row_all_pixels);
    solid_tile(emulator, tile_address(unsigned_base, color1_tile), row_all_pixels, 0);
    solid_tile(emulator, tile_address(unsigned_base, transparent_tile), 0, 0);
    fill_map(emulator, gb::tiles::map0, 0); // background tile 0: color 0
    bus.write(gb::io::bgp, palette_identity);
    bus.write(gb::io::obp0, palette_identity);
    bus.write(gb::io::obp1, palette_inverted);

    constexpr auto scene = std::to_array<object_spec>({
        {10, 10, split_tile, 0},      // plain at (10,10)
        {30, 10, split_tile, x_flip}, // X flip
        {50, 10, split_tile, y_flip}, // Y flip
        {70, 10, color1_tile, obp1},  // OBP1: color 1 -> shade 2
        // Priority: lower X wins over OAM order; equal X: lower OAM index wins.
        {90, 14, color1_tile, 0},   // X=14, color 1
        {90, 10, color3_tile, 0},   // X=10, color 3 (wins at 14..17)
        {110, 10, color3_tile, 0},  // same X, index 6 wins
        {110, 10, color1_tile, 0},
        // A transparent object in front does not hide the one behind it.
        {130, 10, transparent_tile, 0},
        {130, 10, color3_tile, 0},
    });
    place_objects(emulator, scene);
    bus.write(gb::io::lcdc, lcdc_bg_obj_on);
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
    constexpr auto tall_objects = std::to_array<object_spec>({
        {20, 40, color1_tile, 0},      // tiles 2 (top) and 3 (bottom)
        {60, 40, color3_tile, y_flip}, // flipped: tile 3 on top
    });
    place_objects(emulator, tall_objects);
    bus.write(gb::io::lcdc, lcdc_bg_obj_on | gb::lcdc::obj_size);
    run_frames(emulator, 2);
    assert(pixel(emulator, 40, 20) == 3 && pixel(emulator, 40, 28) == 1);
    assert(pixel(emulator, 40, 60) == 1 && pixel(emulator, 40, 68) == 3);

    // OBJ-to-BG priority: behind non-zero background colors only.
    lcd_off(emulator);
    clear_oam(emulator);
    solid_tile(emulator, unsigned_base, row_all_pixels, 0); // background tile 0: color 1
    for (unsigned i = 0; i < gb::tiles::map_size; ++i) {
        // Row 0 of the map: color 0.
        bus.write(static_cast<std::uint16_t>(gb::tiles::map0 + i), transparent_tile);
    }
    constexpr auto behind_objects = std::to_array<object_spec>({
        {2, 2, color3_tile, behind_bg},  // over color 0 (map row 0)
        {20, 2, color3_tile, behind_bg}, // over color 1
    });
    place_objects(emulator, behind_objects);
    bus.write(gb::io::lcdc, lcdc_bg_obj_on);
    run_frames(emulator, 2);
    assert(pixel(emulator, 3, 3) == 3);
    assert(pixel(emulator, 3, 21) == 1);

    // LCDC.0 clear: objects are still drawn, and always in front.
    lcd_off(emulator);
    bus.write(gb::io::lcdc, gb::lcdc::lcd_enable | gb::lcdc::tile_data | gb::lcdc::obj_enable);
    run_frames(emulator, 2);
    assert(pixel(emulator, 3, 21) == 3 && pixel(emulator, 30, 30) == 0);

    // LCDC.1 clear hides objects.
    lcd_off(emulator);
    bus.write(gb::io::lcdc, lcdc_bg_on);
    run_frames(emulator, 2);
    assert(pixel(emulator, 3, 3) == 0);
}

// Window: position, map selection, and the internal line counter, which only
// advances on lines where the window was drawn.
void test_window_rendering_and_line_counter() {
    constexpr std::uint16_t unsigned_base = gb::tiles::data_unsigned_base;
    constexpr unsigned lcdc_window_on = lcdc_bg_on | gb::lcdc::win_map | gb::lcdc::win_enable;
    constexpr unsigned window_top = 16;
    constexpr unsigned window_left = 80;
    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    auto& bus = emulator.bus();
    // Window map ($9C00): row r of the map uses tile 1 + (r & 1).
    solid_tile(emulator, tile_address(unsigned_base, 1), row_all_pixels, 0); // color 1
    solid_tile(emulator, tile_address(unsigned_base, 2), row_all_pixels, row_all_pixels); // color 3
    fill_map(emulator, gb::tiles::map0, 0);
    for (unsigned i = 0; i < map_tiles; ++i) {
        const unsigned map_row = i / gb::tiles::map_size;
        bus.write(static_cast<std::uint16_t>(gb::tiles::map1 + i),
                  static_cast<std::uint8_t>(1u + (map_row & 1u)));
    }
    bus.write(gb::io::bgp, palette_identity);
    bus.write(gb::io::wy, window_top);
    bus.write(gb::io::wx, window_left + gb::wx_offset);
    bus.write(gb::io::lcdc, lcdc_window_on); // window map $9C00, window on
    run_frames(emulator, 2);
    // Window row 4 (map row 0).
    assert(pixel(emulator, window_left - 1, window_top + 4) == 0 &&
           pixel(emulator, window_left, window_top + 4) == 1);
    assert(pixel(emulator, window_left, window_top - 1) == 0);                   // above WY
    assert(pixel(emulator, window_left, window_top + gb::tiles::size_px) == 3); // map row 1

    // Hiding the window with WX >= 167 for 8 lines does not advance the
    // window line counter: the window continues with map row 1 afterwards.
    constexpr unsigned hidden_first_line = 8;
    constexpr unsigned hidden_end_line = hidden_first_line + gb::tiles::size_px;
    constexpr unsigned after_mode3_dot = 300;
    constexpr std::uint8_t wx_off_screen = 200;
    lcd_off(emulator);
    bus.write(gb::io::wy, 0);
    bus.write(gb::io::wx, gb::wx_offset);
    bus.write(gb::io::lcdc, lcdc_window_on);
    // Hide the window on lines 8-15 by setting WX during those lines.
    run_frames(emulator, 1);
    for (unsigned frame = 0; frame < 2; ++frame) {
        advance_to(emulator, hidden_first_line, after_mode3_dot);
        bus.write(gb::io::wx, wx_off_screen);
        advance_to(emulator, hidden_end_line, 4);
        bus.write(gb::io::wx, gb::wx_offset);
        emulator.ppu_frame_consumed();
        while (!emulator.ppu().frame_ready()) {
            emulator.run_cycles(1);
        }
    }
    assert(pixel(emulator, 0, 0) == 1);                 // window row 0
    assert(pixel(emulator, 0, hidden_first_line + 2) == 0); // hidden: background
    assert(pixel(emulator, 0, hidden_end_line) == 3);   // window row 8 -> map row 1
}

// A palette write during mode 3 changes the pixels from a fixed position on,
// with one pixel showing old | new (DMG access conflict).
void test_palette_write_during_mode3() {
    constexpr unsigned line = 50;
    constexpr unsigned write_dot = 120;
    constexpr std::uint8_t old_palette = 0x01; // color 0 -> shade 1
    constexpr std::uint8_t new_palette = 0x02; // shade 2; old | new = shade 3
    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    auto& bus = emulator.bus();
    fill_map(emulator, gb::tiles::map0, 0); // color 0 everywhere
    solid_tile(emulator, gb::tiles::data_unsigned_base, 0, 0);
    bus.write(gb::io::bgp, old_palette);
    bus.write(gb::io::lcdc, lcdc_bg_on);
    run_frames(emulator, 1);
    for (unsigned frame = 0; frame < 2; ++frame) {
        advance_to(emulator, line, 0);
        bus.write(gb::io::bgp, old_palette);
        // Line dot 120 is a CPU access point; the write lands after it.
        advance_to(emulator, line, write_dot);
        bus.write(gb::io::bgp, new_palette);
        emulator.ppu_frame_consumed();
        while (!emulator.ppu().frame_ready()) {
            emulator.run_cycles(1);
        }
    }
    // Pixel x is emitted at line dot 96 + x (pipeline frame); the write is
    // seen from line dot 121, so pixel 25 shows old | new.
    assert(pixel(emulator, 24, line) == 1);
    assert(pixel(emulator, 25, line) == 3);
    assert(pixel(emulator, 26, line) == 2);
}

// The LCD shows a blank screen while it is off and during the first frame
// after it is switched on.
void test_lcd_off_and_first_frame_blank() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    lcd_off(emulator);
    solid_tile(emulator, gb::tiles::data_unsigned_base, row_all_pixels, row_all_pixels);
    fill_map(emulator, gb::tiles::map0, 0);
    bus.write(gb::io::bgp, palette_identity);
    assert(pixel(emulator, 10, 10) == 0);
    assert(stat_mode(emulator) == 0 && bus.read(gb::io::ly) == 0);
    bus.write(gb::io::lcdc, lcdc_bg_on);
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
    constexpr std::uint8_t object_x = 80;
    constexpr unsigned dma_line = 50;
    constexpr unsigned dma_start_dot = 400;
    constexpr std::uint16_t dma_source = gb::memory_map::wram_start;
    constexpr auto dma_source_page =
        static_cast<std::uint8_t>(static_cast<unsigned>(dma_source) >> 8U);
    emulator_t emulator;
    lcd_off(emulator);
    clear_oam(emulator);
    auto& bus = emulator.bus();
    set_object(emulator, 0, gb::oam_entry::y_offset + measured_line, object_x, 0, 0);
    bus.write(gb::io::lcdc, lcdc_bg_obj_on);
    advance_to(emulator, measured_line + 1, 0);
    assert(emulator.ppu().last_mode3_length() > 172);
    // Start a DMA (from WRAM, which holds the same object) just before line
    // 50; it runs for 640 dots and covers the OAM scan of line 50.
    for (unsigned i = 0; i < gb::memory_map::oam_size; ++i) {
        bus.write(static_cast<std::uint16_t>(dma_source + i),
                  bus.read_unrestricted(oam_address(i)));
    }
    advance_to(emulator, dma_line - 1, dma_start_dot);
    bus.write(gb::io::dma, dma_source_page);
    advance_to(emulator, dma_line + 1, 0);
    assert(emulator.ppu().last_mode3_length() == 172);
}
} // namespace

int run() {
    gb::emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(gb::io::lcdc, lcdc_bg_on);
    bus.write(gb::io::bgp, palette_identity);
    for (unsigned tile = 0; tile < gb::tiles::bytes; ++tile) {
        bus.write(static_cast<std::uint16_t>(gb::memory_map::vram_start + tile), row_all_pixels);
        bus.write(static_cast<std::uint16_t>(gb::memory_map::vram_start + tile + 1), 0x00);
    }
    emulator.run_cycles(dots_per_frame);
    assert(bus.read(gb::io::ly) < 154);
    assert((static_cast<unsigned>(bus.read(gb::io::if_)) & gb::irq::vblank) != 0);
    assert(emulator.frame().size() == std::size_t{160} * 144);
    assert(emulator.cpu().cycles() == dots_per_frame / t_cycles_per_m_cycle);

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
} // namespace ppu

namespace cgb {
// CGB unit tests: hardware model selection, VRAM/WRAM banking, palette RAM,
// VRAM DMA, the speed switch, CGB rendering rules and DMG compatibility mode.
//
// Each test builds a minimal 32 KiB ROM-only cartridge whose header CGB flag
// ($0143) selects CGB mode ($C0/$80) or DMG compatibility mode ($00). The
// program at $0100 is a tight `JR -2` loop (or a short routine) so that the
// CPU never touches the bus state under test.
namespace {
using gb::emulator_t;
using gb::memory_bus_t;
using gb::ppu_t;
using u8 = std::uint8_t;
using u16 = std::uint16_t;
namespace io = gb::io;
namespace hdr = gb::cart_header;
namespace mm = gb::memory_map;
namespace tiles = gb::tiles;
namespace tile_attr = gb::tile_attr;
namespace cgb_palette = gb::cgb_palette;

using gb::bits_per_byte;
using gb::high_byte;
using gb::low_byte;
constexpr u8 all_bits = std::numeric_limits<u8>::max();
constexpr u8 open_bus = mm::open_bus;

// JR -2: a tight loop at the entry point.
constexpr std::array<u8, 2> jr_self_loop{0x18, 0xFE};

// "TETRIS" by Nintendo: the boot ROM's title checksum is $DB.
constexpr std::string_view tetris = "TETRIS";
constexpr u8 tetris_checksum = 0xDB;

// Register values the boot ROM leaves (Pan Docs, "Power Up Sequence").
constexpr u8 boot_a_cgb = 0x11; // A identifies CGB hardware
constexpr u8 boot_a_dmg = 0x01;
constexpr u8 boot_d_cgb = 0xFF;
constexpr u8 boot_e_cgb = 0x56;
constexpr u8 boot_e_compat = 0x08;
constexpr u8 boot_l_compat = 0x7C;

// Register read-back after the CGB boot ROM. Unused bits read as 1.
constexpr u8 key1_normal_speed = 0x7E; // bits 1-6 unused, not armed
constexpr u8 vbk_unused = 0xFE;        // bits 1-7 unused
constexpr u8 svbk_unused = 0xF8;       // bits 3-7 unused
constexpr u8 cps_unused = 0x40;        // BCPS/OCPS bit 6 unused
constexpr u8 opri_by_oam_index = 0xFE; // bits 1-7 unused, bit 0 = 0
constexpr u8 rp_post_boot = 0x3E;
// SC keeps its power-on value 0: bit 1 (clock speed) reads 0 in CGB mode and
// is forced to 1 in compatibility mode (Mooneye boot_hwio-C: $7E).
constexpr u8 sc_post_boot_cgb = 0x7C;
constexpr u8 sc_post_boot_compat = 0x7E;
constexpr unsigned hdma5_idle = gb::hdma5::hblank_mode | gb::hdma5::length_mask;
// FF72: an undocumented CGB-only register (Pan Docs, "Undocumented registers").
constexpr u16 undocumented_ff72 = 0xFF72;

// The CGB has eight WRAM banks.
constexpr unsigned cgb_wram_banks = 8;

// The default palettes of DMG compatibility mode (combination 0).
constexpr std::array<u16, 4> default_bg_palette{0x7FFF, 0x1BEF, 0x6180, 0x0000};
constexpr std::array<u16, 4> default_obj_palette{0x7FFF, 0x421F, 0x1CF2, 0x0000};

// DMG palettes (BGP/OBP0/OBP1): two bits per colour, colour 0 in bits 0-1.
constexpr u8 dmg_palette_identity = 0xE4;
constexpr u8 dmg_palette_reversed = 0x1B;

constexpr unsigned lcdc_bg = gb::lcdc::lcd_enable | gb::lcdc::tile_data | gb::lcdc::bg_enable;
constexpr unsigned lcdc_bg_and_objects = lcdc_bg | gb::lcdc::obj_enable;
constexpr unsigned lcdc_objects_without_bg_bit = lcdc_bg_and_objects & ~gb::lcdc::bg_enable;

constexpr unsigned frame_dots = gb::timing::dots_per_frame;

// Each VRAM DMA source byte i is i ^ 0x5A.
constexpr unsigned dma_pattern_key = 0x5A;
constexpr u8 dma_pattern(const unsigned i) {
    return static_cast<u8>(i ^ dma_pattern_key);
}


// A tile's address in the unsigned tile data area, and the screen X of a tile
// map column.
constexpr u16 tile_address(const unsigned tile) {
    return static_cast<u16>(tiles::data_unsigned_base + (tile * tiles::bytes));
}
constexpr unsigned tile_x(const unsigned column) {
    return column * tiles::size_px;
}

// A bitplane byte whose leftmost pixel is set, and one with every pixel set.
constexpr u8 leftmost_pixel = 0x80;
constexpr u8 solid_plane = all_bits;

std::vector<u8> make_rom(const u8 cgb_flag, const std::span<const u8> program = jr_self_loop,
                         const std::string_view title = "CGBTEST", const u8 old_licensee = 0x00) {
    std::vector<u8> rom(mm::rom_end, 0x00); // 32 KiB, no banking
    std::ranges::copy(program, rom.begin() + hdr::entry_point);
    // The CGB flag is the last title byte, so a CGB title has 15 characters.
    constexpr std::size_t max_title = hdr::cgb_flag - hdr::title;
    for (std::size_t i = 0; i < title.size() && i < max_title; ++i) {
        rom.at(hdr::title + i) = static_cast<u8>(title.at(i));
    }
    rom.at(hdr::cgb_flag) = cgb_flag;
    rom.at(hdr::cartridge_type) = gb::cart_type::rom_only;
    rom.at(hdr::rom_size) = gb::cart_rom_size::kib_32;
    rom.at(hdr::ram_size) = gb::cart_ram_size::none;
    rom.at(hdr::old_licensee) = old_licensee;
    u8 checksum = 0;
    for (std::size_t a = hdr::checksum_start; a < hdr::header_checksum; ++a) {
        checksum = static_cast<u8>(checksum - rom.at(a) - 1);
    }
    rom.at(hdr::header_checksum) = checksum;
    return rom;
}

std::unique_ptr<emulator_t> make_emulator(const u8 cgb_flag,
                                          const emulator_t::model_preference model = emulator_t::model_preference::cgb,
                                          const std::span<const u8> program = jr_self_loop,
                                          const std::string_view title = "CGBTEST", const u8 licensee = 0x00) {
    auto emulator = std::make_unique<emulator_t>();
    emulator->set_model_preference(model);
    emulator->bus().insert_cartridge(gb::cartridge_t::from_bytes(make_rom(cgb_flag, program, title, licensee)));
    emulator->reset(); // NOLINT(readability-ambiguous-smartptr-reset-call): emulator_t::reset, not unique_ptr::reset
    return emulator;
}

void lcd_off(emulator_t& emulator) {
    emulator.bus().write(io::lcdc, 0x00);
    emulator.run_cycles(4);
}

void run_frames(emulator_t& emulator, const unsigned frames) {
    for (unsigned seen = 0; seen < frames;) {
        emulator.run_cycles(1);
        if (emulator.ppu().frame_ready()) {
            emulator.ppu_frame_consumed();
            ++seen;
        }
    }
}

// Runs until STAT reports `mode` on a visible line.
void run_until_mode(emulator_t& emulator, const unsigned mode) {
    for (unsigned guard = 0; guard < frame_dots * 2u; ++guard) {
        auto& bus = emulator.bus();
        if ((bus.read(io::stat) & gb::stat::mode_mask) == mode && bus.read(io::ly) < ppu_t::first_vblank_line) {
            return;
        }
        emulator.run_cycles(1);
    }
    assert(false && "mode not reached");
}

void write_cram(emulator_t& emulator, const bool object, const unsigned palette, const unsigned color,
                const u16 value) {
    auto& bus = emulator.bus();
    const u16 index_reg = object ? io::ocps : io::bcps;
    const unsigned index = (palette * cgb_palette::bytes) + (color * cgb_palette::bytes_per_color);
    bus.write(index_reg, static_cast<u8>(index));
    bus.write(static_cast<u16>(index_reg + 1), low_byte(value));
    bus.write(index_reg, static_cast<u8>(index + 1u));
    bus.write(static_cast<u16>(index_reg + 1), high_byte(value));
}

u16 pixel(const emulator_t& emulator, const unsigned x, const unsigned y) {
    return emulator.ppu().color_frame().at((static_cast<std::size_t>(y) * ppu_t::width) + x);
}

// A distinct RGB555 value per (palette, colour) pair: the palette in blue,
// the colour in green and BG/object in red.
constexpr unsigned rgb555_blue_shift = 10;
constexpr unsigned rgb555_green_shift = 5;
constexpr unsigned object_red = 0x10;
constexpr unsigned bg_red = 0x01;
constexpr u16 color_of(const unsigned palette, const unsigned color, const bool object = false) {
    return static_cast<u16>(((palette & (cgb_palette::count - 1u)) << rgb555_blue_shift) |
                            ((color & (cgb_palette::colors - 1u)) << rgb555_green_shift) |
                            (object ? object_red : bg_red));
}

// --------------------------------------------------------------------------
// Model selection and post-boot state
// --------------------------------------------------------------------------
void test_model_selection_and_cpu_registers() {
    auto cgb = make_emulator(hdr::cgb_flag_only, emulator_t::model_preference::automatic);
    assert(cgb->model() == gb::hardware_model::cgb);
    assert(cgb->bus().cgb_mode());
    assert(cgb->cpu().snapshot().a == boot_a_cgb);
    assert(cgb->cpu().snapshot().d == boot_d_cgb && cgb->cpu().snapshot().e == boot_e_cgb);

    auto dual = make_emulator(hdr::cgb_flag_compatible, emulator_t::model_preference::automatic);
    assert(dual->model() == gb::hardware_model::cgb && dual->bus().cgb_mode());

    auto dmg = make_emulator(0x00, emulator_t::model_preference::automatic);
    assert(dmg->model() == gb::hardware_model::dmg);
    assert(dmg->cpu().snapshot().a == boot_a_dmg);

    // A DMG cartridge on a CGB runs in compatibility mode. B holds the title
    // checksum for Nintendo-licensed games ("TETRIS": $DB) and 0 otherwise.
    auto compat = make_emulator(0x00, emulator_t::model_preference::cgb, jr_self_loop, tetris,
                                hdr::old_licensee_nintendo);
    assert(compat->model() == gb::hardware_model::cgb && !compat->bus().cgb_mode());
    assert(compat->cpu().snapshot().a == boot_a_cgb && compat->cpu().snapshot().b == tetris_checksum);
    assert(compat->cpu().snapshot().e == boot_e_compat && compat->cpu().snapshot().l == boot_l_compat);
    auto other =
        make_emulator(0x00, emulator_t::model_preference::cgb, jr_self_loop, tetris, hdr::old_licensee_use_new);
    assert(other->cpu().snapshot().b == 0x00);

    // Header values with bit 2 or 3 set select compatibility mode (KEY0).
    auto pgb = make_emulator(hdr::cgb_flag_compatible | memory_bus_t::key0_dmg_compat);
    assert(!pgb->bus().cgb_mode());
}

void test_post_boot_register_readback() {
    auto cgb = make_emulator(hdr::cgb_flag_only);
    auto& bus = cgb->bus();
    assert(bus.read(io::key1) == key1_normal_speed); // KEY1: normal speed, not armed
    assert(bus.read(io::vbk) == vbk_unused);         // VBK bank 0
    assert(bus.read(io::hdma5) == hdma5_idle);       // no VRAM DMA
    assert(bus.read(io::rp) == rp_post_boot);
    assert(bus.read(io::bcps) == (cgb_palette::auto_increment | cps_unused)); // BCPS: auto-increment, index 0
    // One byte written through OCPD with auto-increment.
    assert(bus.read(io::ocps) == (cgb_palette::auto_increment | cps_unused | 1u));
    assert(bus.read(io::opri) == opri_by_oam_index); // OPRI: OAM-index priority
    assert(bus.read(io::svbk) == svbk_unused);       // SVBK as written by the boot ROM
    assert(bus.read(io::sc) == sc_post_boot_cgb);
    assert(bus.read(io::key0) == open_bus); // KEY0 is not readable
    assert(bus.read(io::bank) == open_bus);
    // All BG colours are white after the boot ROM's fade.
    for (unsigned p = 0; p < cgb_palette::count; ++p) {
        for (unsigned c = 0; c < cgb_palette::colors; ++c) {
            assert(bus.cram_color(false, p, c) == ppu_t::cgb_white);
        }
    }

    auto compat = make_emulator(0x00);
    auto& cbus = compat->bus();
    assert(cbus.read(io::key1) == open_bus && cbus.read(io::svbk) == open_bus && cbus.read(io::hdma5) == open_bus);
    assert(cbus.read(io::vbk) == vbk_unused);               // VBK stays readable
    assert(cbus.read(io::opri) == (opri_by_oam_index | 1u)); // OPRI = 1: X-coordinate priority
    // The boot ROM wrote one BG palette and two object palettes.
    assert(cbus.read(io::bcps) == (cgb_palette::auto_increment | cps_unused | (1u * cgb_palette::bytes)) &&
           cbus.read(io::ocps) == (cgb_palette::auto_increment | cps_unused | (2u * cgb_palette::bytes)));
    assert(cbus.read(io::bcpd) == open_bus); // palette data inaccessible
    assert(cbus.read(io::sc) == sc_post_boot_compat);

    auto dmg = make_emulator(0x00, emulator_t::model_preference::dmg);
    for (const u16 reg : {io::key1, io::vbk, io::hdma5, io::bcps, io::bcpd, io::opri, io::svbk, undocumented_ff72}) {
        assert(dmg->bus().read(reg) == open_bus);
    }
}

// --------------------------------------------------------------------------
// Banking
// --------------------------------------------------------------------------
void test_vram_banking() {
    auto emulator = make_emulator(hdr::cgb_flag_only);
    lcd_off(*emulator);
    auto& bus = emulator->bus();
    constexpr u8 bank0_tile_byte = 0x11;
    constexpr u8 bank0_map_byte = 0x22;
    constexpr u8 bank1_tile_byte = 0x33;
    constexpr u8 bank1_map_byte = 0x44;
    constexpr u16 map_offset = tiles::map0 - mm::vram_start;
    bus.write(mm::vram_start, bank0_tile_byte);
    bus.write(tiles::map0, bank0_map_byte);
    bus.write(io::vbk, all_bits); // only bit 0 matters
    assert(bus.read(io::vbk) == (vbk_unused | 1u));
    assert(bus.read(mm::vram_start) == 0x00);
    bus.write(mm::vram_start, bank1_tile_byte);
    bus.write(tiles::map0, bank1_map_byte);
    assert(bus.vram_byte(0, 0x0000) == bank0_tile_byte && bus.vram_byte(1, 0x0000) == bank1_tile_byte);
    assert(bus.vram_byte(0, map_offset) == bank0_map_byte && bus.vram_byte(1, map_offset) == bank1_map_byte);
    bus.write(io::vbk, 0x00);
    assert(bus.read(mm::vram_start) == bank0_tile_byte && bus.read(io::vbk) == vbk_unused);

    // VBK cannot be changed in compatibility mode.
    auto compat = make_emulator(0x00);
    compat->bus().write(io::vbk, 0x01);
    assert(compat->bus().read(io::vbk) == vbk_unused);
}

void test_wram_banking() {
    auto emulator = make_emulator(hdr::cgb_flag_only);
    auto& bus = emulator->bus();
    // Bank n holds bank_marker + n at its first byte.
    constexpr unsigned bank_marker = 0xA0;
    constexpr u8 bank0_marker = 0x5A;
    // The echo of the first byte of the switchable bank.
    constexpr u16 echo_of_bankn = mm::echo_start + mm::wram_bank_size;
    for (unsigned bank = 1; bank < cgb_wram_banks; ++bank) {
        bus.write(io::svbk, static_cast<u8>(bank));
        bus.write(mm::wram_bankn_start, static_cast<u8>(bank_marker + bank));
    }
    bus.write(mm::wram_start, bank0_marker);
    for (unsigned bank = 1; bank < cgb_wram_banks; ++bank) {
        bus.write(io::svbk, static_cast<u8>(bank));
        assert(bus.read(mm::wram_bankn_start) == bank_marker + bank);
        assert(bus.read(echo_of_bankn) == bank_marker + bank); // echo of the selected bank
        assert(bus.read(io::svbk) == (svbk_unused | bank));
    }
    bus.write(io::svbk, 0x00); // bank 0 selects bank 1
    assert(bus.read(mm::wram_bankn_start) == bank_marker + 1u && bus.read(io::svbk) == svbk_unused);
    assert(bus.read(mm::echo_start) == bank0_marker); // echo of bank 0

    auto compat = make_emulator(0x00);
    compat->bus().write(io::svbk, 0x03);
    assert(compat->bus().wram_bank() == 1);
}

// --------------------------------------------------------------------------
// Palette RAM
// --------------------------------------------------------------------------
void test_palette_ram_auto_increment() {
    auto emulator = make_emulator(hdr::cgb_flag_only);
    auto& bus = emulator->bus();
    constexpr unsigned index62 = cgb_palette::index_mask - 1u;
    constexpr u8 byte62 = 0x12;
    constexpr u8 byte63 = 0x34;
    constexpr u8 byte0 = 0x56;
    constexpr u8 overwrite = 0x99;
    bus.write(io::bcps, cgb_palette::auto_increment | index62);
    bus.write(io::bcpd, byte62); // index 62
    bus.write(io::bcpd, byte63); // index 63
    bus.write(io::bcpd, byte0);  // wraps to index 0
    assert(bus.read(io::bcps) == (cgb_palette::auto_increment | cps_unused | 1u));
    bus.write(io::bcps, index62); // no auto-increment
    assert(bus.read(io::bcpd) == byte62);
    assert(bus.read(io::bcpd) == byte62); // reads never increment
    bus.write(io::bcpd, overwrite);
    assert(bus.read(io::bcps) == (cps_unused | index62));
    assert(bus.cram_color(false, cgb_palette::count - 1u, cgb_palette::colors - 1u) ==
           ((static_cast<unsigned>(byte63) << bits_per_byte) | overwrite));
    assert(low_byte(bus.cram_color(false, 0, 0)) == byte0);
    // Object palette RAM is separate.
    bus.write(io::ocps, cgb_palette::auto_increment);
    bus.write(io::ocpd, all_bits);
    bus.write(io::ocpd, all_bits);
    assert(bus.cram_color(true, 0, 0) == ppu_t::cgb_white); // bit 15 is ignored
    assert(bus.read(io::ocps) == (cgb_palette::auto_increment | cps_unused | 2u));
}

void test_palette_ram_blocked_in_mode_3() {
    auto emulator = make_emulator(hdr::cgb_flag_only);
    auto& bus = emulator->bus();
    constexpr u8 written_before = 0xAB;
    constexpr u8 blocked_write = 0xCD;
    constexpr emulator_t::cycles_t into_mode3 = 8;
    bus.write(io::bcps, cgb_palette::auto_increment);
    bus.write(io::bcpd, written_before);
    run_until_mode(*emulator, gb::ppu_mode::drawing);
    emulator->run_cycles(into_mode3);
    assert((bus.read(io::stat) & gb::stat::mode_mask) == gb::ppu_mode::drawing);
    bus.write(io::bcps, cgb_palette::auto_increment);
    assert(bus.read(io::bcpd) == open_bus); // blocked read
    bus.write(io::bcpd, blocked_write);     // blocked write ...
    // ... still increments the index
    assert(bus.read(io::bcps) == (cgb_palette::auto_increment | cps_unused | 1u));
    run_until_mode(*emulator, gb::ppu_mode::hblank);
    bus.write(io::bcps, 0x00);
    assert(bus.read(io::bcpd) == written_before);
}

// --------------------------------------------------------------------------
// VRAM DMA
// --------------------------------------------------------------------------
constexpr unsigned dma_block = gb::hdma5::block_size;
// The source data filled by the tests: four blocks.
constexpr unsigned dma_source_length = 4 * dma_block;

void fill_wram_pattern(emulator_t& emulator, const u16 base, const unsigned length) {
    for (unsigned i = 0; i < length; ++i) {
        emulator.bus().write(static_cast<u16>(base + i), dma_pattern(i));
    }
}

void set_hdma(emulator_t& emulator, const u16 source, const u16 dest) {
    auto& bus = emulator.bus();
    bus.write(io::hdma1, high_byte(source));
    bus.write(io::hdma2, low_byte(source));
    bus.write(io::hdma3, high_byte(dest));
    bus.write(io::hdma4, low_byte(dest));
}

// Runs until a requested VRAM DMA starts. The test program is JR -2 (an
// opcode fetch every 3 M-cycles), so that takes at most 12 dots.
void wait_for_dma_start(emulator_t& emulator) {
    constexpr unsigned max_dots = 3 * gb::timing::t_cycles_per_m_cycle;
    for (unsigned dots = 0; !emulator.bus().cpu_stalled(); ++dots) {
        assert(dots <= max_dots);
        emulator.run_cycles(1);
    }
}

// Enough dots for an HBlank DMA block to complete within the HBlank.
constexpr emulator_t::cycles_t hblank_block_dots = 60;

void test_general_purpose_dma() {
    auto emulator = make_emulator(hdr::cgb_flag_only);
    lcd_off(*emulator);
    auto& bus = emulator->bus();
    // The low four address bits are ignored: the transfer copies from 0xC100
    // to 0x8200.
    constexpr u16 source = 0xC10F;
    constexpr u16 dest = 0x8207;
    constexpr u16 source_start = source & ~(dma_block - 1u);
    constexpr u16 dest_offset = (dest & ~(dma_block - 1u)) - mm::vram_start;
    fill_wram_pattern(*emulator, source_start, dma_source_length);
    bus.write(io::vbk, 1);
    set_hdma(*emulator, source, dest);
    constexpr unsigned blocks = 2;
    constexpr unsigned length = blocks * dma_block;
    bus.write(io::hdma5, blocks - 1u); // 2 blocks, general purpose
    // The transfer runs at the CPU's next opcode fetch, not on the write
    // (SameBoy GB_cpu_run; Mealybug hdma_timing-C).
    assert(!bus.cpu_stalled());
    assert((bus.read(io::hdma5) & gb::hdma5::hblank_mode) == 0);
    wait_for_dma_start(*emulator);
    unsigned dots = 0;
    while (bus.cpu_stalled()) {
        emulator->run_cycles(1);
        ++dots;
    }
    // 4 dots of set-up plus 2 dots per byte at normal speed.
    assert(dots == 4u + (length * 2u));
    assert(bus.read(io::hdma5) == hdma5_idle);
    for (unsigned i = 0; i < length; ++i) {
        assert(bus.vram_byte(1, static_cast<u16>(dest_offset + i)) == dma_pattern(i));
        assert(bus.vram_byte(0, static_cast<u16>(dest_offset + i)) == 0x00);
    }
    assert(bus.vram_byte(1, dest_offset + length) == 0x00);

    // The internal addresses continue after a transfer.
    bus.write(io::hdma5, 0x00);
    wait_for_dma_start(*emulator);
    while (bus.cpu_stalled()) {
        emulator->run_cycles(1);
    }
    for (unsigned i = 0; i < dma_block; ++i) {
        assert(bus.vram_byte(1, static_cast<u16>(dest_offset + length + i)) == dma_pattern(length + i));
    }
}

void test_hblank_dma() {
    auto emulator = make_emulator(hdr::cgb_flag_only);
    auto& bus = emulator->bus();
    fill_wram_pattern(*emulator, mm::wram_start, dma_source_length);
    set_hdma(*emulator, mm::wram_start, mm::vram_start);
    run_until_mode(*emulator, gb::ppu_mode::oam_scan);
    constexpr unsigned blocks = 3;
    bus.write(io::hdma5, gb::hdma5::hblank_mode | (blocks - 1u)); // 3 blocks, one per HBlank
    assert(bus.read(io::hdma5) == blocks - 1u);
    for (unsigned block = 0; block < blocks; ++block) {
        run_until_mode(*emulator, gb::ppu_mode::hblank);
        // The block completes within the HBlank.
        emulator->run_cycles(hblank_block_dots);
        assert(!bus.cpu_stalled());
        const bool last = block == blocks - 1u;
        const unsigned expected_remaining = last ? hdma5_idle : (blocks - 2u - block);
        assert(bus.read(io::hdma5) == expected_remaining);
        for (unsigned i = 0; i < dma_block; ++i) {
            const u16 offset = static_cast<u16>((block * dma_block) + i);
            assert(bus.vram_byte(0, offset) == dma_pattern(offset));
        }
        assert(last || bus.vram_byte(0, static_cast<u16>((block + 1) * dma_block)) == 0x00);
        run_until_mode(*emulator, gb::ppu_mode::oam_scan);
    }

    // Writing bit 7 = 0 stops an HBlank DMA; FF55 then reads bit 7 set with
    // the remaining length.
    constexpr u16 stop_dest = 0x9000;
    constexpr u16 stop_dest_offset = stop_dest - mm::vram_start;
    constexpr unsigned stop_blocks = 6;
    set_hdma(*emulator, mm::wram_start, stop_dest);
    bus.write(io::hdma5, gb::hdma5::hblank_mode | (stop_blocks - 1u));
    run_until_mode(*emulator, gb::ppu_mode::hblank);
    emulator->run_cycles(hblank_block_dots);
    run_until_mode(*emulator, gb::ppu_mode::oam_scan);
    assert(bus.read(io::hdma5) == stop_blocks - 2u);
    bus.write(io::hdma5, 0x00);
    assert(bus.read(io::hdma5) == (gb::hdma5::hblank_mode | (stop_blocks - 2u)));
    run_until_mode(*emulator, gb::ppu_mode::hblank);
    emulator->run_cycles(hblank_block_dots);
    assert(bus.vram_byte(0, stop_dest_offset + dma_block) == 0x00);
}

void test_hblank_dma_with_lcd_off_copies_one_block() {
    auto emulator = make_emulator(hdr::cgb_flag_only);
    lcd_off(*emulator);
    auto& bus = emulator->bus();
    constexpr u16 dest = 0x8800;
    constexpr u16 dest_offset = dest - mm::vram_start;
    constexpr unsigned blocks = 4;
    constexpr emulator_t::cycles_t wait = 200;
    fill_wram_pattern(*emulator, mm::wram_start, dma_source_length);
    set_hdma(*emulator, mm::wram_start, dest);
    bus.write(io::hdma5, gb::hdma5::hblank_mode | (blocks - 1u));
    emulator->run_cycles(wait);
    assert(bus.vram_byte(0, dest_offset) == dma_pattern(0) &&
           bus.vram_byte(0, dest_offset + dma_block - 1u) == dma_pattern(dma_block - 1u));
    assert(bus.vram_byte(0, dest_offset + dma_block) == 0x00);
    assert(bus.read(io::hdma5) == blocks - 2u);
}

// --------------------------------------------------------------------------
// Speed switch
// --------------------------------------------------------------------------
void test_speed_switch() {
    // LD A,$01; LDH (KEY1),A; STOP; JR -2
    constexpr std::array<u8, 8> switch_program{0x3E, 0x01, 0xE0, 0x4D, 0x10, 0x00, 0x18, 0xFE};
    // STOP; JR -2
    constexpr std::array<u8, 4> stop_program{0x10, 0x00, 0x18, 0xFE};
    // Enough for either program to reach STOP.
    constexpr emulator_t::cycles_t program_cycles = 64;
    // The CPU pauses for speed_switch_pause M-cycles after the switch.
    constexpr auto pause_cycles =
        emulator_t::cycles_t{memory_bus_t::speed_switch_pause} * gb::timing::t_cycles_per_m_cycle;
    // DIV counts once per 256 dots at normal speed.
    constexpr emulator_t::cycles_t div_period = 256;

    auto emulator = make_emulator(hdr::cgb_flag_only, emulator_t::model_preference::cgb, switch_program);
    auto& bus = emulator->bus();
    emulator->run_cycles(program_cycles);
    assert(bus.double_speed());
    assert(bus.read(io::key1) == (key1_normal_speed | gb::key1::double_speed));
    assert(bus.cpu_stalled()); // paused after the switch
    emulator->run_cycles(pause_cycles);
    assert(!bus.cpu_stalled());
    // DIV counts twice as fast relative to the PPU's dots.
    bus.write(io::div, 0);
    emulator->run_cycles(div_period);
    assert(bus.read(io::div) == 2);
    // The PPU keeps its rate: one frame still takes 70224 dots.
    run_frames(*emulator, 1);
    unsigned dots = 0;
    while (!emulator->ppu().frame_ready()) {
        emulator->run_cycles(1);
        ++dots;
    }
    assert(dots == frame_dots);

    // Without the armed bit STOP does not switch speed.
    auto plain = make_emulator(hdr::cgb_flag_only, emulator_t::model_preference::cgb, stop_program);
    plain->run_cycles(program_cycles);
    assert(!plain->bus().double_speed());
}

// --------------------------------------------------------------------------
// Rendering
// --------------------------------------------------------------------------
// The palettes of the attribute scene's columns 1-3.
constexpr unsigned x_flip_palette = 3;
constexpr unsigned y_flip_palette = 5;
constexpr unsigned bank1_tile_palette = 2;
constexpr unsigned attribute_columns = 5;

// Tile 1 in bank 0: only pixel (0, 0) has colour 1. Tile 1 in bank 1: only
// pixel (0, 0) has colour 2. Map row 0 holds tile 1 with various attributes.
void setup_attribute_scene(emulator_t& emulator) {
    lcd_off(emulator);
    auto& bus = emulator.bus();
    // Bit 4 of a BG map attribute is unused.
    constexpr unsigned unused_attribute_bit = 0x10;
    bus.write(io::vbk, 0);
    bus.write(tile_address(1), leftmost_pixel);
    bus.write(io::vbk, 1);
    bus.write(tile_address(1) + 1, leftmost_pixel);
    // attributes (bank 1 map)
    bus.write(tiles::map0, 0x00);                                          // palette 0
    bus.write(tiles::map0 + 1, x_flip_palette | tile_attr::x_flip);        // palette 3, X flip
    bus.write(tiles::map0 + 2, y_flip_palette | tile_attr::y_flip);        // palette 5, Y flip
    bus.write(tiles::map0 + 3, bank1_tile_palette | tile_attr::vram_bank); // palette 2, bank 1 tile
    bus.write(tiles::map0 + 4, unused_attribute_bit);                      // bit 4 is unused
    bus.write(io::vbk, 0);
    for (u16 col = 0; col < attribute_columns; ++col) {
        bus.write(static_cast<u16>(tiles::map0 + col), 0x01);
    }
    for (unsigned p = 0; p < cgb_palette::count; ++p) {
        for (unsigned c = 0; c < cgb_palette::colors; ++c) {
            write_cram(emulator, false, p, c, color_of(p, c));
            write_cram(emulator, true, p, c, color_of(p, c, true));
        }
    }
    bus.write(io::scy, 0);
    bus.write(io::scx, 0);
}

void test_bg_attributes() {
    auto emulator = make_emulator(hdr::cgb_flag_only);
    setup_attribute_scene(*emulator);
    emulator->bus().write(io::lcdc, lcdc_bg);
    run_frames(*emulator, 2);
    const auto& e = *emulator;
    constexpr unsigned last = tiles::size_px - 1u;
    assert(pixel(e, 0, 0) == color_of(0, 1));
    assert(pixel(e, 1, 0) == color_of(0, 0));
    assert(pixel(e, tile_x(1) + last, 0) == color_of(x_flip_palette, 1)); // X flip moves pixel 0 to 7
    assert(pixel(e, tile_x(1), 0) == color_of(x_flip_palette, 0));
    assert(pixel(e, tile_x(2), last) == color_of(y_flip_palette, 1)); // Y flip moves row 0 to row 7
    assert(pixel(e, tile_x(2), 0) == color_of(y_flip_palette, 0));
    assert(pixel(e, tile_x(3), 0) == color_of(bank1_tile_palette, 2)); // bank 1 tile data
    assert(pixel(e, tile_x(4), 0) == color_of(0, 1));                  // unused bit 4 has no effect
    // In CGB mode frame() holds colour indices.
    assert(e.frame().at(tile_x(3)) == 2);
}

void setup_object(emulator_t& emulator, const unsigned index, const unsigned y, const unsigned x, const u8 tile,
                  const unsigned flags) {
    auto& bus = emulator.bus();
    const auto base = static_cast<u16>(mm::oam_start + (index * gb::oam_entry::size));
    bus.write(static_cast<u16>(base + gb::oam_entry::y), static_cast<u8>(y + gb::oam_entry::y_offset));
    bus.write(static_cast<u16>(base + gb::oam_entry::x), static_cast<u8>(x + gb::oam_entry::x_offset));
    bus.write(static_cast<u16>(base + gb::oam_entry::tile), tile);
    bus.write(static_cast<u16>(base + gb::oam_entry::attributes), static_cast<u8>(flags));
}

// Tile 2: solid colour 1 in bank 0, solid colour 3 in bank 1.
constexpr u8 solid_tile = 2;
// The screen line on which the object tests place their objects, and the
// object palette they use.
constexpr unsigned object_line = 40;
constexpr unsigned object_palette = 1;

void solid_object_tiles(emulator_t& emulator) {
    auto& bus = emulator.bus();
    const u16 base = tile_address(solid_tile);
    bus.write(io::vbk, 0);
    for (u16 i = 0; i < tiles::bytes; i += tiles::bytes_per_row) {
        bus.write(static_cast<u16>(base + i), solid_plane);
        bus.write(static_cast<u16>(base + 1 + i), 0x00);
    }
    bus.write(io::vbk, 1);
    for (u16 i = 0; i < tiles::bytes; ++i) {
        bus.write(static_cast<u16>(base + i), solid_plane);
    }
    bus.write(io::vbk, 0);
}

void clear_oam(emulator_t& emulator) {
    for (u16 a = mm::oam_start; a < mm::oam_end; ++a) {
        emulator.bus().write(a, 0);
    }
}

void test_object_priority_by_oam_index() {
    auto emulator = make_emulator(hdr::cgb_flag_only);
    setup_attribute_scene(*emulator);
    solid_object_tiles(*emulator);
    clear_oam(*emulator);
    // Object 0 at screen x 4..11 (palette 1); object 1 at x 0..7 (palette
    // 2, tile from bank 1). Object 0 has the lower OAM index and wins where
    // they overlap, although object 1 has the smaller X (CGB priority).
    constexpr unsigned object0_x = 4;
    constexpr unsigned object1_palette = 2;
    constexpr unsigned overlap_x = 5;
    constexpr unsigned only_object0_x = 10;
    setup_object(*emulator, 0, object_line, object0_x, solid_tile, object_palette);
    setup_object(*emulator, 1, object_line, 0, solid_tile, object1_palette | tile_attr::vram_bank);
    emulator->bus().write(io::lcdc, lcdc_bg_and_objects);
    run_frames(*emulator, 2);
    assert(pixel(*emulator, 2, object_line) == color_of(object1_palette, 3, true));
    assert(pixel(*emulator, overlap_x, object_line) == color_of(object_palette, 1, true));
    assert(pixel(*emulator, only_object0_x, object_line) == color_of(object_palette, 1, true));

    // OPRI is locked after boot: writing it has no effect.
    emulator->bus().write(io::opri, 0x01);
    assert(emulator->bus().read(io::opri) == opri_by_oam_index);
}

void test_bg_to_object_priority() {
    auto emulator = make_emulator(hdr::cgb_flag_only);
    setup_attribute_scene(*emulator);
    solid_object_tiles(*emulator);
    clear_oam(*emulator);
    auto& bus = emulator->bus();
    // The map row behind the objects (row 5): tile 3 = solid colour 2 with BG
    // priority, tile 0 (colour 0) with BG priority, tile 3 without.
    constexpr unsigned priority_tile = 3;
    constexpr u16 row = tiles::map0 + ((object_line / tiles::size_px) * tiles::map_size);
    for (u16 i = 0; i < tiles::bytes; i += tiles::bytes_per_row) {
        bus.write(static_cast<u16>(tile_address(priority_tile) + i), 0x00);
        bus.write(static_cast<u16>(tile_address(priority_tile) + 1 + i), solid_plane);
    }
    bus.write(row, priority_tile);
    bus.write(row + 1, 0);
    bus.write(row + 2, priority_tile);
    bus.write(io::vbk, 1);
    bus.write(row, tile_attr::priority);
    bus.write(row + 1, tile_attr::priority);
    bus.write(row + 2, 0x00);
    bus.write(io::vbk, 0);
    setup_object(*emulator, 0, object_line, tile_x(0), solid_tile, object_palette);
    setup_object(*emulator, 1, object_line, tile_x(1), solid_tile, object_palette);
    setup_object(*emulator, 2, object_line, tile_x(2), solid_tile, object_palette);
    setup_object(*emulator, 3, object_line, tile_x(3), solid_tile,
                 tile_attr::priority | object_palette); // OAM priority bit, BG colour 0
    bus.write(row + 3, 0);
    bus.write(io::lcdc, lcdc_bg_and_objects);
    run_frames(*emulator, 2);
    // A pixel inside each column.
    constexpr unsigned inside = 3;
    const auto object_color = color_of(object_palette, 1, true);
    assert(pixel(*emulator, tile_x(0) + inside, object_line) == color_of(0, 2)); // BG attr priority over colour 2
    assert(pixel(*emulator, tile_x(1) + inside, object_line) == object_color);   // BG colour 0 never covers
    assert(pixel(*emulator, tile_x(2) + inside, object_line) == object_color);   // no priority bits
    assert(pixel(*emulator, tile_x(3) + inside, object_line) == object_color);   // OAM bit 7 over colour 0

    // LCDC.0 clear: objects are always on top, the BG is still drawn.
    bus.write(io::lcdc, lcdc_objects_without_bg_bit);
    run_frames(*emulator, 1);
    assert(pixel(*emulator, tile_x(0) + inside, object_line) == object_color);
    assert(pixel(*emulator, tile_x(attribute_columns), object_line) == color_of(0, 0));
    assert(pixel(*emulator, 0, 0) == color_of(0, 1));

    // LCDC.1 clear hides objects.
    bus.write(io::lcdc, lcdc_bg);
    run_frames(*emulator, 1);
    assert(pixel(*emulator, tile_x(1) + inside, object_line) == color_of(0, 0));
}

// --------------------------------------------------------------------------
// DMG compatibility mode
// --------------------------------------------------------------------------
void test_compatibility_mode_rendering() {
    auto emulator = make_emulator(0x00);
    lcd_off(*emulator);
    auto& bus = emulator->bus();
    // CGB palette writes are ignored after the boot ROM in compatibility
    // mode, so the boot ROM's palettes stay (default combination: BG
    // 7FFF/1BEF/6180/0000, OBJ0 = OBJ1 = 7FFF/421F/1CF2/0000).
    constexpr u16 ignored_color = 0x1234;
    write_cram(*emulator, false, 0, 0, ignored_color);
    assert(bus.cram_color(false, 0, 0) == default_bg_palette.at(0));
    assert(bus.cram_color(false, 0, 1) == default_bg_palette.at(1) &&
           bus.cram_color(true, 1, 2) == default_obj_palette.at(2));
    // Tile 1 row 0 (low and high bitplane): colours 0,1,2,3,0,0,0,0.
    // Attributes in bank 1 are ignored (VBK is locked to bank 0 anyway).
    constexpr std::array<u8, 2> row_colors_0123{0x50, 0x30};
    bus.write(tile_address(1), row_colors_0123.at(0));
    bus.write(tile_address(1) + 1, row_colors_0123.at(1));
    bus.write(tiles::map0, 0x01);
    bus.write(io::bgp, dmg_palette_identity);
    bus.write(io::obp0, dmg_palette_identity);
    clear_oam(*emulator);
    solid_object_tiles(*emulator);
    // VBK is locked in compatibility mode, so solid_object_tiles()'s "bank 1"
    // writes land in bank 0 too: tile 2 is solid colour 3.
    constexpr u8 obp1_colour3_to_shade2 = 0x80;
    setup_object(*emulator, 0, object_line, 0, solid_tile, tile_attr::dmg_palette); // OBP1, colour 3
    bus.write(io::obp1, obp1_colour3_to_shade2);                                   // OBP1: colour 3 -> shade 2
    bus.write(io::lcdc, lcdc_bg_and_objects);
    run_frames(*emulator, 2);
    for (unsigned x = 0; x < default_bg_palette.size(); ++x) {
        assert(pixel(*emulator, x, 0) == default_bg_palette.at(x));
    }
    assert(pixel(*emulator, 0, object_line) == default_obj_palette.at(2)); // OBJ palette 1, shade 2
    // BGP remaps the shades before the palette lookup.
    bus.write(io::bgp, dmg_palette_reversed);
    run_frames(*emulator, 1);
    assert(pixel(*emulator, 0, 0) == default_bg_palette.at(3) && pixel(*emulator, 3, 0) == default_bg_palette.at(0));
    // LCDC.0 blanks the BG (DMG semantics), objects stay visible.
    bus.write(io::lcdc, lcdc_objects_without_bg_bit);
    run_frames(*emulator, 1);
    assert(pixel(*emulator, 1, 0) == default_bg_palette.at(3)); // shade of colour 0 under the reversed BGP
    assert(pixel(*emulator, 0, object_line) == default_obj_palette.at(2));
}

void test_compatibility_palette_selection() {
    using namespace gb::cgb_compat;
    header info;
    const auto def = select_palettes(info);
    assert(def.combination == 0);
    assert(def.bg == default_bg_palette);
    assert(def.obj0 == default_obj_palette);

    // "TETRIS" by Nintendo: checksum $DB -> combination 3 (palette 24).
    constexpr unsigned tetris_combination = 3;
    constexpr std::array<u16, 4> tetris_bg{0x7FFF, 0x03FF, 0x001F, 0x0000};
    for (std::size_t i = 0; i < tetris.size(); ++i) {
        info.title.at(i) = static_cast<u8>(tetris.at(i));
    }
    info.old_licensee = hdr::old_licensee_nintendo;
    const auto t = select_palettes(info);
    assert(title_checksum(info) == tetris_checksum && t.combination == tetris_combination);
    assert(t.bg == tetris_bg);
    // The same title from another licensee gets the default.
    info.old_licensee = hdr::old_licensee_use_new;
    info.new_licensee_high = '0';
    info.new_licensee_low = '8';
    assert(select_palettes(info).combination == 0);
    info.new_licensee_low = '1';
    assert(select_palettes(info).combination == tetris_combination);
}

// DMG hardware keeps a single VRAM bank and ignores CGB registers.
void test_dmg_ignores_cgb_registers() {
    auto emulator = make_emulator(hdr::cgb_flag_only, emulator_t::model_preference::dmg);
    lcd_off(*emulator);
    auto& bus = emulator->bus();
    constexpr u8 vram_value = 0x12;
    constexpr u8 wram_value = 0x34;
    // Two WRAM banks that would differ on a CGB.
    constexpr u8 first_bank = 3;
    constexpr u8 second_bank = 5;
    bus.write(mm::vram_start, vram_value);
    bus.write(io::vbk, 1);
    assert(bus.read(mm::vram_start) == vram_value);
    bus.write(io::svbk, first_bank);
    bus.write(mm::wram_bankn_start, wram_value);
    bus.write(io::svbk, second_bank);
    assert(bus.read(mm::wram_bankn_start) == wram_value);
    bus.write(io::hdma5, 0x00);
    assert(!bus.cpu_stalled());
    assert(emulator->cpu().snapshot().a == boot_a_dmg);
}
} // namespace

int run() {
    test_model_selection_and_cpu_registers();
    test_post_boot_register_readback();
    test_vram_banking();
    test_wram_banking();
    test_palette_ram_auto_increment();
    test_palette_ram_blocked_in_mode_3();
    test_general_purpose_dma();
    test_hblank_dma();
    test_hblank_dma_with_lcd_off_copies_one_block();
    test_speed_switch();
    test_bg_attributes();
    test_object_priority_by_oam_index();
    test_bg_to_object_priority();
    test_compatibility_mode_rendering();
    test_compatibility_palette_selection();
    test_dmg_ignores_cgb_registers();
    return 0;
}
} // namespace cgb


int run(const int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    const std::string_view suite{argv[1]};
    if (suite == "ppu") {
        return ppu::run();
    }
    if (suite == "cgb") {
        return cgb::run();
    }
    return 2;
}

int main(const int argc, char** argv) {
    return run(argc, argv);
}
