#include "memory_bus.h"

#include "cgb_compat_palettes.h"

#include <algorithm>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>

namespace gb {
namespace {
using u8 = memory_bus_t::u8;
using u16 = memory_bus_t::u16;

constexpr u8 timer_irq_lead = 2;
// The DIV counter bit whose falling edge clocks TIMA, by TAC clock select
// (Pan Docs, "Timer obscure behaviour"): 4096, 262144, 65536 and 16384 Hz.
constexpr std::array<unsigned, 4> tac_divider_bits{9, 3, 5, 7};
[[nodiscard]] constexpr unsigned tac_divider_bit(const u8 control) noexcept {
    return tac_divider_bits.at(control & tac::clock_select);
}
// TAC bits a CPU write can change.
constexpr unsigned tac_writable = tac::enable | tac::clock_select;

// Register bits that always read as 1 (Pan Docs; Mooneye unused_hwio).
constexpr unsigned p1_unused_bits = 0xC0;
constexpr unsigned sc_unused_bits_dmg = 0x7E;
constexpr unsigned sc_unused_bits_cgb = 0x7C; // bit 1 is the CGB clock speed
constexpr unsigned bank_unused_bits = 0xFE;   // FF50: only bit 0 reads back
constexpr unsigned key1_unused_bits = 0x7E;
constexpr unsigned vbk_unused_bits = 0xFE;
constexpr unsigned palette_index_unused_bits = 0x40; // BCPS/OCPS bit 6
constexpr unsigned opri_unused_bits = 0xFE;
constexpr unsigned svbk_unused_bits = 0xF8;
// RP (FF56): bits 0 (LED) and 6-7 (read enable) are writable; bit 1 (no
// infrared signal received) and the unused bits 2-5 read as 1.
constexpr unsigned rp_writable = 0xC1;
constexpr unsigned rp_read_ones = 0x3E;
// SVBK bits 0-2 select the WRAM bank at D000 (0 selects bank 1).
constexpr unsigned svbk_bank_mask = 0x07;
constexpr u16 power_on_divider = 4; // T-cycles; see memory_bus_t::reset
// STAT: the interrupt source selects are writable; the mode, the LY=LYC
// flag and the unused bit 7 are not.
constexpr unsigned stat_writable = stat::mode0_irq | stat::mode1_irq | stat::mode2_irq | stat::lyc_irq;
constexpr unsigned stat_read_only = stat::unused_bits | stat::lyc_flag | stat::mode_mask;

// The undocumented CGB registers FF72-FF75 (Pan Docs, "Undocumented
// registers"): FF72/FF73 are plain R/W, FF74 is R/W in CGB mode only and
// only bits 4-6 of FF75 exist.
constexpr u16 undocumented_registers = 0xFF72;
constexpr unsigned ff75_writable = 0x70;
constexpr unsigned ff75_unused_bits = 0x8F;

// T-cycles between a write to DMA (FF46) and the start of the OAM DMA
// transfer.
constexpr u8 oam_dma_start_delay = 8;
// Serial transfer clock: one bit every 512 T-cycles (8192 Hz), or every 16
// T-cycles with the CGB high-speed clock (262144 Hz) (Pan Docs, "Serial
// Data Transfer").
// The internal serial clock is divided from the system counter (DIV's
// 16-bit internal counter): one bit shifts per 512 T-cycles (8192 Hz), or
// per 16 T-cycles with the CGB fast clock. Its edges therefore align with
// the reset time, not with the SC write (Mooneye boot_sclk_align).
constexpr unsigned serial_bit_period = 512;
constexpr unsigned serial_bit_period_fast = 16;
// The DMG OAM corruption bug works on rows of 8 bytes (4 words).
constexpr std::size_t oam_row_bytes = 8;
constexpr std::size_t oam_rows = memory_map::oam_size / oam_row_bytes;
// CGB-D: FEC0-FEFF all alias the 16 bytes at FEF0-FEFF (SameBoy).
constexpr unsigned cgb_fea0_mirror_start = 0xFEC0;
constexpr unsigned cgb_fea0_mirror_target = 0xFEF0;
constexpr unsigned cgb_fea0_mirror_size = memory_map::unusable_end - cgb_fea0_mirror_target;
// VRAM DMA addresses are 16-byte aligned: the low 4 bits of HDMA2/HDMA4 are
// ignored.
constexpr unsigned hdma_alignment_mask = ~(hdma5::block_size - 1u);
// SameBoy forces VRAM DMA sources from E000 up to F000-FFFF.
constexpr unsigned hdma_high_source_bits = 0xF000;
// Palette RAM colour written by the CGB boot ROM in CGB mode.
constexpr u16 rgb555_white = 0x7FFF;

// The CGB boot ROM is mapped at 0000-00FF and 0200-08FF; the cartridge
// header area 0100-01FF stays visible.
constexpr u16 cgb_boot_rom_gap_start = 0x0100;
constexpr u16 cgb_boot_rom_gap_end = 0x0200;
[[nodiscard]] constexpr bool boot_rom_maps(const std::size_t boot_rom_size, const u16 address) noexcept {
    return address < boot_rom_size &&
           (boot_rom_size == memory_map::boot_rom_dmg_size || address < cgb_boot_rom_gap_start ||
            address >= cgb_boot_rom_gap_end);
}

// APU registers NR10-NR52 and wave RAM.
[[nodiscard]] constexpr bool apu_register(const u16 address) noexcept {
    return (address >= io::nr10 && address <= io::nr52) ||
           (address >= io::wave_ram_start && address < io::wave_ram_end);
}

// I/O addresses with no register on a DMG: reads return $FF and writes are
// ignored. On a CGB, read_cgb_io/write_cgb_io handle FF4C-FF7F instead.
struct address_range {
    u16 start;
    u16 end; // exclusive
};
constexpr std::array unmapped_io_ranges{
    address_range{static_cast<u16>(io::sc + 1), io::div},
    address_range{static_cast<u16>(io::tac + 1), io::if_},
    address_range{static_cast<u16>(io::nr14 + 1), io::nr21},
    address_range{static_cast<u16>(io::nr34 + 1), io::nr41},
    address_range{static_cast<u16>(io::nr52 + 1), io::wave_ram_start},
    address_range{io::key0, memory_map::io_end},
};
[[nodiscard]] constexpr bool unmapped_io(const u16 address) noexcept {
    return address != io::bank &&
           std::ranges::any_of(unmapped_io_ranges, [address](const address_range& range) {
               return address >= range.start && address < range.end;
           });
}

// Register values the boot ROMs leave behind, for when no boot ROM image is
// run (Pan Docs, "Power Up Sequence").
struct register_value {
    u16 address;
    u8 value;
};
// The boot ROMs leave SC, DMA, OBP0 and OBP1 alone: they keep their power-on
// value of 0 (SC reads $7E on a DMG and in compatibility mode, $7C in CGB
// mode). The sound registers and DIV follow from boot_timing.h.
constexpr std::array dmg_post_boot_registers{
    register_value{io::lcdc, lcdc::lcd_enable | lcdc::tile_data | lcdc::bg_enable},
    register_value{io::bgp, 0xFC},
    register_value{io::if_, irq::vblank},
};
constexpr u8 dmg_boot_bank_write = 0x01;
constexpr u8 cgb_boot_bank_write = 0x11;
// The CGB boot ROM fills the wave RAM with alternating $00 and $FF bytes.
constexpr u8 cgb_boot_wave_odd_byte = 0xFF;
// The CGB boot ROM clears the tile map at $98A0-$99CF with a general-purpose
// VRAM DMA from $D300, which leaves the source and destination registers
// pointing past the transfer.
constexpr u16 cgb_boot_hdma_source = 0xD430;
constexpr u16 cgb_boot_hdma_dest = 0x99D0;

// The DMG boot ROM's logo in VRAM (see load_post_boot_vram).
constexpr std::size_t first_logo_tile = 1;
constexpr std::size_t logo_tiles_per_row = 12;
constexpr u8 registered_tile = 25; // the (R) glyph
constexpr std::size_t logo_map_row0 = 0x9904 - memory_map::vram_start;
constexpr std::size_t logo_map_row1 = 0x9924 - memory_map::vram_start;
// The tile map area the CGB boot ROM clears.
constexpr std::size_t cgb_boot_cleared_map_start = 0x98A0 - memory_map::vram_start;
constexpr std::size_t cgb_boot_cleared_map_end = 0x99D0 - memory_map::vram_start;
} // namespace

memory_bus_t::memory_bus_t(std::unique_ptr<cartridge_t> cartridge) noexcept
    : cartridge_(std::move(cartridge)) {}

void memory_bus_t::insert_cartridge(std::unique_ptr<cartridge_t> cartridge) noexcept {
    cartridge_ = std::move(cartridge);
}

void memory_bus_t::reset(const bool boot_rom) noexcept {
    vram_.fill(0);
    wram_.fill(0);
    oam_.fill(0);
    io_.fill(0);
    hram_.fill(0);
    interrupt_enable_ = 0;
    divider_ = 0;
    timer_reload_delay_ = 0;
    timer_reloaded_this_cycle_ = false;
    dma_source_ = 0;
    dma_pending_source_ = 0;
    dma_index_ = memory_map::oam_size;
    dma_phase_ = 0;
    dma_startup_delay_ = 0;
    dma_pending_ = false;
    serial_active_ = false;
    serial_bits_ = 0;
    joypad_state_ = joypad_released;
    serial_output_.clear();
    apu_.set_cgb(cgb_hardware());
    apu_.reset();
    ppu_mode_ = 0;
    lcd_enabled_ = false;
    oam_write_blocked_ = false;
    vram_write_blocked_ = false;
    stat_write_glitch_ = false;
    ppu_write_count_ = 0;
    key1_ = 0;
    double_speed_ = false;
    speed_switch_pause_ = 0;
    cpu_halted_ = false;
    vram_bank_ = 0;
    wram_bank_ = 1;
    svbk_ = 0;
    cgb_fea0_.fill(0);
    hdma_gdma_continue_ = false;
    opri_ = 0;
    bcps_ = 0;
    ocps_ = 0;
    bg_cram_.fill(0);
    obj_cram_.fill(0);
    undocumented_.fill(0);
    rp_ = 0;
    hdma_source_ = 0;
    hdma_dest_ = 0;
    hdma_length_ = hdma5::length_mask;
    hdma_hblank_mode_ = false;
    hdma_active_ = false;
    hdma_requested_ = false;
    hdma_request_delay_ = 0;
    hdma_stall_ = 0;
    hdma_elapsed_ = 0;
    hdma_bytes_left_ = 0;
    // KEY0 starts at 0 (CGB mode); the CGB boot ROM writes the cartridge's
    // CGB flag or $04 (DMG compatibility mode) before it unmaps itself.
    key0_ = 0;
    boot_enabled = boot_rom && !boot_rom_.empty();
    if (boot_enabled) {
        // Power-on phase of the internal divider. Measured with Mooneye's
        // boot_div tests on the DMG0, DMG, MGB, CGB0, CGB and CGB E boot ROMs:
        // all of them need the counter one M-cycle ahead of a zero start
        // (DIV at $0100 is then $18 / $AB as in Pan Docs, "Power Up Sequence").
        divider_ = power_on_divider;
        io_.at(io::offset(io::div)) = high_byte(divider_);
    }
    if (!boot_enabled && cgb_hardware()) {
        const unsigned flag = cartridge_ ? cartridge_->read(cart_header::cgb_flag) : 0u;
        key0_ = static_cast<u8>((flag & cart_header::cgb_flag_compatible) != 0 ? flag : key0_dmg_compat);
    }
    if (!boot_enabled) {
        // Register values after the boot ROM has handed control to the
        // cartridge at 0x0100.
        for (const auto& [address, value] : dmg_post_boot_registers) {
            io_.at(io::offset(address)) = value;
        }
        // The boot ROM unmaps itself by writing $01 (DMG) or $11 (CGB) to BANK.
        io_.at(io::offset(io::bank)) = cgb_hardware() ? cgb_boot_bank_write : dmg_boot_bank_write;
        // The divider and the sound unit have run since power-on; the PPU's
        // position is set by the emulator (emulator_t::reset).
        const auto handoff = post_boot_handoff();
        divider_ = static_cast<u16>(power_on_divider + handoff.cycles);
        io_.at(io::offset(io::div)) = high_byte(divider_);
        apu_.load_post_boot_state(handoff.apu_on, handoff.chime, handoff.cycles);
        load_post_boot_vram();
        if (cgb_hardware()) {
            load_post_boot_cgb_state();
        }
    }
}

boot_timing::handoff memory_bus_t::post_boot_handoff() const noexcept {
    if (!cgb_hardware()) {
        return boot_timing::dmg();
    }
    return boot_timing::cgb(cartridge_ ? cgb_compat::header_info(*cartridge_) : cgb_compat::header{}, cgb_mode());
}

// VRAM contents left behind by the DMG boot ROM, which this emulator skips
// when no boot ROM image is supplied. The boot ROM decompresses the 48-byte
// logo of the cartridge header (0x0104-0x0133) into tiles 1-24 at 0x8010:
// every nibble becomes one byte with each bit doubled, written to two
// consecutive tile rows (bitplane 0 only). It copies the (R) glyph into tile
// 25 at 0x8190 and writes the tile map rows at 0x9904 (tiles 1-12, then tile
// 25 at 0x9910) and 0x9924 (tiles 13-24). Games and test ROMs (e.g. the
// Mealybug Tearoom tests, which use tile 25 as an object) can observe it.
void memory_bus_t::load_post_boot_vram() noexcept {
    if (!cartridge_) {
        return;
    }
    std::size_t out = first_logo_tile * tiles::bytes;
    const auto expand = [](unsigned nibble) noexcept {
        unsigned result = 0;
        for (unsigned bit = 0; bit < 4; ++bit) {
            if ((nibble & (1u << bit)) != 0) {
                result |= 3u << (bit * 2u);
            }
        }
        return static_cast<u8>(result);
    };
    for (u16 address = cart_header::logo; address < cart_header::logo_end; ++address) {
        const unsigned value = cartridge_->read(address);
        for (const unsigned nibble : {value >> 4u, value & 0x0Fu}) {
            const u8 row = expand(nibble);
            vram_.at(out) = row;
            vram_.at(out + 2) = row;
            out += 4;
        }
    }
    constexpr std::array<u8, 8> registered_glyph{0x3C, 0x42, 0xB9, 0xA5, 0xB9, 0xA5, 0x42, 0x3C};
    for (std::size_t i = 0; i < registered_glyph.size(); ++i) {
        vram_.at((std::size_t{registered_tile} * tiles::bytes) + (i * tiles::bytes_per_row)) = registered_glyph.at(i);
    }
    for (std::size_t column = 0; column < logo_tiles_per_row; ++column) {
        vram_.at(logo_map_row0 + column) = static_cast<u8>(first_logo_tile + column);
        vram_.at(logo_map_row1 + column) = static_cast<u8>(first_logo_tile + logo_tiles_per_row + column);
    }
    vram_.at(logo_map_row0 + logo_tiles_per_row) = registered_tile;
}

// State the CGB boot ROM leaves behind when it is skipped. CGB mode: all BG
// colours white. DMG compatibility mode: OPRI = 1 (X-coordinate object
// priority) and the compatibility palettes chosen from the cartridge header
// (cgb_compat_palettes.h).
void memory_bus_t::load_post_boot_cgb_state() noexcept {
    for (unsigned i = 0; i < io::wave_ram_end - io::wave_ram_start; ++i) {
        apu_.write(static_cast<u16>(io::wave_ram_start + i), (i & 1u) != 0 ? cgb_boot_wave_odd_byte : u8{0});
    }
    hdma_source_ = cgb_boot_hdma_source;
    hdma_dest_ = cgb_boot_hdma_dest;
    // Every BG colour is white after the boot ROM's fade; in compatibility
    // mode palette 0 then receives the chosen BG palette.
    for (std::size_t i = 0; i < bg_cram_.size(); i += cgb_palette::bytes_per_color) {
        bg_cram_.at(i) = low_byte(rgb555_white);
        bg_cram_.at(i + 1) = high_byte(rgb555_white);
    }
    const auto palettes = cgb_compat::select_palettes(cartridge_ ? cgb_compat::header_info(*cartridge_)
                                                                 : cgb_compat::header{});
    // The CGB boot ROM keeps the logo tiles but clears the tile map (bank 0
    // $98A0-$99CF) and bank 1 with GDMA from zeroed WRAM; only games flagged
    // in its compatibility table get the DMG logo tile map back.
    if (cgb_mode() || !palettes.needs_logo_tilemap) {
        std::ranges::fill(std::span(vram_).subspan(cgb_boot_cleared_map_start,
                                                     cgb_boot_cleared_map_end - cgb_boot_cleared_map_start), u8{0});
    }
    if (cgb_mode()) {
        opri_ = 0;
        bcps_ = cgb_palette::auto_increment; // auto-increment, index wrapped back to 0 (reads $C0)
        // One byte written through OCPD with auto-increment (reads $C1).
        ocps_ = cgb_palette::auto_increment | 1u;
        return;
    }
    // In compatibility mode the boot ROM leaves both button groups
    // deselected after reading the buttons for a manual palette choice.
    io_.at(io::offset(io::p1)) = joyp::select_mask;
    opri_ = 1;
    // The index registers point past the uploaded palettes: one BG palette
    // and two object palettes. BCPS reads $C8 after the upload, OCPS $D0.
    bcps_ = cgb_palette::auto_increment | cgb_palette::bytes;
    ocps_ = cgb_palette::auto_increment | (2u * cgb_palette::bytes);
    for (unsigned color = 0; color < cgb_palette::colors; ++color) {
        const auto put = [](std::array<u8, cram_size>& ram, unsigned palette, unsigned c, u16 value) {
            const unsigned index = (palette * cgb_palette::bytes) + (c * cgb_palette::bytes_per_color);
            ram.at(index) = low_byte(value);
            ram.at(index + 1u) = high_byte(value);
        };
        put(bg_cram_, 0, color, palettes.bg.at(color));
        put(obj_cram_, 0, color, palettes.obj0.at(color));
        put(obj_cram_, 1, color, palettes.obj1.at(color));
    }
}

void memory_bus_t::set_boot_rom(std::vector<u8> boot_rom) {
    if (boot_rom.size() != memory_map::boot_rom_dmg_size && boot_rom.size() != memory_map::boot_rom_cgb_size) {
        throw std::invalid_argument("DMG boot ROM must be 256 bytes or CGB boot ROM 2304 bytes");
    }
    boot_rom_ = std::move(boot_rom);
    boot_enabled = true;
}

void memory_bus_t::disable_boot_rom() noexcept {
    boot_enabled = false;
}

memory_bus_t::u8 memory_bus_t::read_io(const u16 address) const noexcept {
    if (apu_register(address)) {
        return apu_.read(address);
    }
    if (address == io::p1) {
        // The selected button groups pull their (active low) lines down.
        const unsigned select = static_cast<unsigned>(io_.at(io::offset(io::p1))) & joyp::select_mask;
        unsigned lines = joyp::input_mask;
        if ((select & joyp::select_dpad) == 0) {
            lines &= static_cast<unsigned>(joypad_state_);
        }
        if ((select & joyp::select_buttons) == 0) {
            lines &= static_cast<unsigned>(joypad_state_) >> 4u;
        }
        return static_cast<u8>(p1_unused_bits | select | (lines & joyp::input_mask));
    }
    if (address == io::sc) {
        // CGB: bit 1 is the clock speed select (reads 1 in compatibility
        // mode, where it is forced on).
        const unsigned sc_value = io_.at(io::offset(io::sc));
        if (cgb_hardware()) {
            return static_cast<u8>(sc_value | sc_unused_bits_cgb | (cgb_mode() ? 0u : sc::clock_speed));
        }
        return static_cast<u8>(sc_value | sc_unused_bits_dmg);
    }
    if (address == io::div) {
        return io_.at(io::offset(io::div));
    }
    if (address == io::tac) {
        return static_cast<u8>(static_cast<unsigned>(io_.at(io::offset(io::tac))) | ~tac_writable);
    }
    if (address == io::if_) {
        return static_cast<u8>(static_cast<unsigned>(io_.at(io::offset(io::if_))) | ~irq::all);
    }
    if (address == io::stat) {
        return static_cast<u8>(static_cast<unsigned>(io_.at(io::offset(io::stat))) | stat::unused_bits);
    }
    if (address == io::bank) {
        // Only bit 0 (boot ROM unmapped) is readable (SameBoy: $FE | bit 0;
        // Mooneye unused_hwio expects $FF after boot).
        return static_cast<u8>(bank_unused_bits | (boot_enabled ? 0u : 1u));
    }
    if (cgb_hardware() && address >= io::key0 && address < memory_map::io_end) {
        return read_cgb_io(address);
    }
    if (unmapped_io(address)) {
        return memory_map::open_bus;
    }
    return io_.at(io::offset(address));
}

void memory_bus_t::write_io(const u16 address, const u8 value) noexcept {
    if (apu_register(address)) {
        apu_.write(address, value);
        return;
    }
    if (address == io::p1) {
        const u8 old = read_io(address);
        io_.at(io::offset(io::p1)) = static_cast<u8>(static_cast<unsigned>(value) & joyp::select_mask);
        joypad_interrupt_if_needed(old, read_io(address));
        return;
    }
    if (address == io::div) {
        const u8 control = io_.at(io::offset(io::tac));
        const unsigned bit = tac_divider_bit(control);
        const bool old_input = (divider_ & (1u << bit)) != 0;
        divider_ = 0;
        io_.at(io::offset(io::div)) = 0;
        if (old_input && (static_cast<unsigned>(io_.at(io::offset(io::tac))) & tac::enable) != 0) {
            timer_increment();
        }
        return;
    }
    if (address == io::lcdc || address == io::scy || address == io::scx ||
        (address >= io::bgp && address <= io::wx)) {
        io_.at(io::offset(address)) = value;
        // Without a PPU draining the queue the oldest entry is dropped.
        if (ppu_write_count_ == ppu_writes_.size()) {
            // std::ranges::shift_left is missing from libstdc++ 15 (the minimum).
            std::shift_left(ppu_writes_.begin(), ppu_writes_.end(), 1); // NOLINT(modernize-use-ranges)
            --ppu_write_count_;
        }
        ppu_writes_.at(ppu_write_count_++) = {static_cast<u8>(io::offset(address)), value};
        return;
    }
    if (address == io::stat) {
        u8& stat_value = io_.at(io::offset(io::stat));
        stat_value = static_cast<u8>((static_cast<unsigned>(stat_value) & stat_read_only) |
                                     (static_cast<unsigned>(value) & stat_writable));
        stat_write_glitch_ = true;
        return;
    }
    if (address == io::ly) {
        return;
    }
    if (address == io::tima) {
        if (timer_reloaded_this_cycle_) {
            return;
        }
        io_.at(io::offset(io::tima)) = value;
        timer_reload_delay_ = 0;
        return;
    }
    if (address == io::tma) {
        io_.at(io::offset(io::tma)) = value;
        if (timer_reloaded_this_cycle_) {
            io_.at(io::offset(io::tima)) = value;
        }
        return;
    }
    if (address == io::tac) {
        u8& control = io_.at(io::offset(io::tac));
        const auto old_tac = control;
        const bool old_input =
            (old_tac & tac::enable) != 0 && (divider_ & (1u << tac_divider_bit(old_tac))) != 0;
        control = static_cast<u8>(static_cast<unsigned>(value) & tac_writable);
        const bool new_input =
            (static_cast<unsigned>(control) & tac::enable) != 0 && (divider_ & (1u << tac_divider_bit(control))) != 0;
        if (old_input && !new_input) {
            timer_increment();
        }
        return;
    }
    if (address == io::if_) {
        io_.at(io::offset(io::if_)) = static_cast<u8>(static_cast<unsigned>(value) & irq::all);
        return;
    }
    if (address == io::sb) {
        io_.at(io::offset(io::sb)) = value;
        return;
    }
    if (address == io::sc) {
        io_.at(io::offset(io::sc)) = value;
        if ((static_cast<unsigned>(value) & sc::transfer_start) != 0) {
            serial_active_ = (static_cast<unsigned>(value) & sc::internal_clock) != 0; // External clock transfers need a link partner.
            serial_bits_ = 0;
        }
        return;
    }
    if (address == io::bank) {
        io_.at(io::offset(io::bank)) = value;
        if (value != 0) {
            boot_enabled = false;
        }
        return;
    }
    if (address == io::dma) {
        io_.at(io::offset(io::dma)) = value;
        dma_pending_source_ = make_u16(value, 0); // source = value * $100
        dma_startup_delay_ = oam_dma_start_delay;
        dma_pending_ = true;
        return;
    }
    if (cgb_hardware() && address >= io::key0 && address < memory_map::io_end && address != io::bank) {
        write_cgb_io(address, value);
        return;
    }
    if (unmapped_io(address)) {
        return;
    }
    io_.at(io::offset(address)) = value;
}

memory_bus_t::u8 memory_bus_t::read(const u16 address) noexcept {
    const u8 value = read_memory(address);
    if (access_observer_) {
        access_observer_(address, value, false);
    }
    return value;
}

memory_bus_t::u8 memory_bus_t::read_memory(const u16 address) noexcept {
    // OAM DMA owns OAM and its source bus. The CPU may continue using the
    // other source bus; this is observable when DMA sources from VRAM.
    if (dma_active() && dma_blocks_cpu_address(address)) {
        return memory_map::open_bus;
    }
    if (oam_scan_hits(address)) {
        // The DMG OAM corruption bug: reading the OAM address range while the
        // PPU scans OAM corrupts the row that is being scanned.
        apply_oam_read_corruption();
        return memory_map::open_bus;
    }
    if (lcd_enabled_ && ppu_mode_ == gb::ppu_mode::drawing && address >= memory_map::vram_start &&
        address < memory_map::vram_end) {
        return memory_map::open_bus;
    }
    if (lcd_enabled_ && ppu_mode_ >= gb::ppu_mode::oam_scan && ppu_mode_ <= gb::ppu_mode::drawing &&
        address >= memory_map::oam_start &&
        address < (cgb_hardware() ? memory_map::unusable_end : memory_map::oam_end)) {
        return memory_map::open_bus;
    }
    if (boot_enabled && boot_rom_maps(boot_rom_.size(), address)) {
        return boot_rom_.at(address);
    }
    if (address < memory_map::rom_end || (address >= memory_map::ext_ram_start && address < memory_map::ext_ram_end)) {
        if (cartridge_) {
            return cartridge_->read(address);
        }
        return address < memory_map::rom_end ? test_rom_.at(address) : memory_map::open_bus;
    }
    if (address < memory_map::vram_end) {
        return vram_.at((vram_bank_ * vram_bank_size) + (address - unsigned{memory_map::vram_start}));
    }
    if (address < memory_map::echo_end) {
        return wram_.at(wram_offset(address));
    }
    if (address < memory_map::oam_end) {
        return oam_.at(address - unsigned{memory_map::oam_start});
    }
    if (address < memory_map::unusable_end) {
        return cgb_hardware() ? cgb_fea0_.at(fea0_index(address)) : memory_map::open_bus;
    }
    if (address < memory_map::io_end) {
        return read_io(address);
    }
    if (address < memory_map::hram_end) {
        return hram_.at(address - unsigned{memory_map::hram_start});
    }
    return interrupt_enable_;
}

// CGB-D: FEA0-FEFF is RAM; addresses from $FEC0 alias $FEF0-$FEFF (SameBoy;
// other CGB revisions differ).
std::size_t memory_bus_t::fea0_index(const u16 address) noexcept {
    const unsigned mirrored = address >= cgb_fea0_mirror_start
                                  ? cgb_fea0_mirror_target + (address % cgb_fea0_mirror_size)
                                  : unsigned{address};
    return mirrored - memory_map::unusable_start;
}

void memory_bus_t::write(const u16 address, const u8 value) noexcept {
    write_memory(address, value);
    if (access_observer_) {
        access_observer_(address, value, true);
    }
}

void memory_bus_t::write_memory(const u16 address, const u8 value) noexcept {
    const bool restarts_oam_dma = address == io::dma;
    if (dma_active() && dma_blocks_cpu_address(address) && !restarts_oam_dma) {
        return;
    }
    if (oam_scan_hits(address)) {
        // The DMG OAM corruption bug: writing the OAM address range while the
        // PPU scans OAM corrupts the row that is being scanned. The write
        // itself is dropped, as it is during the OAM scan.
        apply_oam_write_corruption();
        return;
    }
    if (lcd_enabled_ && vram_write_blocked_ && address >= memory_map::vram_start && address < memory_map::vram_end) {
        return;
    }
    if (lcd_enabled_ && oam_write_blocked_ && address >= memory_map::oam_start &&
        address < (cgb_hardware() ? memory_map::unusable_end : memory_map::oam_end)) {
        return;
    }
    if (address < memory_map::rom_end || (address >= memory_map::ext_ram_start && address < memory_map::ext_ram_end)) {
        if (cartridge_) {
            cartridge_->write(address, value);
        } else if (address < memory_map::rom_end) {
            test_rom_.at(address) = value;
        }
        return;
    }
    if (address < memory_map::vram_end) {
        vram_.at((vram_bank_ * vram_bank_size) + (address - unsigned{memory_map::vram_start})) = value;
        return;
    }
    if (address < memory_map::echo_end) {
        wram_.at(wram_offset(address)) = value;
        return;
    }
    if (address < memory_map::oam_end) {
        oam_.at(address - unsigned{memory_map::oam_start}) = value;
        return;
    }
    if (address < memory_map::unusable_end) {
        if (cgb_hardware()) {
            cgb_fea0_.at(fea0_index(address)) = value;
        }
        return;
    }
    if (address < memory_map::io_end) {
        write_io(address, value);
        return;
    }
    if (address < memory_map::hram_end) {
        hram_.at(address - unsigned{memory_map::hram_start}) = value;
        return;
    }
    interrupt_enable_ = value;
}

// The DMG OAM corruption bug.
//
// The PPU reads OAM in rows of eight bytes during the OAM scan, one row per
// machine cycle. A CPU access to the OAM address range while that scan is
// running corrupts the row that is being read: the first word of the row is
// replaced by a bitwise combination of the words around it, and the rest of
// the row is copied from the preceding row. OAM uses a 16-bit data bus, so
// every operation works on 16-bit words.
bool memory_bus_t::oam_scan_hits(const u16 address) const noexcept {
    // The CGB has no OAM corruption bug (Pan Docs; SameBoy).
    return !cgb_hardware() && lcd_enabled_ && oam_scan_row_ != no_oam_scan_row &&
           address >= memory_map::oam_start && address < memory_map::unusable_end;
}

memory_bus_t::u16 memory_bus_t::oam_word(const std::size_t row, const unsigned index) const noexcept {
    const std::size_t offset = (row * oam_row_bytes) + (static_cast<std::size_t>(index) * 2u);
    return make_u16(oam_.at(offset + 1u), oam_.at(offset));
}

void memory_bus_t::set_oam_word(const std::size_t row, const unsigned index,
                                 const u16 value) noexcept {
    const std::size_t offset = (row * oam_row_bytes) + (static_cast<std::size_t>(index) * 2u);
    oam_.at(offset) = low_byte(value);
    oam_.at(offset + 1u) = high_byte(value);
}

// A write corrupts the row that is being scanned: the first word of the row
// becomes ((a ^ c) & (b ^ c)) ^ c, where a is the original first word of the
// row, b is the first word of the preceding row and c is the third word of
// the preceding row. The last three words are copied from the preceding row.
// The first row holds the first two objects and is never affected.
void memory_bus_t::apply_oam_write_corruption() noexcept {
    const std::size_t row = oam_scan_row_;
    if (row == 0) {
        return;
    }
    const unsigned a = oam_word(row, 0);
    const unsigned b = oam_word(row - 1, 0);
    const unsigned c = oam_word(row - 1, 2);
    set_oam_word(row, 0, static_cast<u16>(((a ^ c) & (b ^ c)) ^ c));
    for (unsigned index = 1; index < 4; ++index) {
        set_oam_word(row, index, oam_word(row - 1, index));
    }
}

// A read corrupts the row that is being scanned in the same way as a write,
// except that the first word of the row becomes b | (a & c).
void memory_bus_t::apply_oam_read_corruption() noexcept {
    const std::size_t row = oam_scan_row_;
    if (row == 0) {
        return;
    }
    const unsigned a = oam_word(row, 0);
    const unsigned b = oam_word(row - 1, 0);
    const unsigned c = oam_word(row - 1, 2);
    set_oam_word(row, 0, static_cast<u16>(b | (a & c)));
    for (unsigned index = 1; index < 4; ++index) {
        set_oam_word(row, index, oam_word(row - 1, index));
    }
}

// A read that shares its machine cycle with an increment/decrement unit
// access triggers both a read and a write in the same machine cycle. The
// first word of the preceding row is then replaced by
// (b & (a | c | d)) | (a & c & d), where a is the first word of the row two
// rows before the scanned row, b is the first word of the preceding row, c is
// the first word of the scanned row and d is the third word of the preceding
// row. The corrupted preceding row is then copied to the scanned row and to
// the row two rows before it, and a plain read corruption is applied on top.
void memory_bus_t::apply_oam_read_idu_corruption() noexcept {
    const std::size_t row = oam_scan_row_;
    if (row >= 4 && row < oam_rows - 1) {
        const unsigned a = oam_word(row - 2, 0);
        const unsigned b = oam_word(row - 1, 0);
        const unsigned c = oam_word(row, 0);
        const unsigned d = oam_word(row - 1, 2);
        set_oam_word(row - 1, 0, static_cast<u16>((b & (a | c | d)) | (a & c & d)));
        for (unsigned index = 0; index < 4; ++index) {
            const u16 word = oam_word(row - 1, index);
            set_oam_word(row, index, word);
            set_oam_word(row - 2, index, word);
        }
    }
    apply_oam_read_corruption();
}

memory_bus_t::u8 memory_bus_t::oam_bug_read(const u16 address) noexcept {
    if (!oam_scan_hits(address)) {
        return read(address);
    }
    apply_oam_read_idu_corruption();
    return memory_map::open_bus;
}

void memory_bus_t::oam_bug_write(const u16 address, const u8 value) noexcept {
    if (!oam_scan_hits(address)) {
        write(address, value);
        return;
    }
    // A write that shares its machine cycle with an increment/decrement unit
    // access behaves like a single write.
    apply_oam_write_corruption();
}

void memory_bus_t::oam_bug_idu(const u16 address) noexcept {
    if (!oam_scan_hits(address)) {
        return;
    }
    apply_oam_write_corruption();
}

bool memory_bus_t::dma_blocks_cpu_address(const u16 address) const noexcept {
    if (address >= memory_map::oam_start && address < memory_map::oam_end) {
        return true;
    }

    const bool dma_uses_video_bus = dma_source_ >= memory_map::vram_start && dma_source_ < memory_map::vram_end;
    if (dma_uses_video_bus) {
        return address >= memory_map::vram_start && address < memory_map::vram_end;
    }

    // Cartridge ROM/RAM and WRAM (including echo RAM) share the external bus.
    return address < memory_map::rom_end || (address >= memory_map::ext_ram_start && address < memory_map::echo_end);
}

memory_bus_t::u16 memory_bus_t::read_u16(const u16 address) noexcept {
    // Two statements so the reads happen low byte first, like write_u16: a
    // read can corrupt OAM and is reported to the access observer, so the
    // order is observable (the operands of one `|` are unsequenced).
    const u8 low = read(address);
    const u8 high = read(static_cast<u16>(address + 1));
    return make_u16(high, low);
}

void memory_bus_t::write_u16(const u16 address, const u16 value) noexcept {
    write(address, static_cast<u8>(value));
    write(static_cast<u16>(address + 1), high_byte(value));
}

memory_bus_t::u8 memory_bus_t::read_unrestricted(const u16 address) const noexcept {
    if (boot_enabled && boot_rom_maps(boot_rom_.size(), address)) {
        return boot_rom_.at(address);
    }
    if (address < memory_map::rom_end || (address >= memory_map::ext_ram_start && address < memory_map::ext_ram_end)) {
        if (cartridge_) {
            return cartridge_->read(address);
        }
        return address < memory_map::rom_end ? test_rom_.at(address) : memory_map::open_bus;
    }
    if (address < memory_map::vram_end) {
        return vram_.at((vram_bank_ * vram_bank_size) + (address - unsigned{memory_map::vram_start}));
    }
    if (address < memory_map::echo_end) {
        return wram_.at(wram_offset(address));
    }
    if (address < memory_map::oam_end) {
        return oam_.at(address - unsigned{memory_map::oam_start});
    }
    if (address < memory_map::unusable_end) {
        return memory_map::open_bus;
    }
    if (address < memory_map::io_end) {
        return read_io(address);
    }
    if (address < memory_map::hram_end) {
        return hram_.at(address - unsigned{memory_map::hram_start});
    }
    return interrupt_enable_;
}

memory_bus_t::u8 memory_bus_t::read_ppu(const u16 address) const noexcept {
    if (address == io::lcdc || address == io::stat || address == io::ly || address == io::lyc) {
        return io_.at(io::offset(address));
    }
    return read_unrestricted(address);
}

void memory_bus_t::write_unrestricted(const u16 address, const u8 value) noexcept {
    if (address < memory_map::rom_end || (address >= memory_map::ext_ram_start && address < memory_map::ext_ram_end)) {
        if (cartridge_) {
            cartridge_->write(address, value);
        } else if (address < memory_map::rom_end) {
            test_rom_.at(address) = value;
        }
        return;
    }
    if (address < memory_map::vram_end) {
        vram_.at((vram_bank_ * vram_bank_size) + (address - unsigned{memory_map::vram_start})) = value;
    } else if (address < memory_map::echo_end) {
        wram_.at(wram_offset(address)) = value;
    } else if (address < memory_map::oam_end) {
        oam_.at(address - unsigned{memory_map::oam_start}) = value;
    } else if (address >= memory_map::hram_start && address < memory_map::hram_end) {
        hram_.at(address - unsigned{memory_map::hram_start}) = value;
    } else if (address == io::ie) {
        interrupt_enable_ = value;
    }
}

void memory_bus_t::write_ppu(const u16 address, const u8 value) noexcept {
    if (address == io::lcdc || address == io::stat || address == io::ly || address == io::lyc) {
        io_.at(io::offset(address)) = value;
    } else {
        write_unrestricted(address, value);
    }
}

void memory_bus_t::set_ppu_state(const u8 mode, const bool lcd_enabled,
                                  const unsigned oam_scan_row) noexcept {
    ppu_mode_ = static_cast<u8>(mode & stat::mode_mask);
    lcd_enabled_ = lcd_enabled;
    oam_scan_row_ = oam_scan_row;
}

void memory_bus_t::set_ppu_write_blocking(const bool oam_blocked,
                                           const bool vram_blocked) noexcept {
    oam_write_blocked_ = oam_blocked;
    vram_write_blocked_ = vram_blocked;
}

void memory_bus_t::set_cram_blocking(const bool blocked) noexcept {
    cram_blocked_ = blocked;
}

void memory_bus_t::tick(const unsigned cycles) {
    for (unsigned cycle = 0; cycle < cycles; ++cycle) {
        tick_dot_domain();
        tick_cpu_domain();
    }
}

void memory_bus_t::tick_dot_domain() noexcept {
    if (cartridge_) {
        cartridge_->tick();
    }
    apu_.tick();
    if (hdma_request_delay_ != 0) {
        --hdma_request_delay_;
        if (hdma_request_delay_ == 0 && !cpu_halted_ && hdma_active_ && hdma_hblank_mode_) {
            // An HBlank block is not requested while the CPU is halted
            // (Pan Docs, "Bit 7 = 1 — HBlank DMA").
            hdma_requested_ = true;
        }
    }
}

void memory_bus_t::tick_cpu_domain() noexcept {
    const u16 divider_before = divider_;
    if (speed_switch_pause_ != 0) {
        // DIV does not count while the CPU is paused after a speed switch.
        --speed_switch_pause_;
    } else {
        timer_tick();
    }
    {
        const unsigned serial_period =
            (cgb_mode() && (static_cast<unsigned>(io_.at(io::offset(io::sc))) & sc::clock_speed) != 0)
                ? serial_bit_period_fast
                : serial_bit_period;
        // A bit shifts on each falling edge of the counter bit that toggles
        // every half period.
        const unsigned clock_bit = serial_period / 2u;
        const bool serial_edge = (divider_before & clock_bit) != 0 && (divider_ & clock_bit) == 0;
        if (serial_active_ && serial_edge) {
            if (++serial_bits_ == std::numeric_limits<u8>::digits) {
                serial_active_ = false;
                serial_bits_ = 0;
                serial_output_.push_back(static_cast<char>(io_.at(io::offset(io::sb))));
                // The observer is copied before the call so that it may
                // replace or clear itself from inside the callback.
                if (const auto callback = serial_output_callback_; callback) {
                    callback(static_cast<char>(io_.at(io::offset(io::sb))));
                }
                u8& control = io_.at(io::offset(io::sc));
                control = static_cast<u8>(static_cast<unsigned>(control) & ~sc::transfer_start);
                request_interrupt(irq::serial);
            }
        }
    }
    bool dma_just_started = false;
    if (dma_pending_) {
        --dma_startup_delay_;
        if (dma_startup_delay_ == 0) {
            dma_source_ = dma_pending_source_;
            dma_index_ = 0;
            dma_phase_ = 0;
            dma_pending_ = false;
            dma_just_started = true;
        }
    }
    if ((dma_active() && !dma_just_started) && (++dma_phase_ == 4)) {
        dma_phase_ = 0;
        u16 src = static_cast<u16>(dma_source_ + dma_index_);
        if (src >= memory_map::echo_start && cgb_hardware()) {
            // CGB: an OAM DMA source from $E000 up reads $FF (SameBoy).
            oam_.at(dma_index_) = memory_map::open_bus;
        } else {
            if (src >= memory_map::echo_start) {
                src = static_cast<u16>(src - (memory_map::echo_start - memory_map::wram_start));
            }
            oam_.at(dma_index_) = read_unrestricted(src);
        }
        ++dma_index_;
    }
}

// ---------------------------------------------------------------------------
// CGB registers
// ---------------------------------------------------------------------------

// The CGB-only registers are reachable in CGB mode. In DMG compatibility mode
// they read $FF and ignore writes once the boot ROM is unmapped; while the
// boot ROM runs (it selects compatibility mode before it writes the
// compatibility palettes and OPRI) they still work.
bool memory_bus_t::cgb_registers_enabled() const noexcept {
    return cgb_mode() || (cgb_hardware() && boot_enabled);
}

memory_bus_t::u8 memory_bus_t::read_cgb_io(const u16 address) const noexcept {
    const bool enabled = cgb_registers_enabled();
    switch (address) {
    case io::key1:
        return enabled ? static_cast<u8>(key1_unused_bits | (double_speed_ ? key1::double_speed : 0u) |
                                         (key1_ & key1::switch_armed))
                       : memory_map::open_bus;
    case io::vbk:
        // Readable in DMG compatibility mode too (bank 0: $FE).
        return static_cast<u8>(vbk_unused_bits | vram_bank_);
    case io::hdma5:
        if (!enabled) {
            return memory_map::open_bus;
        }
        return static_cast<u8>((hdma_active_ ? 0u : hdma5::hblank_mode) | (hdma_length_ & hdma5::length_mask));
    case io::rp:
        // No infrared signal is ever received: bit 1 reads 1.
        return enabled ? static_cast<u8>(rp_read_ones | (rp_ & rp_writable)) : memory_map::open_bus;
    // The palette index registers stay accessible in compatibility mode
    // (SameBoy; unverified there), the data registers do not.
    case io::bcps:
        return static_cast<u8>(bcps_ | palette_index_unused_bits);
    case io::ocps:
        return static_cast<u8>(ocps_ | palette_index_unused_bits);
    case io::bcpd:
    case io::ocpd: {
        if (!enabled || cram_blocked()) {
            return memory_map::open_bus;
        }
        const bool object = address == io::ocpd;
        const unsigned index = (object ? ocps_ : bcps_) & cgb_palette::index_mask;
        return object ? obj_cram_.at(index) : bg_cram_.at(index);
    }
    case io::opri:
        return static_cast<u8>(opri_unused_bits | (opri_ & 1u));
    case io::svbk:
        return enabled ? static_cast<u8>(svbk_unused_bits | svbk_) : memory_map::open_bus;
    case undocumented_registers:
    case undocumented_registers + 1:
        return undocumented_.at(address - unsigned{undocumented_registers});
    case undocumented_registers + 2:
        return enabled ? undocumented_.at(2) : memory_map::open_bus;
    case undocumented_registers + 3:
        return static_cast<u8>(ff75_unused_bits | (undocumented_.at(3) & ff75_writable));
    case io::pcm12:
        return apu_.pcm(false);
    case io::pcm34:
        return apu_.pcm(true);
    default:
        // KEY0 and HDMA1-HDMA4 are write-only; the rest is unmapped.
        return memory_map::open_bus;
    }
}

void memory_bus_t::write_cgb_io(const u16 address, const u8 value) noexcept {
    const bool enabled = cgb_registers_enabled();
    switch (address) {
    case io::key0:
        // KEY0 is written by the boot ROM and locked once it is unmapped.
        if (boot_enabled) {
            key0_ = value;
        }
        return;
    case io::key1:
        if (enabled) {
            key1_ = static_cast<u8>(value & key1::switch_armed);
        }
        return;
    case io::vbk:
        if (enabled) {
            vram_bank_ = static_cast<u8>(value & 1u);
        }
        return;
    case io::hdma1:
        if (enabled) {
            hdma_source_ = make_u16(value, low_byte(hdma_source_));
            // Sources from $E000 up read open bus (SameBoy forces $F000+).
            if (hdma_source_ >= memory_map::echo_start) {
                hdma_source_ = static_cast<u16>(hdma_source_ | hdma_high_source_bits);
            }
        }
        return;
    case io::hdma2:
        if (enabled) {
            hdma_source_ = make_u16(high_byte(hdma_source_), value & hdma_alignment_mask);
        }
        return;
    case io::hdma3:
        if (enabled) {
            // Bits 13-15 are kept: the VRAM offset is bits 0-12 and the
            // transfer only ends early when the 16-bit counter wraps to 0
            // (SameBoy; Pan Docs only states that an overflow stops it).
            hdma_dest_ = make_u16(value, low_byte(hdma_dest_));
        }
        return;
    case io::hdma4:
        if (enabled) {
            hdma_dest_ = make_u16(high_byte(hdma_dest_), value & hdma_alignment_mask);
        }
        return;
    case io::hdma5:
        if (enabled) {
            write_hdma5(value);
        }
        return;
    case io::rp:
        rp_ = static_cast<u8>(value & rp_writable);
        return;
    case io::bcps:
        bcps_ = static_cast<u8>(value & ~palette_index_unused_bits);
        return;
    case io::ocps:
        ocps_ = static_cast<u8>(value & ~palette_index_unused_bits);
        return;
    case io::bcpd:
    case io::ocpd:
        if (enabled) {
            write_cram(address == io::ocpd, value);
        }
        return;
    case io::opri:
        // OPRI is set by the boot ROM; later writes have no effect (Pan Docs:
        // "does not have an effect ... after the boot ROM has been unmapped").
        if (boot_enabled) {
            opri_ = static_cast<u8>(value & 1u);
        }
        return;
    case io::svbk:
        if (enabled) {
            svbk_ = static_cast<u8>(value & svbk_bank_mask);
            wram_bank_ = svbk_ == 0 ? 1u : svbk_;
        }
        return;
    case undocumented_registers:
    case undocumented_registers + 1:
        undocumented_.at(address - unsigned{undocumented_registers}) = value;
        return;
    case undocumented_registers + 2:
        if (enabled) {
            undocumented_.at(2) = value;
        }
        return;
    case undocumented_registers + 3:
        undocumented_.at(3) = static_cast<u8>(value & ff75_writable);
        return;
    default:
        return;
    }
}

// Palette RAM is inaccessible while the PPU reads it, i.e. in mode 3.
bool memory_bus_t::cram_blocked() const noexcept {
    return lcd_enabled_ && cram_blocked_;
}

void memory_bus_t::write_cram(const bool object, const u8 value) noexcept {
    u8& index = object ? ocps_ : bcps_;
    if (!cram_blocked()) {
        (object ? obj_cram_ : bg_cram_).at(index & cgb_palette::index_mask) = value;
    }
    // The index auto-increments after every write, even when the write
    // itself was blocked; reads never increment it.
    if ((static_cast<unsigned>(index) & cgb_palette::auto_increment) != 0) {
        index = static_cast<u8>((index & cgb_palette::auto_increment) | ((index + 1u) & cgb_palette::index_mask));
    }
}

std::size_t memory_bus_t::wram_offset(const u16 address) const noexcept {
    // Echo RAM mirrors C000-DDFF.
    const unsigned offset =
        (static_cast<unsigned>(address) - memory_map::wram_start) % (memory_map::wram_end - memory_map::wram_start);
    if (offset < memory_map::wram_bank_size) {
        return offset;
    }
    // SVBK stays in effect until the boot ROM unmaps: the CGB boot ROM sets
    // KEY0 to DMG compatibility mode and then still reads its palette
    // buffer from the WRAM bank it selected.
    return (static_cast<std::size_t>(cgb_registers_enabled() ? wram_bank_ : 1u) * memory_map::wram_bank_size) +
           (offset - memory_map::wram_bank_size);
}

void memory_bus_t::perform_speed_switch() noexcept {
    double_speed_ = !double_speed_;
    key1_ = 0;
    // STOP resets DIV.
    divider_ = 0;
    io_.at(io::offset(io::div)) = 0;
    speed_switch_pause_ = speed_switch_pause * 4u;
}

// ---------------------------------------------------------------------------
// VRAM DMA (GDMA / HDMA)
// ---------------------------------------------------------------------------
void memory_bus_t::write_hdma5(const u8 value) noexcept {
    if (hdma_active_ && hdma_hblank_mode_ && (value & hdma5::hblank_mode) == 0) {
        // Writing bit 7 = 0 during an HBlank DMA stops it; FF55 then reads
        // the remaining length with bit 7 set.
        hdma_active_ = false;
        hdma_requested_ = false;
        hdma_request_delay_ = 0;
        return;
    }
    hdma_length_ = static_cast<u8>(value & hdma5::length_mask);
    hdma_hblank_mode_ = (value & hdma5::hblank_mode) != 0;
    hdma_active_ = true;
    // A general purpose DMA runs at the next opcode fetch. So does an HBlank
    // DMA started while STAT reports mode 0 (HBlank, or the LCD is off):
    // it copies its first block at once (SameBoy).
    hdma_requested_ = !hdma_hblank_mode_ || !lcd_enabled_ || ppu_mode_ == 0;
}

void memory_bus_t::ppu_hblank_started() noexcept {
    if (hdma_active_ && hdma_hblank_mode_ && hdma_stall_ == 0) {
        hdma_request_delay_ = double_speed_ ? hdma_hblank_request_dots_double_speed : hdma_hblank_request_dots;
    }
}

// A transfer runs between an opcode fetch and the instruction's execution.
// It copies one byte every 2 CPU T-cycles at normal speed and every 4 in
// double speed (16 bytes in 8 M-cycles either way, Pan Docs "Transfer
// Timings"), after a set-up of 2 (normal) or 4 (double speed) T-cycles and,
// at normal speed, 2 more T-cycles at the end (SameBoy GB_hdma_run). An
// HBlank block therefore stalls the CPU for 9 M-cycles (17 in double speed);
// a general purpose DMA of n blocks for 1 + 8n (1 + 16n).
void memory_bus_t::cpu_opcode_fetched() noexcept {
    if (!hdma_requested_ || !hdma_active_ || hdma_stall_ != 0) {
        return;
    }
    hdma_requested_ = false;
    const unsigned blocks = hdma_hblank_mode_ ? 1u : (static_cast<unsigned>(hdma_length_) + 1u);
    hdma_bytes_left_ = blocks * hdma5::block_size;
    hdma_elapsed_ = 0;
    hdma_stall_ = double_speed_ ? 4u + (hdma_bytes_left_ * 4u) : 4u + (hdma_bytes_left_ * 2u);
}

void memory_bus_t::cpu_stall_tick() noexcept {
    if (hdma_stall_ == 0) {
        return;
    }
    ++hdma_elapsed_;
    const unsigned setup = double_speed_ ? 4u : 2u;
    const unsigned per_byte = double_speed_ ? 4u : 2u;
    if (hdma_bytes_left_ != 0 && hdma_elapsed_ > setup && (hdma_elapsed_ - setup) % per_byte == 0) {
        hdma_copy_byte();
    }
    --hdma_stall_;
}

memory_bus_t::u8 memory_bus_t::hdma_source_byte(const u16 address) const noexcept {
    // The DMA reads ROM, cartridge RAM and WRAM. A VRAM source yields
    // garbage on hardware (Pan Docs); this emulator reads $FF.
    if (address >= memory_map::vram_start && address < memory_map::vram_end) {
        return memory_map::open_bus;
    }
    if (address >= memory_map::echo_start) {
        return memory_map::open_bus;
    }
    return read_unrestricted(address);
}

void memory_bus_t::hdma_copy_byte() noexcept {
    const u8 value = hdma_source_byte(hdma_source_);
    // The DMA ignores the CPU's VRAM blocking ("blindly attempts to copy
    // the data", Pan Docs). The mode 3 bus-conflict corruptions SameBoy
    // models (revision specific) are not emulated.
    vram_.at((vram_bank_ * vram_bank_size) + (hdma_dest_ % vram_bank_size)) = value;
    hdma_source_ = static_cast<u16>(hdma_source_ + 1u);
    hdma_dest_ = static_cast<u16>(hdma_dest_ + 1u);
    --hdma_bytes_left_;
    const bool dest_overflow = hdma_dest_ == 0;
    if (hdma_dest_ % hdma5::block_size != 0 && !dest_overflow) {
        return;
    }
    // A block of 16 bytes is complete.
    hdma_length_ = static_cast<u8>((hdma_length_ - 1u) & hdma5::length_mask);
    if (hdma_length_ == hdma5::length_mask || dest_overflow) {
        // All blocks copied (or the destination wrapped past $9FFF): the
        // transfer ends; the remaining stall time still elapses.
        hdma_active_ = false;
        hdma_length_ = hdma5::length_mask;
        hdma_bytes_left_ = 0;
    }
}

void memory_bus_t::timer_increment() noexcept {
    if (timer_reload_delay_ != 0) {
        return;
    }
    u8& tima = io_.at(io::offset(io::tima));
    if (tima == std::numeric_limits<u8>::max()) {
        tima = 0;
        timer_reload_delay_ = 4;
    } else {
        {
            ++tima;
        }
    }
}

void memory_bus_t::timer_tick() noexcept {
    timer_reloaded_this_cycle_ = false;
    // Age an overflow from the previous T-cycle before detecting this
    // T-cycle's divider edge. A newly detected overflow therefore remains in
    // the zero/reload window for four complete T-cycles.
    if (timer_reload_delay_ != 0) {
        --timer_reload_delay_;
        if (timer_reload_delay_ == timer_irq_lead) {
            // The interrupt request reaches IF two T-cycles before TMA is
            // reloaded. A running CPU samples IF at the end of the machine
            // cycle and cannot tell the difference; a halted CPU samples it
            // two T-cycles into the machine cycle (cpu_t::latch_halt_wakeup)
            // and wakes in the reload cycle. A TIMA write that cancels the
            // reload can only happen before this point.
            request_interrupt(irq::timer);
        }
        if (timer_reload_delay_ == 0) {
            io_.at(io::offset(io::tima)) = io_.at(io::offset(io::tma));
            timer_reloaded_this_cycle_ = true;
        }
    }

    const u8 control = io_.at(io::offset(io::tac));
    const unsigned bit = tac_divider_bit(control);
    const bool old_input = (divider_ & (1u << bit)) != 0;
    ++divider_;
    io_.at(io::offset(io::div)) = high_byte(divider_);
    const bool new_input = (divider_ & (1u << bit)) != 0;
    if (old_input && !new_input && (control & tac::enable) != 0) {
        timer_increment();
    }
}

void memory_bus_t::request_interrupt(const u8 mask) noexcept {
    u8& flags = io_.at(io::offset(io::if_));
    flags = static_cast<u8>((static_cast<unsigned>(flags) | static_cast<unsigned>(mask)) & irq::all);
}

void memory_bus_t::set_button(const button key, const bool pressed) noexcept {
    const u8 mask = static_cast<u8>(1u << std::to_underlying(key));
    const u8 old = read_io(io::p1);
    if (pressed) {
        joypad_state_ &= static_cast<u8>(~mask);
    } else {
        joypad_state_ |= mask;
    }
    joypad_interrupt_if_needed(old, read_io(io::p1));
}

void memory_bus_t::joypad_interrupt_if_needed(const u8 old_value, const u8 new_value) noexcept {
    if ((static_cast<unsigned>(old_value) & joyp::input_mask) != (static_cast<unsigned>(new_value) & joyp::input_mask)) {
        request_interrupt(irq::joypad);
    }
}

std::string memory_bus_t::take_serial_output() noexcept {
    std::string output;
    output.swap(serial_output_);
    return output;
}

void memory_bus_t::set_serial_output_callback(std::function<void(char)> callback) {
    serial_output_callback_ = std::move(callback);
}

void memory_bus_t::clear_serial_output_callback() noexcept {
    serial_output_callback_ = nullptr;
}

void memory_bus_t::set_access_observer(std::function<void(u16 address, u8 value, bool write)> observer) {
    access_observer_ = std::move(observer);
}

void memory_bus_t::clear_access_observer() noexcept {
    access_observer_ = nullptr;
}

void memory_bus_t::load_save(const std::filesystem::path& path) {
    if (cartridge_) {
        cartridge_->load_save(path);
    }
}

void memory_bus_t::save(const std::filesystem::path& path) const {
    if (cartridge_) {
        cartridge_->save(path);
    }
}
} // namespace gb
