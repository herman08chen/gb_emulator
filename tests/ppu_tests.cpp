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
    while (emulator.bus().read(0xFF44) != line || emulator.ppu().dot() < dot) {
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

// The STAT mode register lags the actual PPU mode by one machine cycle: the
// OAM scan blocks the bus from dot 0, but the STAT mode 2 window is only
// reported from dot 4 and mode 3 from dot 84. The HBlank (mode 0) window
// starts at dot 256 plus the SCX penalty, so the STAT mode 0 interrupt is
// requested four T-cycles before the LY counter is incremented at dot 456.
void test_stat_mode_windows_on_a_normal_line() {
    emulator_t emulator;
    auto& bus = emulator.bus();
    bus.write(0xFF40, 0x91);
    bus.write(0xFF43, 0x00);

    advance_to(emulator, 60, 0);
    const auto transitions = stat_mode_transitions(emulator, 455);
    assert((transitions == std::vector<std::pair<unsigned, unsigned>>{{4, 2}, {84, 3}, {256, 0}}));

    // The mode 3 window grows with the SCX penalty.
    bus.write(0xFF43, 0x03);
    advance_to(emulator, 62, 0);
    const auto scx_transitions = stat_mode_transitions(emulator, 455);
    assert((scx_transitions == std::vector<std::pair<unsigned, unsigned>>{{4, 2}, {84, 3}, {259, 0}}));
}

// The first scanline after the LCD is enabled has no OAM scan: it starts in
// mode 0, switches to mode 3 at dot 80 and is four dots shorter than a normal
// scanline.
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

// The LY counter is incremented exactly at the end of a scanline.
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
        // 84 until the start of the HBlank at dot 256.
        assert(dot < 84 || dot >= 256);
        before_mode3 = before_mode3 || dot < 84;
        after_mode3 = after_mode3 || dot >= 256;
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
    return 0;
}
