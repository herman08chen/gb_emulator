#include "memory_bus.h"

#include <stdexcept>
#include <utility>

namespace gb {
namespace {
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
    apu_.reset();
    ppu_mode_ = 0;
    lcd_enabled_ = false;
    oam_write_blocked_ = false;
    vram_write_blocked_ = false;
    boot_enabled = boot_rom && !boot_rom_.empty();
    if (!boot_enabled) {
        // DMG register values after the boot ROM has handed control to the
        // cartridge at 0x0100.
        io_.at(0x40) = 0x91; // LCD enabled, unsigned tile data, BG enabled
        io_.at(0x47) = 0xFC;
        io_.at(0x48) = 0xFF;
        io_.at(0x49) = 0xFF;
        io_.at(0x0F) = 0x01;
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
        return static_cast<u8>(static_cast<unsigned>(io_.at(0x50)) | (boot_enabled ? 0u : 1u));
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
    if (address == 0xFF40) {
        io_.at(0x40) = value;
        return;
    }
    if (address == 0xFF41) {
        io_.at(0x41) = static_cast<u8>((static_cast<unsigned>(io_.at(0x41)) & 0x87u) |
                                       (static_cast<unsigned>(value) & 0x78u));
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
    if (lcd_enabled_ && ppu_mode_ >= 2 && ppu_mode_ <= 3 && address >= 0xFE00 && address < 0xFEA0) {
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
        return vram_.at(address - 0x8000);
    }
    if (address < 0xE000) {
        return wram_.at(address - 0xC000);
    }
    if (address < 0xFE00) {
        return wram_.at(address - 0xE000);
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
    if (lcd_enabled_ && oam_write_blocked_ && address >= 0xFE00 && address < 0xFEA0) {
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
        vram_.at(address - 0x8000) = value;
        return;
    }
    if (address < 0xE000) {
        wram_.at(address - 0xC000) = value;
        return;
    }
    if (address < 0xFE00) {
        wram_.at(address - 0xE000) = value;
        return;
    }
    if (address < 0xFEA0) {
        oam_.at(address - 0xFE00) = value;
        return;
    }
    if (address < 0xFF00) {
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
    return lcd_enabled_ && oam_scan_row_ != 0xFF && address >= 0xFE00 && address < 0xFF00;
}

memory_bus_t::u16 memory_bus_t::oam_word(const std::size_t row, const unsigned index) const noexcept {
    const std::size_t offset = (row * 8u) + (index * 2u);
    return static_cast<u16>(static_cast<unsigned>(oam_.at(offset)) |
                            (static_cast<unsigned>(oam_.at(offset + 1u)) << 8u));
}

void memory_bus_t::set_oam_word(const std::size_t row, const unsigned index,
                                 const u16 value) noexcept {
    const std::size_t offset = (row * 8u) + (index * 2u);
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
    const u16 a = oam_word(row, 0);
    const u16 b = oam_word(row - 1, 0);
    const u16 c = oam_word(row - 1, 2);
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
    const u16 a = oam_word(row, 0);
    const u16 b = oam_word(row - 1, 0);
    const u16 c = oam_word(row - 1, 2);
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
        const u16 a = oam_word(row - 2, 0);
        const u16 b = oam_word(row - 1, 0);
        const u16 c = oam_word(row, 0);
        const u16 d = oam_word(row - 1, 2);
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
        return vram_.at(address - 0x8000);
    }
    if (address < 0xE000) {
        return wram_.at(address - 0xC000);
    }
    if (address < 0xFE00) {
        return wram_.at(address - 0xE000);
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
        vram_.at(address - 0x8000) = value;
    } else if (address < 0xE000) {
        wram_.at(address - 0xC000) = value;
    } else if (address < 0xFE00) {
        wram_.at(address - 0xE000) = value;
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

void memory_bus_t::tick(const unsigned cycles) {
    for (unsigned cycle = 0; cycle < cycles; ++cycle) {
        if (cartridge_) {
            cartridge_->tick();
        }
        apu_.tick();
        timer_tick();
        if (serial_active_ && ++serial_cycles_ == 512) {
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
            if (src >= 0xE000) {
                src = static_cast<u16>(src - 0x2000);
            }
            oam_.at(dma_index_) = read_unrestricted(src);
            ++dma_index_;
        }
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
        if (timer_reload_delay_ == 0) {
            io_.at(5) = io_.at(6);
            timer_reloaded_this_cycle_ = true;
            request_interrupt(0x04);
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
