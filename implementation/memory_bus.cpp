#include "memory_bus.h"

#include "cgb_compat_palettes.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace gb {
namespace {
constexpr memory_bus_t::u8 timer_irq_lead = 2;
[[nodiscard]] constexpr unsigned tac_divider_bit(const memory_bus_t::u8 tac) noexcept {
    switch (tac & 3u) {
    case 0:
        return 9u;
    case 1:
        return 3u;
    case 2:
        return 5u;
    default:
        return 7u;
    }
}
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
    dma_index_ = 0xA0;
    dma_phase_ = 0;
    dma_startup_delay_ = 0;
    dma_pending_ = false;
    serial_active_ = false;
    serial_cycles_ = 0;
    serial_bits_ = 0;
    joypad_state_ = 0xFF;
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
    hdma_length_ = 0x7F;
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
    if (!boot_enabled && cgb_hardware()) {
        const unsigned flag = cartridge_ ? cartridge_->read(0x0143) : 0u;
        key0_ = static_cast<u8>((flag & 0x80u) != 0 ? flag : key0_dmg_compat);
    }
    if (!boot_enabled) {
        // DMG register values after the boot ROM has handed control to the
        // cartridge at 0x0100.
        io_.at(0x40) = 0x91; // LCD enabled, unsigned tile data, BG enabled
        io_.at(0x47) = 0xFC;
        io_.at(0x48) = 0xFF;
        io_.at(0x49) = 0xFF;
        io_.at(0x0F) = 0x01;
        load_post_boot_vram();
        if (cgb_hardware()) {
            load_post_boot_cgb_state();
        }
    }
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
    std::size_t out = 0x0010;
    const auto expand = [](unsigned nibble) noexcept {
        unsigned result = 0;
        for (unsigned bit = 0; bit < 4; ++bit) {
            if ((nibble & (1u << bit)) != 0) {
                result |= 3u << (bit * 2u);
            }
        }
        return static_cast<u8>(result);
    };
    for (u16 address = 0x0104; address < 0x0134; ++address) {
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
        vram_.at(0x0190 + (i * 2)) = registered_glyph.at(i);
    }
    for (u8 tile = 1; tile <= 12; ++tile) {
        vram_.at(0x1903u + tile) = tile;
        vram_.at(0x1923u + tile) = static_cast<u8>(tile + 12);
    }
    vram_.at(0x1910) = 0x19;
}

// State the CGB boot ROM leaves behind when it is skipped. CGB mode: all BG
// colours white. DMG compatibility mode: OPRI = 1 (X-coordinate object
// priority) and the compatibility palettes chosen from the cartridge header
// (cgb_compat_palettes.h).
void memory_bus_t::load_post_boot_cgb_state() noexcept {
    io_.at(0x02) = 0x7F; // SC
    io_.at(0x46) = 0x00; // DMA
    io_.at(0x48) = 0x00; // OBP0/OBP1: uninitialised by the boot ROM, 0 at reset
    io_.at(0x49) = 0x00;
    const auto palettes = cgb_compat::select_palettes(cartridge_ ? cgb_compat::header_info(*cartridge_)
                                                                 : cgb_compat::header{});
    // The CGB boot ROM keeps the logo tiles but clears the tile map (bank 0
    // $98A0-$99CF) and bank 1 with GDMA from zeroed WRAM; only games flagged
    // in its compatibility table get the DMG logo tile map back.
    if (cgb_mode() || !palettes.needs_logo_tilemap) {
        std::fill(vram_.begin() + 0x18A0, vram_.begin() + 0x19D0, u8{0});
    }
    if (cgb_mode()) {
        for (std::size_t i = 0; i < bg_cram_.size(); i += 2) {
            bg_cram_.at(i) = 0xFF;
            bg_cram_.at(i + 1) = 0x7F;
        }
        opri_ = 0;
        bcps_ = 0x80; // auto-increment, index wrapped back to 0 (reads $C0)
        ocps_ = 0x00; // never written (reads $40)
        return;
    }
    opri_ = 1;
    bcps_ = 0x88; // reads $C8 after the compatibility palette upload
    ocps_ = 0x90; // reads $D0
    for (unsigned color = 0; color < 4; ++color) {
        const auto put = [](std::array<u8, cram_size>& ram, unsigned palette, unsigned c, u16 value) {
            ram.at((palette * 8u) + (c * 2u)) = static_cast<u8>(value & 0xFFu);
            ram.at((palette * 8u) + (c * 2u) + 1u) = static_cast<u8>(value >> 8u);
        };
        put(bg_cram_, 0, color, palettes.bg.at(color));
        put(obj_cram_, 0, color, palettes.obj0.at(color));
        put(obj_cram_, 1, color, palettes.obj1.at(color));
    }
}

void memory_bus_t::set_boot_rom(std::vector<u8> boot_rom) {
    if (boot_rom.size() != 0x100 && boot_rom.size() != 0x900) {
        throw std::invalid_argument("DMG boot ROM must be 256 bytes or CGB boot ROM 2304 bytes");
    }
    boot_rom_ = std::move(boot_rom);
    boot_enabled = true;
}

void memory_bus_t::disable_boot_rom() noexcept {
    boot_enabled = false;
}

memory_bus_t::u8 memory_bus_t::read_io(const u16 address) const noexcept {
    if ((address >= 0xFF10 && address <= 0xFF26) || (address >= 0xFF30 && address <= 0xFF3F)) {
        return apu_.read(address);
    }
    if (address == 0xFF00) {
        const u8 select = static_cast<unsigned>(io_.at(0)) & 0x30u;
        u8 result = 0xCF;
        if ((select & 0x10u) == 0) {
            result &= static_cast<u8>((static_cast<unsigned>(joypad_state_) >> 0u) | 0xF0u);
        }
        if ((select & 0x20u) == 0) {
            result &= static_cast<u8>((static_cast<unsigned>(joypad_state_) >> 4u) | 0xF0u);
        }
        return static_cast<u8>(0xC0u | (select & 0x30u) | (static_cast<unsigned>(result) & 0x0Fu));
    }
    if (address == 0xFF02) {
        // CGB: bit 1 is the clock speed select (reads 1 in compatibility
        // mode, where it is forced on).
        if (cgb_hardware()) {
            return static_cast<u8>(static_cast<unsigned>(io_.at(2)) | 0x7Cu | (cgb_mode() ? 0u : 0x02u));
        }
        return static_cast<u8>(static_cast<unsigned>(io_.at(2)) | 0x7Eu);
    }
    if (address == 0xFF04) {
        return io_.at(4);
    }
    if (address == 0xFF07) {
        return static_cast<u8>(static_cast<unsigned>(io_.at(7)) | 0xF8u);
    }
    if (address == 0xFF0F) {
        return static_cast<u8>(static_cast<unsigned>(io_.at(0x0F)) | 0xE0u);
    }
    if (address == 0xFF41) {
        return static_cast<u8>(static_cast<unsigned>(io_.at(0x41)) | 0x80u);
    }
    if (address == 0xFF50) {
        // Only bit 0 (boot ROM unmapped) is readable (SameBoy: $FE | bit 0;
        // Mooneye unused_hwio expects $FF after boot).
        return static_cast<u8>(0xFEu | (boot_enabled ? 0u : 1u));
    }
    if (cgb_hardware() && address >= 0xFF4C && address <= 0xFF7F) {
        return read_cgb_io(address);
    }
    if (address == 0xFF03 || (address >= 0xFF08 && address <= 0xFF0E) || address == 0xFF15 ||
        address == 0xFF1F || (address >= 0xFF27 && address <= 0xFF2F) ||
        ((address >= 0xFF4C && address <= 0xFF7F) && address != 0xFF50)) {
        return 0xFF;
    }
    return io_.at(address - 0xFF00);
}

void memory_bus_t::write_io(const u16 address, const u8 value) noexcept {
    if ((address >= 0xFF10 && address <= 0xFF26) || (address >= 0xFF30 && address <= 0xFF3F)) {
        apu_.write(address, value);
        return;
    }
    if (address == 0xFF00) {
        const u8 old = read_io(address);
        io_.at(0) = static_cast<u8>(static_cast<unsigned>(value) & 0x30u);
        joypad_interrupt_if_needed(old, read_io(address));
        return;
    }
    if (address == 0xFF04) {
        const u8 tac = io_.at(7);
        const unsigned bit = tac_divider_bit(tac);
        const bool old_input = (divider_ & (1u << bit)) != 0;
        divider_ = 0;
        io_.at(4) = 0;
        if (old_input && (static_cast<unsigned>(io_.at(7)) & 0x04u) != 0) {
            timer_increment();
        }
        return;
    }
    if (address == 0xFF40 || address == 0xFF42 || address == 0xFF43 ||
        (address >= 0xFF47 && address <= 0xFF4B)) {
        io_.at(address - 0xFF00u) = value;
        // Without a PPU draining the queue the oldest entry is dropped.
        if (ppu_write_count_ == ppu_writes_.size()) {
            // std::ranges::shift_left is missing from libstdc++ 15 (the minimum).
            std::shift_left(ppu_writes_.begin(), ppu_writes_.end(), 1); // NOLINT(modernize-use-ranges)
            --ppu_write_count_;
        }
        ppu_writes_.at(ppu_write_count_++) = {static_cast<u8>(address - 0xFF00u), value};
        return;
    }
    if (address == 0xFF41) {
        io_.at(0x41) = static_cast<u8>((static_cast<unsigned>(io_.at(0x41)) & 0x87u) |
                                       (static_cast<unsigned>(value) & 0x78u));
        stat_write_glitch_ = true;
        return;
    }
    if (address == 0xFF44) {
        return;
    }
    if (address == 0xFF05) {
        if (timer_reloaded_this_cycle_) {
            return;
        }
        io_.at(5) = value;
        timer_reload_delay_ = 0;
        return;
    }
    if (address == 0xFF06) {
        io_.at(6) = value;
        if (timer_reloaded_this_cycle_) {
            io_.at(5) = value;
        }
        return;
    }
    if (address == 0xFF07) {
        const auto old_tac = io_.at(7);
        const bool old_input =
            (old_tac & 0x04u) != 0 && (divider_ & (1u << tac_divider_bit(old_tac))) != 0;
        io_.at(7) = static_cast<u8>(static_cast<unsigned>(value) & 0x07u);
        const bool new_input =
            (static_cast<unsigned>(io_.at(7)) & 0x04u) != 0 && (divider_ & (1u << tac_divider_bit(io_.at(7)))) != 0;
        if (old_input && !new_input) {
            timer_increment();
        }
        return;
    }
    if (address == 0xFF0F) {
        io_.at(0x0F) = static_cast<u8>(static_cast<unsigned>(value) & 0x1Fu);
        return;
    }
    if (address == 0xFF01) {
        io_.at(1) = value;
        return;
    }
    if (address == 0xFF02) {
        io_.at(2) = value;
        if ((static_cast<unsigned>(value) & 0x80u) != 0) {
            serial_active_ = (static_cast<unsigned>(value) & 1u) != 0; // External clock transfers need a link partner.
            serial_cycles_ = 0;
            serial_bits_ = 0;
        }
        return;
    }
    if (address == 0xFF50) {
        io_.at(0x50) = value;
        if (value != 0) {
            boot_enabled = false;
        }
        return;
    }
    if (address == 0xFF46) {
        io_.at(0x46) = value;
        dma_pending_source_ = static_cast<u16>(value) << 8u;
        dma_startup_delay_ = 8;
        dma_pending_ = true;
        return;
    }
    if (cgb_hardware() && address >= 0xFF4C && address <= 0xFF7F && address != 0xFF50) {
        write_cgb_io(address, value);
        return;
    }
    if (address == 0xFF03 || (address >= 0xFF08 && address <= 0xFF0E) || address == 0xFF15 ||
        address == 0xFF1F || (address >= 0xFF27 && address <= 0xFF2F) ||
        ((address >= 0xFF4C && address <= 0xFF7F) && address != 0xFF50)) {
        return;
    }
    io_.at(address - 0xFF00) = value;
}

memory_bus_t::u8 memory_bus_t::read(const u16 address) const noexcept {
    const u8 value = read_memory(address);
    if (access_observer_) {
        access_observer_(address, value, false);
    }
    return value;
}

memory_bus_t::u8 memory_bus_t::read_memory(const u16 address) const noexcept {
    // OAM DMA owns OAM and its source bus. The CPU may continue using the
    // other source bus; this is observable when DMA sources from VRAM.
    if (dma_active() && dma_blocks_cpu_address(address)) {
        return 0xFF;
    }
    if (oam_scan_hits(address)) {
        // The DMG OAM corruption bug: reading the OAM address range while the
        // PPU scans OAM corrupts the row that is being scanned.
        const_cast<memory_bus_t*>(this)->apply_oam_read_corruption();
        return 0xFF;
    }
    if (lcd_enabled_ && ppu_mode_ == 3 && address >= 0x8000 && address < 0xA000) {
        return 0xFF;
    }
    if (lcd_enabled_ && ppu_mode_ >= 2 && ppu_mode_ <= 3 && address >= 0xFE00 &&
        address < (cgb_hardware() ? 0xFF00 : 0xFEA0)) {
        return 0xFF;
    }
    if (boot_enabled && address < boot_rom_.size() &&
        (boot_rom_.size() == 0x100 || address < 0x100 || address >= 0x200)) {
        return boot_rom_.at(address);
    }
    if (address < 0x8000 || (address >= 0xA000 && address < 0xC000)) {
        if (cartridge_) {
            return cartridge_->read(address);
        }
        return address < 0x8000 ? test_rom_.at(address) : 0xFF;
    }
    if (address < 0xA000) {
        return vram_.at((vram_bank_ * vram_bank_size) + (address - 0x8000u));
    }
    if (address < 0xFE00) {
        return wram_.at(wram_offset(address));
    }
    if (address < 0xFEA0) {
        return oam_.at(address - 0xFE00);
    }
    if (address < 0xFF00) {
        return cgb_hardware() ? cgb_fea0_.at(fea0_index(address)) : u8{0xFF};
    }
    if (address < 0xFF80) {
        return read_io(address);
    }
    if (address < 0xFFFF) {
        return hram_.at(address - 0xFF80);
    }
    return interrupt_enable_;
}

// CGB-D: FEA0-FEFF is RAM; addresses from $FEC0 alias $FEF0-$FEFF (SameBoy;
// other CGB revisions differ, see docs/cgb.md).
std::size_t memory_bus_t::fea0_index(const u16 address) noexcept {
    const unsigned offset = static_cast<unsigned>(address) & 0xFFu;
    return (offset >= 0xC0u ? (0xF0u | (offset & 0x0Fu)) : offset) - 0xA0u;
}

void memory_bus_t::write(const u16 address, const u8 value) noexcept {
    write_memory(address, value);
    if (access_observer_) {
        access_observer_(address, value, true);
    }
}

void memory_bus_t::write_memory(const u16 address, const u8 value) noexcept {
    const bool restarts_oam_dma = address == 0xFF46;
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
    if (lcd_enabled_ && vram_write_blocked_ && address >= 0x8000 && address < 0xA000) {
        return;
    }
    if (lcd_enabled_ && oam_write_blocked_ && address >= 0xFE00 &&
        address < (cgb_hardware() ? 0xFF00 : 0xFEA0)) {
        return;
    }
    if (address < 0x8000 || (address >= 0xA000 && address < 0xC000)) {
        if (cartridge_) {
            cartridge_->write(address, value);
        } else if (address < 0x8000) {
            test_rom_.at(address) = value;
        }
        return;
    }
    if (address < 0xA000) {
        vram_.at((vram_bank_ * vram_bank_size) + (address - 0x8000u)) = value;
        return;
    }
    if (address < 0xFE00) {
        wram_.at(wram_offset(address)) = value;
        return;
    }
    if (address < 0xFEA0) {
        oam_.at(address - 0xFE00) = value;
        return;
    }
    if (address < 0xFF00) {
        if (cgb_hardware()) {
            cgb_fea0_.at(fea0_index(address)) = value;
        }
        return;
    }
    if (address < 0xFF80) {
        write_io(address, value);
        return;
    }
    if (address < 0xFFFF) {
        hram_.at(address - 0xFF80) = value;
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
    return !cgb_hardware() && lcd_enabled_ && oam_scan_row_ != 0xFF && address >= 0xFE00 && address < 0xFF00;
}

memory_bus_t::u16 memory_bus_t::oam_word(const std::size_t row, const unsigned index) const noexcept {
    const std::size_t offset = (row * 8u) + (static_cast<std::size_t>(index) * 2u);
    return static_cast<u16>(static_cast<unsigned>(oam_.at(offset)) |
                            (static_cast<unsigned>(oam_.at(offset + 1u)) << 8u));
}

void memory_bus_t::set_oam_word(const std::size_t row, const unsigned index,
                                 const u16 value) noexcept {
    const std::size_t offset = (row * 8u) + (static_cast<std::size_t>(index) * 2u);
    oam_.at(offset) = static_cast<u8>(value & 0xFFu);
    oam_.at(offset + 1u) = static_cast<u8>(value >> 8u);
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
    if (row >= 4 && row < 19) {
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
    return 0xFF;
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
    if (address >= 0xFE00 && address < 0xFEA0) {
        return true;
    }

    const bool dma_uses_video_bus = dma_source_ >= 0x8000 && dma_source_ < 0xA000;
    if (dma_uses_video_bus) {
        return address >= 0x8000 && address < 0xA000;
    }

    // Cartridge ROM/RAM and WRAM (including echo RAM) share the external bus.
    return address < 0x8000 || (address >= 0xA000 && address < 0xFE00);
}

memory_bus_t::u16 memory_bus_t::read_u16(const u16 address) const noexcept {
    return static_cast<u16>(static_cast<unsigned>(read(address)) |
                            (static_cast<unsigned>(read(static_cast<u16>(address + 1))) << 8u));
}

void memory_bus_t::write_u16(const u16 address, const u16 value) noexcept {
    write(address, static_cast<u8>(value));
    write(static_cast<u16>(address + 1), static_cast<u8>(value >> 8u));
}

memory_bus_t::u8 memory_bus_t::read_unrestricted(const u16 address) const noexcept {
    if (boot_enabled && address < boot_rom_.size() &&
        (boot_rom_.size() == 0x100 || address < 0x100 || address >= 0x200)) {
        return boot_rom_.at(address);
    }
    if (address < 0x8000 || (address >= 0xA000 && address < 0xC000)) {
        if (cartridge_) {
            return cartridge_->read(address);
        }
        return address < 0x8000 ? test_rom_.at(address) : 0xFF;
    }
    if (address < 0xA000) {
        return vram_.at((vram_bank_ * vram_bank_size) + (address - 0x8000u));
    }
    if (address < 0xFE00) {
        return wram_.at(wram_offset(address));
    }
    if (address < 0xFEA0) {
        return oam_.at(address - 0xFE00);
    }
    if (address < 0xFF00) {
        return 0xFF;
    }
    if (address < 0xFF80) {
        return read_io(address);
    }
    if (address < 0xFFFF) {
        return hram_.at(address - 0xFF80);
    }
    return interrupt_enable_;
}

memory_bus_t::u8 memory_bus_t::read_ppu(const u16 address) const noexcept {
    if (address == 0xFF40) {
        return io_.at(0x40);
    } else if (address == 0xFF41) {
        return io_.at(0x41);
    } else if (address == 0xFF44) {
        return io_.at(0x44);
    } else if (address == 0xFF45) {
        return io_.at(0x45);
    } else {
        return read_unrestricted(address);
    }
}

void memory_bus_t::write_unrestricted(const u16 address, const u8 value) noexcept {
    if (address < 0x8000 || (address >= 0xA000 && address < 0xC000)) {
        if (cartridge_) {
            cartridge_->write(address, value);
        } else if (address < 0x8000) {
            test_rom_.at(address) = value;
        }
        return;
    }
    if (address < 0xA000) {
        vram_.at((vram_bank_ * vram_bank_size) + (address - 0x8000u)) = value;
    } else if (address < 0xFE00) {
        wram_.at(wram_offset(address)) = value;
    } else if (address < 0xFEA0) {
        oam_.at(address - 0xFE00) = value;
    } else if (address >= 0xFF80 && address < 0xFFFF) {
        hram_.at(address - 0xFF80) = value;
    } else if (address == 0xFFFF) {
        interrupt_enable_ = value;
    }
}

void memory_bus_t::write_ppu(const u16 address, const u8 value) noexcept {
    if (address == 0xFF40) {
        io_.at(0x40) = value;
    } else if (address == 0xFF41) {
        io_.at(0x41) = value;
    } else if (address == 0xFF44) {
        io_.at(0x44) = value;
    } else if (address == 0xFF45) {
        io_.at(0x45) = value;
    } else {
        write_unrestricted(address, value);
    }
}

void memory_bus_t::set_ppu_state(const u8 mode, const bool lcd_enabled,
                                  const unsigned oam_scan_row) noexcept {
    ppu_mode_ = static_cast<u8>(mode & 3u);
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
    if (speed_switch_pause_ != 0) {
        // DIV does not count while the CPU is paused after a speed switch.
        --speed_switch_pause_;
    } else {
        timer_tick();
    }
    {
        const unsigned serial_period = (cgb_mode() && (static_cast<unsigned>(io_.at(2)) & 0x02u) != 0) ? 16u : 512u;
        if (serial_active_ && ++serial_cycles_ >= serial_period) {
            serial_cycles_ = 0;
            if (++serial_bits_ == 8) {
                serial_active_ = false;
                serial_bits_ = 0;
                serial_output_.push_back(static_cast<char>(io_.at(1)));
                // The observer is copied before the call so that it may
                // replace or clear itself from inside the callback.
                if (const auto callback = serial_output_callback_; callback) {
                    callback(static_cast<char>(io_.at(1)));
                }
                io_.at(2) = static_cast<u8>(static_cast<unsigned>(io_.at(2)) & 0x7Fu);
                request_interrupt(0x08);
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
        if (src >= 0xE000 && cgb_hardware()) {
            // CGB: an OAM DMA source from $E000 up reads $FF (SameBoy).
            oam_.at(dma_index_) = 0xFF;
        } else {
            if (src >= 0xE000) {
                src = static_cast<u16>(src - 0x2000);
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
    case 0xFF4D:
        return enabled ? static_cast<u8>(0x7Eu | (double_speed_ ? 0x80u : 0u) | (key1_ & 1u)) : 0xFF;
    case 0xFF4F:
        // Readable in DMG compatibility mode too (bank 0: $FE).
        return static_cast<u8>(0xFEu | vram_bank_);
    case 0xFF55:
        if (!enabled) {
            return 0xFF;
        }
        return static_cast<u8>((hdma_active_ ? 0u : 0x80u) | (hdma_length_ & 0x7Fu));
    case 0xFF56:
        // No infrared signal is ever received: bit 1 reads 1.
        return enabled ? static_cast<u8>(0x3Eu | (rp_ & 0xC1u)) : 0xFF;
    // The palette index registers stay accessible in compatibility mode
    // (SameBoy; unverified there), the data registers do not.
    case 0xFF68:
        return static_cast<u8>(bcps_ | 0x40u);
    case 0xFF6A:
        return static_cast<u8>(ocps_ | 0x40u);
    case 0xFF69:
    case 0xFF6B: {
        if (!enabled || cram_blocked()) {
            return 0xFF;
        }
        const bool object = address == 0xFF6B;
        const unsigned index = (object ? ocps_ : bcps_) & 0x3Fu;
        return object ? obj_cram_.at(index) : bg_cram_.at(index);
    }
    case 0xFF6C:
        return static_cast<u8>(0xFEu | (opri_ & 1u));
    case 0xFF70:
        return enabled ? static_cast<u8>(0xF8u | svbk_) : 0xFF;
    case 0xFF72:
    case 0xFF73:
        return undocumented_.at(address - 0xFF72u);
    case 0xFF74:
        return enabled ? undocumented_.at(2) : 0xFF;
    case 0xFF75:
        return static_cast<u8>(0x8Fu | (undocumented_.at(3) & 0x70u));
    case 0xFF76:
        return apu_.pcm(false);
    case 0xFF77:
        return apu_.pcm(true);
    default:
        // KEY0 and HDMA1-HDMA4 are write-only; the rest is unmapped.
        return 0xFF;
    }
}

void memory_bus_t::write_cgb_io(const u16 address, const u8 value) noexcept {
    const bool enabled = cgb_registers_enabled();
    switch (address) {
    case 0xFF4C:
        // KEY0 is written by the boot ROM and locked once it is unmapped.
        if (boot_enabled) {
            key0_ = value;
        }
        return;
    case 0xFF4D:
        if (enabled) {
            key1_ = static_cast<u8>(value & 1u);
        }
        return;
    case 0xFF4F:
        if (enabled) {
            vram_bank_ = static_cast<u8>(value & 1u);
        }
        return;
    case 0xFF51:
        if (enabled) {
            hdma_source_ = static_cast<u16>((hdma_source_ & 0x00FFu) | (static_cast<unsigned>(value) << 8u));
            // Sources from $E000 up read open bus (SameBoy forces $F000+).
            if (hdma_source_ >= 0xE000u) {
                hdma_source_ = static_cast<u16>(hdma_source_ | 0xF000u);
            }
        }
        return;
    case 0xFF52:
        if (enabled) {
            hdma_source_ = static_cast<u16>((hdma_source_ & 0xFF00u) | (value & 0xF0u));
        }
        return;
    case 0xFF53:
        if (enabled) {
            // Bits 13-15 are kept: the VRAM offset is bits 0-12 and the
            // transfer only ends early when the 16-bit counter wraps to 0
            // (SameBoy; Pan Docs only states that an overflow stops it).
            hdma_dest_ = static_cast<u16>((hdma_dest_ & 0x00FFu) | (static_cast<unsigned>(value) << 8u));
        }
        return;
    case 0xFF54:
        if (enabled) {
            hdma_dest_ = static_cast<u16>((hdma_dest_ & 0xFF00u) | (value & 0xF0u));
        }
        return;
    case 0xFF55:
        if (enabled) {
            write_hdma5(value);
        }
        return;
    case 0xFF56:
        rp_ = static_cast<u8>(value & 0xC1u);
        return;
    case 0xFF68:
        bcps_ = static_cast<u8>(value & 0xBFu);
        return;
    case 0xFF6A:
        ocps_ = static_cast<u8>(value & 0xBFu);
        return;
    case 0xFF69:
    case 0xFF6B:
        if (enabled) {
            write_cram(address == 0xFF6B, value);
        }
        return;
    case 0xFF6C:
        // OPRI is set by the boot ROM; later writes have no effect (Pan Docs:
        // "does not have an effect ... after the boot ROM has been unmapped").
        if (boot_enabled) {
            opri_ = static_cast<u8>(value & 1u);
        }
        return;
    case 0xFF70:
        if (enabled) {
            svbk_ = static_cast<u8>(value & 7u);
            wram_bank_ = svbk_ == 0 ? 1u : svbk_;
        }
        return;
    case 0xFF72:
    case 0xFF73:
        undocumented_.at(address - 0xFF72u) = value;
        return;
    case 0xFF74:
        if (enabled) {
            undocumented_.at(2) = value;
        }
        return;
    case 0xFF75:
        undocumented_.at(3) = static_cast<u8>(value & 0x70u);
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
        (object ? obj_cram_ : bg_cram_).at(index & 0x3Fu) = value;
    }
    // The index auto-increments after every write, even when the write
    // itself was blocked; reads never increment it.
    if ((static_cast<unsigned>(index) & 0x80u) != 0) {
        index = static_cast<u8>((index & 0x80u) | ((index + 1u) & 0x3Fu));
    }
}

std::size_t memory_bus_t::wram_offset(const u16 address) const noexcept {
    const unsigned offset = (static_cast<unsigned>(address) - 0xC000u) & 0x1FFFu; // echo RAM mirrors C000
    if (offset < 0x1000u) {
        return offset;
    }
    return (static_cast<std::size_t>(cgb_mode() ? wram_bank_ : 1u) * 0x1000u) + (offset - 0x1000u);
}

void memory_bus_t::perform_speed_switch() noexcept {
    double_speed_ = !double_speed_;
    key1_ = 0;
    // STOP resets DIV.
    divider_ = 0;
    io_.at(4) = 0;
    speed_switch_pause_ = speed_switch_pause * 4u;
}

// ---------------------------------------------------------------------------
// VRAM DMA (GDMA / HDMA)
// ---------------------------------------------------------------------------
void memory_bus_t::write_hdma5(const u8 value) noexcept {
    if (hdma_active_ && hdma_hblank_mode_ && (value & 0x80u) == 0) {
        // Writing bit 7 = 0 during an HBlank DMA stops it; FF55 then reads
        // the remaining length with bit 7 set.
        hdma_active_ = false;
        hdma_requested_ = false;
        hdma_request_delay_ = 0;
        return;
    }
    hdma_length_ = static_cast<u8>(value & 0x7Fu);
    hdma_hblank_mode_ = (value & 0x80u) != 0;
    hdma_active_ = true;
    // A general purpose DMA runs at the next opcode fetch. So does an HBlank
    // DMA started while STAT reports mode 0 (HBlank, or the LCD is off):
    // it copies its first block at once (SameBoy).
    hdma_requested_ = !hdma_hblank_mode_ || !lcd_enabled_ || ppu_mode_ == 0;
}

void memory_bus_t::ppu_hblank_started() noexcept {
    if (hdma_active_ && hdma_hblank_mode_ && hdma_stall_ == 0) {
        hdma_request_delay_ = hdma_hblank_request_dots;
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
    hdma_bytes_left_ = blocks * 16u;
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
    if (address >= 0x8000 && address < 0xA000) {
        return 0xFF;
    }
    if (address >= 0xE000) {
        return 0xFF;
    }
    return read_unrestricted(address);
}

void memory_bus_t::hdma_copy_byte() noexcept {
    const u8 value = hdma_source_byte(hdma_source_);
    // The DMA ignores the CPU's VRAM blocking ("blindly attempts to copy
    // the data", Pan Docs). The mode 3 bus-conflict corruptions SameBoy
    // models (revision specific) are not emulated.
    vram_.at((vram_bank_ * vram_bank_size) + (hdma_dest_ & 0x1FFFu)) = value;
    hdma_source_ = static_cast<u16>(hdma_source_ + 1u);
    hdma_dest_ = static_cast<u16>(hdma_dest_ + 1u);
    --hdma_bytes_left_;
    const bool dest_overflow = hdma_dest_ == 0;
    if ((hdma_dest_ & 0x0Fu) != 0 && !dest_overflow) {
        return;
    }
    // A block of 16 bytes is complete.
    hdma_length_ = static_cast<u8>((hdma_length_ - 1u) & 0x7Fu);
    if (hdma_length_ == 0x7F || dest_overflow) {
        // All blocks copied (or the destination wrapped past $9FFF): the
        // transfer ends; the remaining stall time still elapses.
        hdma_active_ = false;
        hdma_length_ = 0x7F;
        hdma_bytes_left_ = 0;
    }
}

void memory_bus_t::timer_increment() noexcept {
    if (timer_reload_delay_ != 0) {
        return;
    }
    if (io_.at(5) == 0xFF) {
        io_.at(5) = 0;
        timer_reload_delay_ = 4;
    } else {
        {
            ++io_.at(5);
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
            request_interrupt(0x04);
        }
        if (timer_reload_delay_ == 0) {
            io_.at(5) = io_.at(6);
            timer_reloaded_this_cycle_ = true;
        }
    }

    const u8 tac = io_.at(7);
    const unsigned bit = tac_divider_bit(tac);
    const bool old_input = (divider_ & (1u << bit)) != 0;
    ++divider_;
    io_.at(4) = static_cast<u8>(divider_ >> 8u);
    const bool new_input = (divider_ & (1u << bit)) != 0;
    if (old_input && !new_input && (tac & 4u) != 0) {
        timer_increment();
    }
}

void memory_bus_t::request_interrupt(const u8 mask) noexcept {
    io_.at(0x0F) = static_cast<u8>(
        (static_cast<unsigned>(io_.at(0x0F)) | static_cast<unsigned>(mask)) & 0x1Fu);
}

void memory_bus_t::set_button(const button key, const bool pressed) noexcept {
    const u8 mask = static_cast<u8>(1u << std::to_underlying(key));
    const u8 old = read_io(0xFF00);
    if (pressed) {
        joypad_state_ &= static_cast<u8>(~mask);
    } else {
        joypad_state_ |= mask;
    }
    joypad_interrupt_if_needed(old, read_io(0xFF00));
}

void memory_bus_t::joypad_interrupt_if_needed(const u8 old_value, const u8 new_value) noexcept {
    if ((static_cast<unsigned>(old_value) & 0x0Fu) != (static_cast<unsigned>(new_value) & 0x0Fu)) {
        request_interrupt(0x10);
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
