#include "memory_bus.h"

#include <stdexcept>
#include <utility>

namespace gb {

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
    boot_enabled = boot_rom && !boot_rom_.empty();
    if (!boot_enabled) {
        // DMG register values after the boot ROM has handed control to the
        // cartridge at 0x0100.
        io_[0x40] = 0x91; // LCD enabled, unsigned tile data, BG enabled
        io_[0x47] = 0xFC;
        io_[0x48] = 0xFF;
        io_[0x49] = 0xFF;
        io_[0x0F] = 0x01;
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
    if ((address >= 0xFF10 && address <= 0xFF26) || (address >= 0xFF30 && address <= 0xFF3F))
        return apu_.read(address);
    if (address == 0xFF00) {
        const u8 select = io_[0] & 0x30;
        u8 result = 0xCF;
        if ((select & 0x10) == 0)
            result &= static_cast<u8>((joypad_state_ >> 0) | 0xF0);
        if ((select & 0x20) == 0)
            result &= static_cast<u8>((joypad_state_ >> 4) | 0xF0);
        return static_cast<u8>(0xC0 | (select & 0x30) | (result & 0x0F));
    }
    if (address == 0xFF02)
        return static_cast<u8>(io_[2] | 0x7E);
    if (address == 0xFF04)
        return io_[4];
    if (address == 0xFF07)
        return static_cast<u8>(io_[7] | 0xF8);
    if (address == 0xFF0F)
        return static_cast<u8>(io_[0x0F] | 0xE0);
    if (address == 0xFF41)
        return static_cast<u8>(io_[0x41] | 0x80);
    if (address == 0xFF50)
        return static_cast<u8>(io_[0x50] | (boot_enabled ? 0 : 1));
    if (address == 0xFF03 || (address >= 0xFF08 && address <= 0xFF0E) || address == 0xFF15 ||
        address == 0xFF1F || (address >= 0xFF27 && address <= 0xFF2F) ||
        ((address >= 0xFF4C && address <= 0xFF7F) && address != 0xFF50)) {
        return 0xFF;
    }
    return io_[address - 0xFF00];
}

void memory_bus_t::write_io(const u16 address, const u8 value) noexcept {
    if ((address >= 0xFF10 && address <= 0xFF26) || (address >= 0xFF30 && address <= 0xFF3F)) {
        apu_.write(address, value);
        return;
    }
    if (address == 0xFF00) {
        const u8 old = read_io(address);
        io_[0] = static_cast<u8>(value & 0x30);
        joypad_interrupt_if_needed(old, read_io(address));
        return;
    }
    if (address == 0xFF04) {
        const u8 tac = io_[7];
        const unsigned bit = (tac & 3) == 0 ? 9 : (tac & 3) == 1 ? 3 : (tac & 3) == 2 ? 5 : 7;
        const bool old_input = (divider_ & (1u << bit)) != 0;
        divider_ = 0;
        io_[4] = 0;
        if (old_input && (io_[7] & 0x04) != 0)
            timer_increment();
        return;
    }
    if (address == 0xFF41) {
        io_[0x41] = static_cast<u8>((io_[0x41] & 0x87) | (value & 0x78));
        return;
    }
    if (address == 0xFF44)
        return;
    if (address == 0xFF05) {
        if (timer_reloaded_this_cycle_)
            return;
        io_[5] = value;
        timer_reload_delay_ = 0;
        return;
    }
    if (address == 0xFF06) {
        io_[6] = value;
        if (timer_reloaded_this_cycle_)
            io_[5] = value;
        return;
    }
    if (address == 0xFF07) {
        const auto old_tac = io_[7];
        const auto divider_bit = [](const u8 tac) {
            return (tac & 3) == 0 ? 9u : (tac & 3) == 1 ? 3u : (tac & 3) == 2 ? 5u : 7u;
        };
        const bool old_input =
            (old_tac & 0x04) != 0 && (divider_ & (1u << divider_bit(old_tac))) != 0;
        io_[7] = static_cast<u8>(value & 0x07);
        const bool new_input =
            (io_[7] & 0x04) != 0 && (divider_ & (1u << divider_bit(io_[7]))) != 0;
        if (old_input && !new_input) {
            timer_increment();
        }
        return;
    }
    if (address == 0xFF0F) {
        io_[0x0F] = static_cast<u8>(value & 0x1F);
        return;
    }
    if (address == 0xFF01) {
        io_[1] = value;
        return;
    }
    if (address == 0xFF02) {
        io_[2] = value;
        if ((value & 0x80) != 0) {
            serial_active_ = (value & 1) != 0; // External clock transfers need a link partner.
            serial_cycles_ = 0;
            serial_bits_ = 0;
        }
        return;
    }
    if (address == 0xFF50) {
        io_[0x50] = value;
        if (value != 0)
            boot_enabled = false;
        return;
    }
    if (address == 0xFF46) {
        io_[0x46] = value;
        dma_pending_source_ = static_cast<u16>(value) << 8;
        dma_startup_delay_ = 8;
        dma_pending_ = true;
        return;
    }
    if (address == 0xFF03 || (address >= 0xFF08 && address <= 0xFF0E) || address == 0xFF15 ||
        address == 0xFF1F || (address >= 0xFF27 && address <= 0xFF2F) ||
        ((address >= 0xFF4C && address <= 0xFF7F) && address != 0xFF50)) {
        return;
    }
    io_[address - 0xFF00] = value;
}

memory_bus_t::u8 memory_bus_t::read(const u16 address) const noexcept {
    // OAM DMA owns OAM and its source bus. The CPU may continue using the
    // other source bus; this is observable when DMA sources from VRAM.
    if (dma_active() && dma_blocks_cpu_address(address))
        return 0xFF;
    if (lcd_enabled_ && ppu_mode_ == 3 && address >= 0x8000 && address < 0xA000) {
        return 0xFF;
    }
    if (lcd_enabled_ && ppu_mode_ >= 2 && ppu_mode_ <= 3 && address >= 0xFE00 && address < 0xFEA0) {
        return 0xFF;
    }
    if (boot_enabled && address < boot_rom_.size() &&
        (boot_rom_.size() == 0x100 || address < 0x100 || address >= 0x200)) {
        return boot_rom_[address];
    }
    if (address < 0x8000 || (address >= 0xA000 && address < 0xC000)) {
        if (cartridge_)
            return cartridge_->read(address);
        return address < 0x8000 ? test_rom_[address] : 0xFF;
    }
    if (address < 0xA000)
        return vram_[address - 0x8000];
    if (address < 0xE000)
        return wram_[address - 0xC000];
    if (address < 0xFE00)
        return wram_[address - 0xE000];
    if (address < 0xFEA0)
        return oam_[address - 0xFE00];
    if (address < 0xFF00)
        return 0xFF;
    if (address < 0xFF80)
        return read_io(address);
    if (address < 0xFFFF)
        return hram_[address - 0xFF80];
    return interrupt_enable_;
}

void memory_bus_t::write(const u16 address, const u8 value) noexcept {
    const bool restarts_oam_dma = address == 0xFF46;
    if (dma_active() && dma_blocks_cpu_address(address) && !restarts_oam_dma)
        return;
    if (lcd_enabled_ && ppu_mode_ == 3 && address >= 0x8000 && address < 0xA000) {
        return;
    }
    if (lcd_enabled_ && ppu_mode_ >= 2 && ppu_mode_ <= 3 && address >= 0xFE00 && address < 0xFEA0) {
        return;
    }
    if (address < 0x8000 || (address >= 0xA000 && address < 0xC000)) {
        if (cartridge_)
            cartridge_->write(address, value);
        return;
    }
    if (address < 0xA000) {
        vram_[address - 0x8000] = value;
        return;
    }
    if (address < 0xE000) {
        wram_[address - 0xC000] = value;
        return;
    }
    if (address < 0xFE00) {
        wram_[address - 0xE000] = value;
        return;
    }
    if (address < 0xFEA0) {
        oam_[address - 0xFE00] = value;
        return;
    }
    if (address < 0xFF00)
        return;
    if (address < 0xFF80) {
        write_io(address, value);
        return;
    }
    if (address < 0xFFFF) {
        hram_[address - 0xFF80] = value;
        return;
    }
    interrupt_enable_ = value;
}

bool memory_bus_t::dma_blocks_cpu_address(const u16 address) const noexcept {
    if (address >= 0xFE00 && address < 0xFEA0)
        return true;

    const bool dma_uses_video_bus = dma_source_ >= 0x8000 && dma_source_ < 0xA000;
    if (dma_uses_video_bus)
        return address >= 0x8000 && address < 0xA000;

    // Cartridge ROM/RAM and WRAM (including echo RAM) share the external bus.
    return address < 0x8000 || (address >= 0xA000 && address < 0xFE00);
}

memory_bus_t::u16 memory_bus_t::read_u16(const u16 address) const noexcept {
    return static_cast<u16>(read(address) |
                            (static_cast<u16>(read(static_cast<u16>(address + 1))) << 8));
}

void memory_bus_t::write_u16(const u16 address, const u16 value) noexcept {
    write(address, static_cast<u8>(value));
    write(static_cast<u16>(address + 1), static_cast<u8>(value >> 8));
}

memory_bus_t::u8 memory_bus_t::read_unrestricted(const u16 address) const noexcept {
    if (boot_enabled && address < boot_rom_.size() &&
        (boot_rom_.size() == 0x100 || address < 0x100 || address >= 0x200)) {
        return boot_rom_[address];
    }
    if (address < 0x8000 || (address >= 0xA000 && address < 0xC000)) {
        if (cartridge_)
            return cartridge_->read(address);
        return address < 0x8000 ? test_rom_[address] : 0xFF;
    }
    if (address < 0xA000)
        return vram_[address - 0x8000];
    if (address < 0xE000)
        return wram_[address - 0xC000];
    if (address < 0xFE00)
        return wram_[address - 0xE000];
    if (address < 0xFEA0)
        return oam_[address - 0xFE00];
    if (address < 0xFF00)
        return 0xFF;
    if (address < 0xFF80)
        return read_io(address);
    if (address < 0xFFFF)
        return hram_[address - 0xFF80];
    return interrupt_enable_;
}

memory_bus_t::u8 memory_bus_t::read_ppu(const u16 address) const noexcept {
    return read_unrestricted(address);
}

void memory_bus_t::write_unrestricted(const u16 address, const u8 value) noexcept {
    if (address < 0x8000 || (address >= 0xA000 && address < 0xC000)) {
        if (cartridge_)
            cartridge_->write(address, value);
        return;
    }
    if (address < 0xA000) {
        vram_[address - 0x8000] = value;
    } else if (address < 0xE000) {
        wram_[address - 0xC000] = value;
    } else if (address < 0xFE00) {
        wram_[address - 0xE000] = value;
    } else if (address < 0xFEA0) {
        oam_[address - 0xFE00] = value;
    } else if (address >= 0xFF80 && address < 0xFFFF) {
        hram_[address - 0xFF80] = value;
    } else if (address == 0xFFFF) {
        interrupt_enable_ = value;
    }
}

void memory_bus_t::write_ppu(const u16 address, const u8 value) noexcept {
    if (address == 0xFF44) {
        io_[0x44] = value;
    } else if (address == 0xFF41) {
        io_[0x41] = value;
    } else {
        write_unrestricted(address, value);
    }
}

void memory_bus_t::set_ppu_state(const u8 mode, const bool lcd_enabled) noexcept {
    ppu_mode_ = static_cast<u8>(mode & 3);
    lcd_enabled_ = lcd_enabled;
}

void memory_bus_t::tick(const unsigned cycles) {
    for (unsigned cycle = 0; cycle < cycles; ++cycle) {
        if (cartridge_)
            cartridge_->tick();
        apu_.tick();
        timer_tick();
        if (serial_active_ && ++serial_cycles_ == 512) {
            serial_cycles_ = 0;
            if (++serial_bits_ == 8) {
                serial_active_ = false;
                serial_bits_ = 0;
                serial_output_.push_back(static_cast<char>(io_[1]));
                if (serial_callback_)
                    serial_callback_(static_cast<char>(io_[1]));
                io_[2] &= 0x7F;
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
        if (dma_active() && !dma_just_started) {
            if (++dma_phase_ == 4) {
                dma_phase_ = 0;
                u16 src = static_cast<u16>(dma_source_ + dma_index_);
                if (src >= 0xE000)
                    src = static_cast<u16>(src - 0x2000);
                oam_[dma_index_] = read_unrestricted(src);
                ++dma_index_;
            }
        }
    }
}

void memory_bus_t::timer_increment() noexcept {
    if (timer_reload_delay_ != 0)
        return;
    if (io_[5] == 0xFF) {
        io_[5] = 0;
        timer_reload_delay_ = 4;
    } else
        ++io_[5];
}

void memory_bus_t::timer_tick() noexcept {
    timer_reloaded_this_cycle_ = false;
    // Age an overflow from the previous T-cycle before detecting this
    // T-cycle's divider edge. A newly detected overflow therefore remains in
    // the zero/reload window for four complete T-cycles.
    if (timer_reload_delay_ != 0) {
        --timer_reload_delay_;
        if (timer_reload_delay_ == 0) {
            io_[5] = io_[6];
            timer_reloaded_this_cycle_ = true;
            request_interrupt(0x04);
        }
    }

    const u8 tac = io_[7];
    const unsigned bit = (tac & 3) == 0 ? 9 : (tac & 3) == 1 ? 3 : (tac & 3) == 2 ? 5 : 7;
    const bool old_input = (divider_ & (1u << bit)) != 0;
    ++divider_;
    io_[4] = static_cast<u8>(divider_ >> 8);
    const bool new_input = (divider_ & (1u << bit)) != 0;
    if (old_input && !new_input && (tac & 4) != 0)
        timer_increment();
}

void memory_bus_t::request_interrupt(const u8 mask) noexcept {
    io_[0x0F] = static_cast<u8>((io_[0x0F] | mask) & 0x1F);
}

void memory_bus_t::set_button(const button key, const bool pressed) noexcept {
    const u8 mask = static_cast<u8>(1u << static_cast<unsigned>(key));
    const u8 old = read_io(0xFF00);
    if (pressed)
        joypad_state_ &= static_cast<u8>(~mask);
    else
        joypad_state_ |= mask;
    joypad_interrupt_if_needed(old, read_io(0xFF00));
}

void memory_bus_t::joypad_interrupt_if_needed(const u8 old_value, const u8 new_value) noexcept {
    if ((old_value & 0x0F) != (new_value & 0x0F))
        request_interrupt(0x10);
}

std::string memory_bus_t::take_serial_output() noexcept {
    std::string output;
    output.swap(serial_output_);
    return output;
}

void memory_bus_t::set_serial_output_callback(void (*callback)(char)) noexcept {
    serial_callback_ = callback;
}

void memory_bus_t::load_save(const std::filesystem::path& path) {
    if (cartridge_)
        cartridge_->load_save(path);
}

void memory_bus_t::save(const std::filesystem::path& path) const {
    if (cartridge_)
        cartridge_->save(path);
}
} // namespace gb
