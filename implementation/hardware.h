#ifndef GB_EMULATOR_HARDWARE_H
#define GB_EMULATOR_HARDWARE_H

// Named Game Boy hardware constants (Core Guidelines ES.45): the memory map,
// I/O register addresses, interrupt bits, LCDC/STAT bits and cartridge
// header offsets, with the names Pan Docs uses. Address ranges are given as
// a start and an exclusive end. Bit masks are `unsigned` so that combining
// them with register values never promotes to a signed type.

#include <cstdint>

namespace gb {

// Clock rates (Pan Docs, "Timing"). The master clock runs at 4.194304 MHz
// (one dot per tick); a frame is 154 lines of 456 dots.
namespace timing {
inline constexpr std::uint32_t master_clock_hz = 4'194'304;
inline constexpr std::uint32_t dots_per_line = 456;
inline constexpr std::uint32_t lines_per_frame = 154;
inline constexpr std::uint32_t dots_per_frame = dots_per_line * lines_per_frame; // 70224
// The CPU's machine cycle (M-cycle) is four master clock ticks (T-cycles)
// at single speed.
inline constexpr unsigned t_cycles_per_m_cycle = 4;
} // namespace timing

// Memory map (Pan Docs, "Memory Map").
namespace memory_map {
inline constexpr std::uint16_t rom_bank0_start = 0x0000;
inline constexpr std::uint16_t rom_bankn_start = 0x4000; // switchable ROM bank
inline constexpr std::uint16_t rom_end = 0x8000;
inline constexpr std::uint16_t vram_start = 0x8000;
inline constexpr std::uint16_t vram_end = 0xA000;
inline constexpr std::uint16_t ext_ram_start = 0xA000; // cartridge RAM
inline constexpr std::uint16_t ext_ram_end = 0xC000;
inline constexpr std::uint16_t wram_start = 0xC000;
inline constexpr std::uint16_t wram_bankn_start = 0xD000; // CGB: switchable bank 1-7
inline constexpr std::uint16_t wram_end = 0xE000;
inline constexpr std::uint16_t echo_start = 0xE000; // mirror of C000-DDFF
inline constexpr std::uint16_t echo_end = 0xFE00;
inline constexpr std::uint16_t oam_start = 0xFE00;
inline constexpr std::uint16_t oam_end = 0xFEA0;
inline constexpr std::uint16_t unusable_start = 0xFEA0;
inline constexpr std::uint16_t unusable_end = 0xFF00;
inline constexpr std::uint16_t io_start = 0xFF00;
inline constexpr std::uint16_t io_end = 0xFF80;
inline constexpr std::uint16_t hram_start = 0xFF80;
inline constexpr std::uint16_t hram_end = 0xFFFF;

inline constexpr std::uint16_t rom_bank_size = 0x4000;
inline constexpr std::uint16_t ext_ram_bank_size = 0x2000;
inline constexpr std::uint16_t vram_bank_size = 0x2000;
inline constexpr std::uint16_t wram_bank_size = 0x1000;
inline constexpr std::uint16_t oam_size = 0xA0;
inline constexpr std::uint16_t hram_size = 0x7F;
inline constexpr std::uint16_t boot_rom_dmg_size = 0x100;
inline constexpr std::uint16_t boot_rom_cgb_size = 0x900;
// Value the CPU reads from unmapped addresses and from memory it cannot
// currently access (open bus).
inline constexpr std::uint8_t open_bus = 0xFF;
} // namespace memory_map

// I/O register addresses (Pan Docs, "Hardware Registers").
namespace io {
inline constexpr std::uint16_t p1 = 0xFF00; // joypad (JOYP)
inline constexpr std::uint16_t sb = 0xFF01; // serial data
inline constexpr std::uint16_t sc = 0xFF02; // serial control
inline constexpr std::uint16_t div = 0xFF04;
inline constexpr std::uint16_t tima = 0xFF05;
inline constexpr std::uint16_t tma = 0xFF06;
inline constexpr std::uint16_t tac = 0xFF07;
inline constexpr std::uint16_t if_ = 0xFF0F; // interrupt flags
inline constexpr std::uint16_t nr10 = 0xFF10;
inline constexpr std::uint16_t nr11 = 0xFF11;
inline constexpr std::uint16_t nr12 = 0xFF12;
inline constexpr std::uint16_t nr13 = 0xFF13;
inline constexpr std::uint16_t nr14 = 0xFF14;
inline constexpr std::uint16_t nr21 = 0xFF16;
inline constexpr std::uint16_t nr22 = 0xFF17;
inline constexpr std::uint16_t nr23 = 0xFF18;
inline constexpr std::uint16_t nr24 = 0xFF19;
inline constexpr std::uint16_t nr30 = 0xFF1A;
inline constexpr std::uint16_t nr31 = 0xFF1B;
inline constexpr std::uint16_t nr32 = 0xFF1C;
inline constexpr std::uint16_t nr33 = 0xFF1D;
inline constexpr std::uint16_t nr34 = 0xFF1E;
inline constexpr std::uint16_t nr41 = 0xFF20;
inline constexpr std::uint16_t nr42 = 0xFF21;
inline constexpr std::uint16_t nr43 = 0xFF22;
inline constexpr std::uint16_t nr44 = 0xFF23;
inline constexpr std::uint16_t nr50 = 0xFF24;
inline constexpr std::uint16_t nr51 = 0xFF25;
inline constexpr std::uint16_t nr52 = 0xFF26;
inline constexpr std::uint16_t wave_ram_start = 0xFF30;
inline constexpr std::uint16_t wave_ram_end = 0xFF40;
inline constexpr std::uint16_t lcdc = 0xFF40;
inline constexpr std::uint16_t stat = 0xFF41;
inline constexpr std::uint16_t scy = 0xFF42;
inline constexpr std::uint16_t scx = 0xFF43;
inline constexpr std::uint16_t ly = 0xFF44;
inline constexpr std::uint16_t lyc = 0xFF45;
inline constexpr std::uint16_t dma = 0xFF46;
inline constexpr std::uint16_t bgp = 0xFF47;
inline constexpr std::uint16_t obp0 = 0xFF48;
inline constexpr std::uint16_t obp1 = 0xFF49;
inline constexpr std::uint16_t wy = 0xFF4A;
inline constexpr std::uint16_t wx = 0xFF4B;
inline constexpr std::uint16_t key0 = 0xFF4C; // CGB: DMG compatibility mode
inline constexpr std::uint16_t key1 = 0xFF4D; // CGB: speed switch
inline constexpr std::uint16_t vbk = 0xFF4F;  // CGB: VRAM bank
inline constexpr std::uint16_t bank = 0xFF50; // boot ROM disable
inline constexpr std::uint16_t hdma1 = 0xFF51;
inline constexpr std::uint16_t hdma2 = 0xFF52;
inline constexpr std::uint16_t hdma3 = 0xFF53;
inline constexpr std::uint16_t hdma4 = 0xFF54;
inline constexpr std::uint16_t hdma5 = 0xFF55;
inline constexpr std::uint16_t rp = 0xFF56;   // CGB: infrared port
inline constexpr std::uint16_t bcps = 0xFF68; // CGB: background palette index
inline constexpr std::uint16_t bcpd = 0xFF69;
inline constexpr std::uint16_t ocps = 0xFF6A; // CGB: object palette index
inline constexpr std::uint16_t ocpd = 0xFF6B;
inline constexpr std::uint16_t opri = 0xFF6C; // CGB: object priority mode
inline constexpr std::uint16_t svbk = 0xFF70; // CGB: WRAM bank
inline constexpr std::uint16_t pcm12 = 0xFF76;
inline constexpr std::uint16_t pcm34 = 0xFF77;
inline constexpr std::uint16_t ie = 0xFFFF; // interrupt enable

// Offset of a register inside the 0xFF00-0xFF7F I/O block.
[[nodiscard]] constexpr std::uint16_t offset(const std::uint16_t address) noexcept {
    return static_cast<std::uint16_t>(address - memory_map::io_start);
}
} // namespace io

// IF/IE bits and the interrupt vectors (Pan Docs, "Interrupts").
namespace irq {
inline constexpr unsigned vblank = 0x01;
inline constexpr unsigned stat = 0x02;
inline constexpr unsigned timer = 0x04;
inline constexpr unsigned serial = 0x08;
inline constexpr unsigned joypad = 0x10;
inline constexpr unsigned all = 0x1F;
inline constexpr std::uint16_t vblank_vector = 0x0040;
inline constexpr std::uint16_t vector_spacing = 8; // each vector is 8 bytes after the previous one
} // namespace irq

// P1/JOYP bits (Pan Docs, "FF00 — P1/JOYP"). The select bits and the button
// lines are active low.
namespace joyp {
inline constexpr unsigned input_mask = 0x0F;     // bits 0-3: button lines (read only)
inline constexpr unsigned select_dpad = 0x10;    // bit 4
inline constexpr unsigned select_buttons = 0x20; // bit 5
inline constexpr unsigned select_mask = select_dpad | select_buttons;
} // namespace joyp

// SC bits (Pan Docs, "FF02 — SC").
namespace sc {
inline constexpr unsigned internal_clock = 0x01;
inline constexpr unsigned clock_speed = 0x02; // CGB: high speed
inline constexpr unsigned transfer_start = 0x80;
} // namespace sc

// TAC bits (Pan Docs, "FF07 — TAC").
namespace tac {
inline constexpr unsigned clock_select = 0x03;
inline constexpr unsigned enable = 0x04;
} // namespace tac

// LCDC bits (Pan Docs, "LCDC").
namespace lcdc {
inline constexpr unsigned bg_enable = 0x01; // CGB: BG/window priority
inline constexpr unsigned obj_enable = 0x02;
inline constexpr unsigned obj_size = 0x04;
inline constexpr unsigned bg_map = 0x08;
inline constexpr unsigned tile_data = 0x10;
inline constexpr unsigned win_enable = 0x20;
inline constexpr unsigned win_map = 0x40;
inline constexpr unsigned lcd_enable = 0x80;
} // namespace lcdc

// STAT bits (Pan Docs, "STAT").
namespace stat {
inline constexpr unsigned mode_mask = 0x03;
inline constexpr unsigned lyc_flag = 0x04;
inline constexpr unsigned mode0_irq = 0x08;
inline constexpr unsigned mode1_irq = 0x10;
inline constexpr unsigned mode2_irq = 0x20;
inline constexpr unsigned lyc_irq = 0x40;
inline constexpr unsigned unused_bits = 0x80; // always reads as 1
} // namespace stat

// PPU modes, as reported in STAT bits 0-1.
namespace ppu_mode {
inline constexpr unsigned hblank = 0;
inline constexpr unsigned vblank = 1;
inline constexpr unsigned oam_scan = 2;
inline constexpr unsigned drawing = 3;
} // namespace ppu_mode

// Cartridge header fields (Pan Docs, "The Cartridge Header").
namespace cart_header {
inline constexpr std::uint16_t entry_point = 0x0100;
inline constexpr std::uint16_t logo = 0x0104;
inline constexpr std::uint16_t logo_end = 0x0134;
inline constexpr std::uint16_t title = 0x0134;
inline constexpr std::uint16_t title_end = 0x0144;
inline constexpr std::uint16_t cgb_flag = 0x0143;
inline constexpr std::uint16_t new_licensee = 0x0144; // two ASCII bytes
inline constexpr std::uint16_t sgb_flag = 0x0146;
inline constexpr std::uint16_t cartridge_type = 0x0147;
inline constexpr std::uint16_t rom_size = 0x0148;
inline constexpr std::uint16_t ram_size = 0x0149;
inline constexpr std::uint16_t destination = 0x014A;
inline constexpr std::uint16_t old_licensee = 0x014B;
inline constexpr std::uint16_t version = 0x014C;
inline constexpr std::uint16_t header_checksum = 0x014D;
inline constexpr std::uint16_t global_checksum = 0x014E; // two bytes, big-endian
inline constexpr std::uint16_t end = 0x0150;
// The header checksum covers 0x0134-0x014C.
inline constexpr std::uint16_t checksum_start = 0x0134;
// Values of the CGB flag byte.
inline constexpr std::uint8_t cgb_flag_compatible = 0x80; // runs on DMG and CGB
inline constexpr std::uint8_t cgb_flag_only = 0xC0;       // requires a CGB
// Old licensee codes (0x014B): Nintendo, and "see the new licensee code".
inline constexpr std::uint8_t old_licensee_nintendo = 0x01;
inline constexpr std::uint8_t old_licensee_use_new = 0x33;
} // namespace cart_header

// Cartridge type codes, header byte 0x0147 (Pan Docs, "The Cartridge Header").
namespace cart_type {
inline constexpr std::uint8_t rom_only = 0x00;
inline constexpr std::uint8_t mbc1 = 0x01;
inline constexpr std::uint8_t mbc1_ram = 0x02;
inline constexpr std::uint8_t mbc1_ram_battery = 0x03;
inline constexpr std::uint8_t mbc2 = 0x05;
inline constexpr std::uint8_t mbc2_battery = 0x06;
inline constexpr std::uint8_t mbc3_timer_battery = 0x0F;
inline constexpr std::uint8_t mbc3_timer_ram_battery = 0x10;
inline constexpr std::uint8_t mbc3 = 0x11;
inline constexpr std::uint8_t mbc3_ram = 0x12;
inline constexpr std::uint8_t mbc3_ram_battery = 0x13;
inline constexpr std::uint8_t mbc5 = 0x19;
inline constexpr std::uint8_t mbc5_ram = 0x1A;
inline constexpr std::uint8_t mbc5_ram_battery = 0x1B;
inline constexpr std::uint8_t rom_ram = 0x08;
inline constexpr std::uint8_t rom_ram_battery = 0x09;
inline constexpr std::uint8_t mbc5_rumble = 0x1C;
inline constexpr std::uint8_t mbc5_rumble_ram = 0x1D;
inline constexpr std::uint8_t mbc5_rumble_ram_battery = 0x1E;
} // namespace cart_type

// ROM size codes, header byte 0x0148: code n means 32 KiB << n.
namespace cart_rom_size {
inline constexpr std::uint8_t kib_32 = 0x00; // two banks, no banking
inline constexpr std::uint8_t kib_64 = 0x01;  // four banks
inline constexpr std::uint8_t kib_128 = 0x02; // eight banks
inline constexpr std::uint8_t kib_256 = 0x03; // sixteen banks
} // namespace cart_rom_size

// RAM size codes, header byte 0x0149.
namespace cart_ram_size {
inline constexpr std::uint8_t none = 0x00;
inline constexpr std::uint8_t kib_8 = 0x02;   // one bank
inline constexpr std::uint8_t kib_32 = 0x03;  // four banks
inline constexpr std::uint8_t kib_128 = 0x04; // sixteen banks
inline constexpr std::uint8_t kib_64 = 0x05;  // eight banks
} // namespace cart_ram_size

// Memory bank controller registers: each is written anywhere in its ROM
// address range (Pan Docs, "MBC1", "MBC3", "MBC5").
namespace mbc {
inline constexpr std::uint16_t ram_enable = 0x0000;   // 0000-1FFF
inline constexpr std::uint16_t rom_bank = 0x2000;     // 2000-3FFF; MBC5: 2000-2FFF, low 8 bits
inline constexpr std::uint16_t mbc5_rom_bank_high = 0x3000; // MBC5: 3000-3FFF, ROM bank bit 8
inline constexpr std::uint16_t ram_bank = 0x4000;     // 4000-5FFF; MBC3: RAM bank or RTC register
inline constexpr std::uint16_t banking_mode = 0x6000; // 6000-7FFF; MBC3: latch clock data
inline constexpr std::uint8_t ram_enable_value = 0x0A; // low nibble 0xA enables RAM
inline constexpr std::uint16_t mbc2_ram_size = 0x200;  // MBC2: 512 x 4-bit internal RAM
} // namespace mbc

// MBC3 real-time clock registers, selected by writing to mbc::ram_bank
// (Pan Docs, "MBC3").
namespace mbc3_rtc {
inline constexpr std::uint8_t seconds = 0x08;
inline constexpr std::uint8_t minutes = 0x09;
inline constexpr std::uint8_t hours = 0x0A;
inline constexpr std::uint8_t day_low = 0x0B;
inline constexpr std::uint8_t day_high = 0x0C;
// Bits of the day-high register.
inline constexpr unsigned day_bit8 = 0x01;
inline constexpr unsigned halt = 0x40;
inline constexpr unsigned day_carry = 0x80;
} // namespace mbc3_rtc

// Flag bits of the CPU's F register (Pan Docs, "CPU Registers and Flags").
namespace cpu_flag {
inline constexpr unsigned z = 0x80; // zero
inline constexpr unsigned n = 0x40; // subtract
inline constexpr unsigned h = 0x20; // half carry
inline constexpr unsigned c = 0x10; // carry
} // namespace cpu_flag

// Tile data and tile maps in VRAM (Pan Docs, "Tile Data", "Tile Maps").
namespace tiles {
inline constexpr unsigned size_px = 8;       // tiles are 8x8 pixels
inline constexpr unsigned bytes_per_row = 2; // two bitplanes per pixel row
inline constexpr unsigned bytes = size_px * bytes_per_row;
inline constexpr unsigned per_bank = 384;    // 0x8000-0x97FF
// LCDC.4 = 1: unsigned tile indices from 0x8000; LCDC.4 = 0: signed tile
// indices relative to 0x9000 ("$8800 method").
inline constexpr std::uint16_t data_unsigned_base = 0x8000;
inline constexpr std::uint16_t data_signed_base = 0x9000;
inline constexpr std::uint16_t map0 = 0x9800;
inline constexpr std::uint16_t map1 = 0x9C00;
inline constexpr unsigned map_size = 32; // tile maps are 32x32 tiles
} // namespace tiles

// Object attribute memory entries (Pan Docs, "Object Attribute Memory").
namespace oam_entry {
inline constexpr unsigned size = 4; // Y, X, tile index, attributes
inline constexpr unsigned y = 0;
inline constexpr unsigned x = 1;
inline constexpr unsigned tile = 2;
inline constexpr unsigned attributes = 3;
inline constexpr unsigned count = 40;
// The Y and X fields store the screen position plus these offsets, so an
// object can be partly or fully off screen at the top and left.
inline constexpr unsigned y_offset = 16;
inline constexpr unsigned x_offset = 8;
} // namespace oam_entry

// The window's left edge is at screen X = WX - 7 (Pan Docs, "WX").
inline constexpr unsigned wx_offset = 7;

// CGB BG map attributes (VRAM bank 1) and OAM attributes share one layout
// (Pan Docs, "BG Map Attributes", "Object Attribute Memory").
namespace tile_attr {
inline constexpr unsigned cgb_palette = 0x07; // CGB palette number
inline constexpr unsigned vram_bank = 0x08;   // tile data from VRAM bank 1
inline constexpr unsigned dmg_palette = 0x10; // OAM only: OBP1 instead of OBP0
inline constexpr unsigned x_flip = 0x20;
inline constexpr unsigned y_flip = 0x40;
inline constexpr unsigned priority = 0x80; // BG/window over objects
} // namespace tile_attr

// CGB palette RAM, reached through BCPS/BCPD and OCPS/OCPD (Pan Docs, "LCD
// Color Palettes (CGB only)").
namespace cgb_palette {
inline constexpr unsigned auto_increment = 0x80; // xCPS bit 7
inline constexpr unsigned index_mask = 0x3F;     // xCPS bits 0-5
inline constexpr unsigned count = 8;             // palettes per RAM
inline constexpr unsigned colors = 4;            // colours per palette
inline constexpr unsigned bytes_per_color = 2;   // RGB555, little-endian
inline constexpr unsigned bytes = colors * bytes_per_color;
} // namespace cgb_palette

// KEY1 bits (Pan Docs, "FF4D — KEY1/SPD").
namespace key1 {
inline constexpr unsigned double_speed = 0x80; // current speed
inline constexpr unsigned switch_armed = 0x01; // STOP performs a speed switch
} // namespace key1

// HDMA5 (Pan Docs, "FF55 — HDMA5").
namespace hdma5 {
inline constexpr unsigned hblank_mode = 0x80; // write: HBlank DMA; read: 1 = not active
inline constexpr unsigned length_mask = 0x7F; // number of blocks minus one
inline constexpr unsigned block_size = 0x10;  // bytes per block
} // namespace hdma5

// Sound register bits (Pan Docs, "Audio Registers").
namespace nr52 {
inline constexpr unsigned audio_on = 0x80;
inline constexpr unsigned ch1_on = 0x01; // read only: channel status
inline constexpr unsigned ch2_on = 0x02;
inline constexpr unsigned ch3_on = 0x04;
inline constexpr unsigned ch4_on = 0x08;
} // namespace nr52
namespace nr51 { // sound panning: bits 0-3 right, bits 4-7 left
inline constexpr unsigned ch1_right = 0x01;
inline constexpr unsigned ch2_right = 0x02;
inline constexpr unsigned ch3_right = 0x04;
inline constexpr unsigned ch4_right = 0x08;
inline constexpr unsigned ch1_left = 0x10;
inline constexpr unsigned ch2_left = 0x20;
inline constexpr unsigned ch3_left = 0x40;
inline constexpr unsigned ch4_left = 0x80;
} // namespace nr51
namespace nrx4 { // NR14, NR24, NR34, NR44
inline constexpr unsigned trigger = 0x80;
inline constexpr unsigned length_enable = 0x40;
inline constexpr unsigned period_high_mask = 0x07; // NR14/24/34: period bits 8-10
} // namespace nrx4
namespace nr30 {
inline constexpr unsigned dac_on = 0x80;
} // namespace nr30

// NR43 (Pan Docs, "Sound Channel 4 — Noise").
namespace nr43 {
inline constexpr unsigned divider_mask = 0x07;  // bits 0-2: clock divider code
inline constexpr unsigned short_mode = 0x08;    // bit 3: 7-bit LFSR
inline constexpr unsigned clock_shift_pos = 4;  // bits 4-7: clock shift
} // namespace nr43

} // namespace gb

#endif
