// CGB unit tests: hardware model selection, VRAM/WRAM banking, palette RAM,
// VRAM DMA, the speed switch, CGB rendering rules and DMG compatibility mode.
//
// Each test builds a minimal 32 KiB ROM-only cartridge whose header CGB flag
// ($0143) selects CGB mode ($C0/$80) or DMG compatibility mode ($00). The
// program at $0100 is a tight `JR -2` loop (or a short routine) so that the
// CPU never touches the bus state under test.

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "../implementation/cgb_compat_palettes.h"
#include "../implementation/emulator.h"

namespace {
using gb::emulator_t;
using u8 = std::uint8_t;
using u16 = std::uint16_t;

std::vector<u8> make_rom(const u8 cgb_flag, const std::vector<u8>& program = {0x18, 0xFE},
                         const std::string_view title = "CGBTEST", const u8 old_licensee = 0x00) {
    std::vector<u8> rom(0x8000, 0x00);
    for (std::size_t i = 0; i < program.size(); ++i) {
        rom.at(0x100 + i) = program.at(i);
    }
    for (std::size_t i = 0; i < title.size() && i < 15; ++i) {
        rom.at(0x134 + i) = static_cast<u8>(title.at(i));
    }
    rom.at(0x143) = cgb_flag;
    rom.at(0x147) = 0x00; // ROM only
    rom.at(0x148) = 0x00; // 32 KiB
    rom.at(0x149) = 0x00;
    rom.at(0x14B) = old_licensee;
    u8 checksum = 0;
    for (std::size_t a = 0x134; a <= 0x14C; ++a) {
        checksum = static_cast<u8>(checksum - rom.at(a) - 1);
    }
    rom.at(0x14D) = checksum;
    return rom;
}

std::unique_ptr<emulator_t> make_emulator(const u8 cgb_flag,
                                          const emulator_t::model_preference model = emulator_t::model_preference::cgb,
                                          const std::vector<u8>& program = {0x18, 0xFE},
                                          const std::string_view title = "CGBTEST", const u8 licensee = 0x00) {
    auto emulator = std::make_unique<emulator_t>();
    emulator->set_model_preference(model);
    emulator->bus().insert_cartridge(gb::cartridge_t::from_bytes(make_rom(cgb_flag, program, title, licensee)));
    emulator->reset(); // NOLINT(readability-ambiguous-smartptr-reset-call): emulator_t::reset, not unique_ptr::reset
    return emulator;
}

void lcd_off(emulator_t& emulator) {
    emulator.bus().write(0xFF40, 0x00);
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
    for (unsigned guard = 0; guard < 70224u * 2u; ++guard) {
        const auto& bus = emulator.bus();
        if ((bus.read(0xFF41) & 3u) == mode && bus.read(0xFF44) < 144) {
            return;
        }
        emulator.run_cycles(1);
    }
    assert(false && "mode not reached");
}

void write_cram(emulator_t& emulator, const bool object, const unsigned palette, const unsigned color,
                const u16 value) {
    auto& bus = emulator.bus();
    const u16 index_reg = object ? 0xFF6A : 0xFF68;
    bus.write(index_reg, static_cast<u8>((palette * 8u) + (color * 2u)));
    bus.write(static_cast<u16>(index_reg + 1), static_cast<u8>(value & 0xFFu));
    bus.write(index_reg, static_cast<u8>((palette * 8u) + (color * 2u) + 1u));
    bus.write(static_cast<u16>(index_reg + 1), static_cast<u8>(value >> 8u));
}

u16 pixel(const emulator_t& emulator, const unsigned x, const unsigned y) {
    return emulator.ppu().color_frame().at((static_cast<std::size_t>(y) * 160u) + x);
}

// A distinct RGB555 value per (palette, colour) pair.
constexpr u16 color_of(const unsigned palette, const unsigned color, const bool object = false) {
    return static_cast<u16>(((palette & 7u) << 10u) | ((color & 3u) << 5u) | (object ? 0x10u : 0x01u));
}

// --------------------------------------------------------------------------
// Model selection and post-boot state
// --------------------------------------------------------------------------
void test_model_selection_and_cpu_registers() {
    auto cgb = make_emulator(0xC0, emulator_t::model_preference::automatic);
    assert(cgb->model() == gb::hardware_model::cgb);
    assert(cgb->bus().cgb_mode());
    assert(cgb->cpu().snapshot().a == 0x11);
    assert(cgb->cpu().snapshot().d == 0xFF && cgb->cpu().snapshot().e == 0x56);

    auto dual = make_emulator(0x80, emulator_t::model_preference::automatic);
    assert(dual->model() == gb::hardware_model::cgb && dual->bus().cgb_mode());

    auto dmg = make_emulator(0x00, emulator_t::model_preference::automatic);
    assert(dmg->model() == gb::hardware_model::dmg);
    assert(dmg->cpu().snapshot().a == 0x01);

    // A DMG cartridge on a CGB runs in compatibility mode. B holds the title
    // checksum for Nintendo-licensed games ("TETRIS": $DB) and 0 otherwise.
    auto compat = make_emulator(0x00, emulator_t::model_preference::cgb, {0x18, 0xFE}, "TETRIS", 0x01);
    assert(compat->model() == gb::hardware_model::cgb && !compat->bus().cgb_mode());
    assert(compat->cpu().snapshot().a == 0x11 && compat->cpu().snapshot().b == 0xDB);
    assert(compat->cpu().snapshot().e == 0x08 && compat->cpu().snapshot().l == 0x7C);
    auto other = make_emulator(0x00, emulator_t::model_preference::cgb, {0x18, 0xFE}, "TETRIS", 0x33);
    assert(other->cpu().snapshot().b == 0x00);

    // Header values with bit 2 or 3 set select compatibility mode (KEY0).
    auto pgb = make_emulator(0x84);
    assert(!pgb->bus().cgb_mode());
}

void test_post_boot_register_readback() {
    auto cgb = make_emulator(0xC0);
    const auto& bus = cgb->bus();
    assert(bus.read(0xFF4D) == 0x7E); // KEY1: normal speed, not armed
    assert(bus.read(0xFF4F) == 0xFE); // VBK bank 0
    assert(bus.read(0xFF55) == 0xFF); // no VRAM DMA
    assert(bus.read(0xFF56) == 0x3E); // RP
    assert(bus.read(0xFF68) == 0xC0); // BCPS: auto-increment, index 0
    assert(bus.read(0xFF6A) == 0x40); // OCPS
    assert(bus.read(0xFF6C) == 0xFE); // OPRI: OAM-index priority
    assert(bus.read(0xFF70) == 0xF8); // SVBK as written by the boot ROM
    assert(bus.read(0xFF02) == 0x7F); // SC
    assert(bus.read(0xFF4C) == 0xFF); // KEY0 is not readable
    assert(bus.read(0xFF50) == 0xFF);
    // All BG colours are white after the boot ROM's fade.
    for (unsigned p = 0; p < 8; ++p) {
        for (unsigned c = 0; c < 4; ++c) {
            assert(bus.cram_color(false, p, c) == 0x7FFF);
        }
    }

    auto compat = make_emulator(0x00);
    const auto& cbus = compat->bus();
    assert(cbus.read(0xFF4D) == 0xFF && cbus.read(0xFF70) == 0xFF && cbus.read(0xFF55) == 0xFF);
    assert(cbus.read(0xFF4F) == 0xFE); // VBK stays readable
    assert(cbus.read(0xFF6C) == 0xFF); // OPRI = 1: X-coordinate priority
    assert(cbus.read(0xFF68) == 0xC8 && cbus.read(0xFF6A) == 0xD0);
    assert(cbus.read(0xFF69) == 0xFF); // palette data inaccessible
    assert(cbus.read(0xFF02) == 0x7F);

    auto dmg = make_emulator(0x00, emulator_t::model_preference::dmg);
    for (const u16 reg : {0xFF4D, 0xFF4F, 0xFF55, 0xFF68, 0xFF69, 0xFF6C, 0xFF70, 0xFF72}) {
        assert(dmg->bus().read(reg) == 0xFF);
    }
}

// --------------------------------------------------------------------------
// Banking
// --------------------------------------------------------------------------
void test_vram_banking() {
    auto emulator = make_emulator(0xC0);
    lcd_off(*emulator);
    auto& bus = emulator->bus();
    bus.write(0x8000, 0x11);
    bus.write(0x9800, 0x22);
    bus.write(0xFF4F, 0xFF); // only bit 0 matters
    assert(bus.read(0xFF4F) == 0xFF);
    assert(bus.read(0x8000) == 0x00);
    bus.write(0x8000, 0x33);
    bus.write(0x9800, 0x44);
    assert(bus.vram_byte(0, 0x0000) == 0x11 && bus.vram_byte(1, 0x0000) == 0x33);
    assert(bus.vram_byte(0, 0x1800) == 0x22 && bus.vram_byte(1, 0x1800) == 0x44);
    bus.write(0xFF4F, 0x00);
    assert(bus.read(0x8000) == 0x11 && bus.read(0xFF4F) == 0xFE);

    // VBK cannot be changed in compatibility mode.
    auto compat = make_emulator(0x00);
    compat->bus().write(0xFF4F, 0x01);
    assert(compat->bus().read(0xFF4F) == 0xFE);
}

void test_wram_banking() {
    auto emulator = make_emulator(0xC0);
    auto& bus = emulator->bus();
    for (unsigned bank = 1; bank < 8; ++bank) {
        bus.write(0xFF70, static_cast<u8>(bank));
        bus.write(0xD000, static_cast<u8>(0xA0 + bank));
    }
    bus.write(0xC000, 0x5A);
    for (unsigned bank = 1; bank < 8; ++bank) {
        bus.write(0xFF70, static_cast<u8>(bank));
        assert(bus.read(0xD000) == 0xA0 + bank);
        assert(bus.read(0xF000) == 0xA0 + bank); // echo of the selected bank
        assert(bus.read(0xFF70) == (0xF8u | bank));
    }
    bus.write(0xFF70, 0x00); // bank 0 selects bank 1
    assert(bus.read(0xD000) == 0xA1 && bus.read(0xFF70) == 0xF8);
    assert(bus.read(0xE000) == 0x5A); // echo of bank 0

    auto compat = make_emulator(0x00);
    compat->bus().write(0xFF70, 0x03);
    assert(compat->bus().wram_bank() == 1);
}

// --------------------------------------------------------------------------
// Palette RAM
// --------------------------------------------------------------------------
void test_palette_ram_auto_increment() {
    auto emulator = make_emulator(0xC0);
    auto& bus = emulator->bus();
    bus.write(0xFF68, 0x80u | 0x3Eu);
    bus.write(0xFF69, 0x12); // index 62
    bus.write(0xFF69, 0x34); // index 63
    bus.write(0xFF69, 0x56); // wraps to index 0
    assert(bus.read(0xFF68) == (0xC0u | 0x01u));
    bus.write(0xFF68, 0x3E); // no auto-increment
    assert(bus.read(0xFF69) == 0x12);
    assert(bus.read(0xFF69) == 0x12); // reads never increment
    bus.write(0xFF69, 0x99);
    assert(bus.read(0xFF68) == 0x7E);
    assert(bus.cram_color(false, 7, 3) == 0x3499);
    assert(bus.cram_color(false, 0, 0) == ((bus.cram_color(false, 0, 0) & 0xFF00u) | 0x56u));
    // Object palette RAM is separate.
    bus.write(0xFF6A, 0x80);
    bus.write(0xFF6B, 0xFF);
    bus.write(0xFF6B, 0xFF);
    assert(bus.cram_color(true, 0, 0) == 0x7FFF); // bit 15 is ignored
    assert(bus.read(0xFF6A) == 0xC2);
}

void test_palette_ram_blocked_in_mode_3() {
    auto emulator = make_emulator(0xC0);
    auto& bus = emulator->bus();
    bus.write(0xFF68, 0x80);
    bus.write(0xFF69, 0xAB);
    run_until_mode(*emulator, 3);
    emulator->run_cycles(8);
    assert((bus.read(0xFF41) & 3u) == 3);
    bus.write(0xFF68, 0x80);
    assert(bus.read(0xFF69) == 0xFF); // blocked read
    bus.write(0xFF69, 0xCD);          // blocked write ...
    assert(bus.read(0xFF68) == 0xC1); // ... still increments the index
    run_until_mode(*emulator, 0);
    bus.write(0xFF68, 0x00);
    assert(bus.read(0xFF69) == 0xAB);
}

// --------------------------------------------------------------------------
// VRAM DMA
// --------------------------------------------------------------------------
void fill_wram_pattern(emulator_t& emulator, const u16 base, const unsigned length) {
    for (unsigned i = 0; i < length; ++i) {
        emulator.bus().write(static_cast<u16>(base + i), static_cast<u8>(i ^ 0x5Au));
    }
}

void set_hdma(emulator_t& emulator, const u16 source, const u16 dest) {
    auto& bus = emulator.bus();
    bus.write(0xFF51, static_cast<u8>(source >> 8u));
    bus.write(0xFF52, static_cast<u8>(source & 0xFFu));
    bus.write(0xFF53, static_cast<u8>(dest >> 8u));
    bus.write(0xFF54, static_cast<u8>(dest & 0xFFu));
}

// Runs until a requested VRAM DMA starts. The test program is JR -2 (an
// opcode fetch every 3 M-cycles), so that takes at most 12 dots.
void wait_for_dma_start(emulator_t& emulator) {
    for (unsigned dots = 0; !emulator.bus().cpu_stalled(); ++dots) {
        assert(dots <= 12);
        emulator.run_cycles(1);
    }
}

void test_general_purpose_dma() {
    auto emulator = make_emulator(0xC0);
    lcd_off(*emulator);
    auto& bus = emulator->bus();
    fill_wram_pattern(*emulator, 0xC100, 0x40);
    bus.write(0xFF4F, 1);
    // The low four address bits are ignored.
    set_hdma(*emulator, 0xC10F, 0x8207);
    bus.write(0xFF55, 0x01); // 2 blocks, general purpose
    // The transfer runs at the CPU's next opcode fetch, not on the write
    // (SameBoy GB_cpu_run; Mealybug hdma_timing-C).
    assert(!bus.cpu_stalled());
    assert((bus.read(0xFF55) & 0x80u) == 0);
    wait_for_dma_start(*emulator);
    unsigned dots = 0;
    while (bus.cpu_stalled()) {
        emulator->run_cycles(1);
        ++dots;
    }
    // 4 dots of set-up plus 2 dots per byte at normal speed.
    assert(dots == 4u + (32u * 2u));
    assert(bus.read(0xFF55) == 0xFF);
    for (unsigned i = 0; i < 0x20; ++i) {
        assert(bus.vram_byte(1, static_cast<u16>(0x200 + i)) == static_cast<u8>(i ^ 0x5Au));
        assert(bus.vram_byte(0, static_cast<u16>(0x200 + i)) == 0x00);
    }
    assert(bus.vram_byte(1, 0x220) == 0x00);

    // The internal addresses continue after a transfer.
    bus.write(0xFF55, 0x00);
    wait_for_dma_start(*emulator);
    while (bus.cpu_stalled()) {
        emulator->run_cycles(1);
    }
    for (unsigned i = 0; i < 0x10; ++i) {
        assert(bus.vram_byte(1, static_cast<u16>(0x220 + i)) == static_cast<u8>((0x20 + i) ^ 0x5Au));
    }
}

void test_hblank_dma() {
    auto emulator = make_emulator(0xC0);
    auto& bus = emulator->bus();
    fill_wram_pattern(*emulator, 0xC000, 0x40);
    set_hdma(*emulator, 0xC000, 0x8000);
    run_until_mode(*emulator, 2);
    bus.write(0xFF55, 0x82); // 3 blocks, one per HBlank
    assert(bus.read(0xFF55) == 0x02);
    for (unsigned block = 0; block < 3; ++block) {
        run_until_mode(*emulator, 0);
        // The block completes within the HBlank.
        emulator->run_cycles(60);
        assert(!bus.cpu_stalled());
        const unsigned expected_remaining = block == 2 ? 0xFF : (1u - block);
        assert(bus.read(0xFF55) == expected_remaining);
        for (unsigned i = 0; i < 16; ++i) {
            const u16 offset = static_cast<u16>((block * 16) + i);
            assert(bus.vram_byte(0, offset) == static_cast<u8>(offset ^ 0x5Au));
        }
        assert(block == 2 || bus.vram_byte(0, static_cast<u16>((block + 1) * 16)) == 0x00);
        run_until_mode(*emulator, 2);
    }

    // Writing bit 7 = 0 stops an HBlank DMA; FF55 then reads bit 7 set with
    // the remaining length.
    set_hdma(*emulator, 0xC000, 0x9000);
    bus.write(0xFF55, 0x85);
    run_until_mode(*emulator, 0);
    emulator->run_cycles(60);
    run_until_mode(*emulator, 2);
    assert(bus.read(0xFF55) == 0x04);
    bus.write(0xFF55, 0x00);
    assert(bus.read(0xFF55) == 0x84);
    run_until_mode(*emulator, 0);
    emulator->run_cycles(60);
    assert(bus.vram_byte(0, 0x1010) == 0x00);
}

void test_hblank_dma_with_lcd_off_copies_one_block() {
    auto emulator = make_emulator(0xC0);
    lcd_off(*emulator);
    auto& bus = emulator->bus();
    fill_wram_pattern(*emulator, 0xC000, 0x40);
    set_hdma(*emulator, 0xC000, 0x8800);
    bus.write(0xFF55, 0x83);
    emulator->run_cycles(200);
    assert(bus.vram_byte(0, 0x0800) == 0x5A && bus.vram_byte(0, 0x080F) == (0x0Fu ^ 0x5Au));
    assert(bus.vram_byte(0, 0x0810) == 0x00);
    assert(bus.read(0xFF55) == 0x02);
}

// --------------------------------------------------------------------------
// Speed switch
// --------------------------------------------------------------------------
void test_speed_switch() {
    // LD A,$01; LDH (KEY1),A; STOP; JR -2
    auto emulator = make_emulator(0xC0, emulator_t::model_preference::cgb, {0x3E, 0x01, 0xE0, 0x4D, 0x10, 0x00, 0x18, 0xFE});
    auto& bus = emulator->bus();
    emulator->run_cycles(64);
    assert(bus.double_speed());
    assert(bus.read(0xFF4D) == 0xFE);
    assert(bus.cpu_stalled()); // paused after the switch
    emulator->run_cycles(8200);
    assert(!bus.cpu_stalled());
    // DIV counts twice as fast relative to the PPU's dots.
    bus.write(0xFF04, 0);
    emulator->run_cycles(256);
    assert(bus.read(0xFF04) == 2);
    // The PPU keeps its rate: one frame still takes 70224 dots.
    run_frames(*emulator, 1);
    unsigned dots = 0;
    while (!emulator->ppu().frame_ready()) {
        emulator->run_cycles(1);
        ++dots;
    }
    assert(dots == 70224);

    // Without the armed bit STOP does not switch speed.
    auto plain = make_emulator(0xC0, emulator_t::model_preference::cgb, {0x10, 0x00, 0x18, 0xFE});
    plain->run_cycles(64);
    assert(!plain->bus().double_speed());
}

// --------------------------------------------------------------------------
// Rendering
// --------------------------------------------------------------------------
// Tile 1 in bank 0: only pixel (0, 0) has colour 1. Tile 1 in bank 1: only
// pixel (0, 0) has colour 2. Map row 0 holds tile 1 with various attributes.
void setup_attribute_scene(emulator_t& emulator) {
    lcd_off(emulator);
    auto& bus = emulator.bus();
    bus.write(0xFF4F, 0);
    bus.write(0x8010, 0x80);
    bus.write(0xFF4F, 1);
    bus.write(0x8011, 0x80);
    // attributes (bank 1 map)
    bus.write(0x9800, 0x00);        // palette 0
    bus.write(0x9801, 0x03u | 0x20u); // palette 3, X flip
    bus.write(0x9802, 0x05u | 0x40u); // palette 5, Y flip
    bus.write(0x9803, 0x02u | 0x08u); // palette 2, tile from bank 1
    bus.write(0x9804, 0x10);        // bit 4 is unused
    bus.write(0xFF4F, 0);
    for (u16 col = 0; col < 5; ++col) {
        bus.write(static_cast<u16>(0x9800 + col), 0x01);
    }
    for (unsigned p = 0; p < 8; ++p) {
        for (unsigned c = 0; c < 4; ++c) {
            write_cram(emulator, false, p, c, color_of(p, c));
            write_cram(emulator, true, p, c, color_of(p, c, true));
        }
    }
    bus.write(0xFF42, 0);
    bus.write(0xFF43, 0);
}

void test_bg_attributes() {
    auto emulator = make_emulator(0xC0);
    setup_attribute_scene(*emulator);
    emulator->bus().write(0xFF40, 0x91);
    run_frames(*emulator, 2);
    const auto& e = *emulator;
    assert(pixel(e, 0, 0) == color_of(0, 1));
    assert(pixel(e, 1, 0) == color_of(0, 0));
    assert(pixel(e, 15, 0) == color_of(3, 1)); // X flip moves pixel 0 to 7
    assert(pixel(e, 8, 0) == color_of(3, 0));
    assert(pixel(e, 16, 7) == color_of(5, 1)); // Y flip moves row 0 to row 7
    assert(pixel(e, 16, 0) == color_of(5, 0));
    assert(pixel(e, 24, 0) == color_of(2, 2)); // bank 1 tile data
    assert(pixel(e, 32, 0) == color_of(0, 1)); // unused bit 4 has no effect
    // In CGB mode frame() holds colour indices.
    assert(e.frame().at(24) == 2);
}

void setup_object(emulator_t& emulator, const unsigned index, const u8 y, const u8 x, const u8 tile, const u8 flags) {
    auto& bus = emulator.bus();
    const auto base = static_cast<u16>(0xFE00 + (index * 4));
    bus.write(base, y);
    bus.write(static_cast<u16>(base + 1), x);
    bus.write(static_cast<u16>(base + 2), tile);
    bus.write(static_cast<u16>(base + 3), flags);
}

void solid_object_tiles(emulator_t& emulator) {
    auto& bus = emulator.bus();
    // Tile 2: solid colour 1 (bank 0); tile 2 in bank 1: solid colour 3.
    bus.write(0xFF4F, 0);
    for (u16 i = 0; i < 16; i += 2) {
        bus.write(static_cast<u16>(0x8020 + i), 0xFF);
        bus.write(static_cast<u16>(0x8021 + i), 0x00);
    }
    bus.write(0xFF4F, 1);
    for (u16 i = 0; i < 16; ++i) {
        bus.write(static_cast<u16>(0x8020 + i), 0xFF);
    }
    bus.write(0xFF4F, 0);
}

void clear_oam(emulator_t& emulator) {
    for (u16 a = 0xFE00; a < 0xFEA0; ++a) {
        emulator.bus().write(a, 0);
    }
}

void test_object_priority_by_oam_index() {
    auto emulator = make_emulator(0xC0);
    setup_attribute_scene(*emulator);
    solid_object_tiles(*emulator);
    clear_oam(*emulator);
    // Object 0 at screen x 4..11 (palette 1); object 1 at x 0..7 (palette
    // 2, tile from bank 1). Object 0 has the lower OAM index and wins where
    // they overlap, although object 1 has the smaller X (CGB priority).
    setup_object(*emulator, 0, 16 + 40, 8 + 4, 2, 0x01);
    setup_object(*emulator, 1, 16 + 40, 8 + 0, 2, 0x02u | 0x08u);
    emulator->bus().write(0xFF40, 0x93);
    run_frames(*emulator, 2);
    assert(pixel(*emulator, 2, 40) == color_of(2, 3, true));
    assert(pixel(*emulator, 5, 40) == color_of(1, 1, true));
    assert(pixel(*emulator, 10, 40) == color_of(1, 1, true));

    // OPRI is locked after boot: writing it has no effect.
    emulator->bus().write(0xFF6C, 0x01);
    assert(emulator->bus().read(0xFF6C) == 0xFE);
}

void test_bg_to_object_priority() {
    auto emulator = make_emulator(0xC0);
    setup_attribute_scene(*emulator);
    solid_object_tiles(*emulator);
    clear_oam(*emulator);
    auto& bus = emulator->bus();
    // Row 5 of the map: tile 3 = solid colour 2 with BG priority, tile 0
    // (colour 0) with BG priority, tile 3 without.
    for (u16 i = 0; i < 16; i += 2) {
        bus.write(static_cast<u16>(0x8030 + i), 0x00);
        bus.write(static_cast<u16>(0x8031 + i), 0xFF);
    }
    bus.write(0x98A0, 3);
    bus.write(0x98A1, 0);
    bus.write(0x98A2, 3);
    bus.write(0xFF4F, 1);
    bus.write(0x98A0, 0x80);
    bus.write(0x98A1, 0x80);
    bus.write(0x98A2, 0x00);
    bus.write(0xFF4F, 0);
    setup_object(*emulator, 0, 16 + 40, 8 + 0, 2, 0x01);
    setup_object(*emulator, 1, 16 + 40, 8 + 8, 2, 0x01);
    setup_object(*emulator, 2, 16 + 40, 8 + 16, 2, 0x01);
    setup_object(*emulator, 3, 16 + 40, 8 + 24, 2, 0x81); // OAM priority bit, BG colour 0
    bus.write(0x98A3, 0);
    bus.write(0xFF40, 0x93);
    run_frames(*emulator, 2);
    assert(pixel(*emulator, 3, 40) == color_of(0, 2));        // BG attr priority over colour 2
    assert(pixel(*emulator, 11, 40) == color_of(1, 1, true)); // BG colour 0 never covers
    assert(pixel(*emulator, 19, 40) == color_of(1, 1, true)); // no priority bits
    assert(pixel(*emulator, 27, 40) == color_of(1, 1, true)); // OAM bit 7 over colour 0

    // LCDC.0 clear: objects are always on top, the BG is still drawn.
    bus.write(0xFF40, 0x92);
    run_frames(*emulator, 1);
    assert(pixel(*emulator, 3, 40) == color_of(1, 1, true));
    assert(pixel(*emulator, 40, 40) == color_of(0, 0));
    assert(pixel(*emulator, 0, 0) == color_of(0, 1));

    // LCDC.1 clear hides objects.
    bus.write(0xFF40, 0x91);
    run_frames(*emulator, 1);
    assert(pixel(*emulator, 11, 40) == color_of(0, 0));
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
    write_cram(*emulator, false, 0, 0, 0x1234);
    assert(bus.cram_color(false, 0, 0) == 0x7FFF);
    assert(bus.cram_color(false, 0, 1) == 0x1BEF && bus.cram_color(true, 1, 2) == 0x1CF2);
    // Tile 1 row 0: colours 0,1,2,3,0,0,0,0. Attributes in bank 1 are
    // ignored (VBK is locked to bank 0 anyway).
    bus.write(0x8010, 0x50);
    bus.write(0x8011, 0x30);
    bus.write(0x9800, 0x01);
    bus.write(0xFF47, 0xE4); // identity
    bus.write(0xFF48, 0xE4);
    clear_oam(*emulator);
    solid_object_tiles(*emulator);
    // VBK is locked in compatibility mode, so solid_object_tiles()'s "bank 1"
    // writes land in bank 0 too: tile 2 is solid colour 3.
    setup_object(*emulator, 0, 16 + 40, 8 + 0, 2, 0x10); // OBP1, colour 3
    bus.write(0xFF49, 0x80);                            // OBP1: colour 3 -> shade 2
    bus.write(0xFF40, 0x93);
    run_frames(*emulator, 2);
    assert(pixel(*emulator, 0, 0) == 0x7FFF);
    assert(pixel(*emulator, 1, 0) == 0x1BEF);
    assert(pixel(*emulator, 2, 0) == 0x6180);
    assert(pixel(*emulator, 3, 0) == 0x0000);
    assert(pixel(*emulator, 0, 40) == 0x1CF2); // OBJ palette 1, shade 2
    // BGP remaps the shades before the palette lookup.
    bus.write(0xFF47, 0x1B); // reversed
    run_frames(*emulator, 1);
    assert(pixel(*emulator, 0, 0) == 0x0000 && pixel(*emulator, 3, 0) == 0x7FFF);
    // LCDC.0 blanks the BG (DMG semantics), objects stay visible.
    bus.write(0xFF40, 0x92);
    run_frames(*emulator, 1);
    assert(pixel(*emulator, 1, 0) == 0x0000); // shade of colour 0 under the reversed BGP
    assert(pixel(*emulator, 0, 40) == 0x1CF2);
}

void test_compatibility_palette_selection() {
    using namespace gb::cgb_compat;
    header info;
    const auto def = select_palettes(info);
    assert(def.combination == 0);
    assert((def.bg == std::array<u16, 4>{0x7FFF, 0x1BEF, 0x6180, 0x0000}));
    assert((def.obj0 == std::array<u16, 4>{0x7FFF, 0x421F, 0x1CF2, 0x0000}));

    // "TETRIS" by Nintendo: checksum $DB -> combination 3 (palette 24).
    const std::string_view tetris = "TETRIS";
    for (std::size_t i = 0; i < tetris.size(); ++i) {
        info.title.at(i) = static_cast<u8>(tetris.at(i));
    }
    info.old_licensee = 0x01;
    const auto t = select_palettes(info);
    assert(title_checksum(info) == 0xDB && t.combination == 3);
    assert((t.bg == std::array<u16, 4>{0x7FFF, 0x03FF, 0x001F, 0x0000}));
    // The same title from another licensee gets the default.
    info.old_licensee = 0x33;
    info.new_licensee_high = '0';
    info.new_licensee_low = '8';
    assert(select_palettes(info).combination == 0);
    info.new_licensee_low = '1';
    assert(select_palettes(info).combination == 3);
}

// DMG hardware keeps a single VRAM bank and ignores CGB registers.
void test_dmg_ignores_cgb_registers() {
    auto emulator = make_emulator(0xC0, emulator_t::model_preference::dmg);
    lcd_off(*emulator);
    auto& bus = emulator->bus();
    bus.write(0x8000, 0x12);
    bus.write(0xFF4F, 1);
    assert(bus.read(0x8000) == 0x12);
    bus.write(0xFF70, 3);
    bus.write(0xD000, 0x34);
    bus.write(0xFF70, 5);
    assert(bus.read(0xD000) == 0x34);
    bus.write(0xFF55, 0x00);
    assert(!bus.cpu_stalled());
    assert(emulator->cpu().snapshot().a == 0x01);
}
} // namespace

int main() {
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
