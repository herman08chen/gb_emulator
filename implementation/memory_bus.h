#ifndef GB_EMULATOR_MEMORY_BUS_H
#define GB_EMULATOR_MEMORY_BUS_H

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "apu.h"
#include "cartridge.h"

namespace gb {
class memory_bus_t {
  public:
    using u8 = std::uint8_t;
    using u16 = std::uint16_t;
    enum class button : u8 { right, left, up, down, a, b, select, start };

    memory_bus_t() noexcept = default;
    explicit memory_bus_t(std::unique_ptr<cartridge_t> cartridge) noexcept;

    void insert_cartridge(std::unique_ptr<cartridge_t> cartridge) noexcept;
    void reset(bool boot_rom = false) noexcept;
    void set_boot_rom(std::vector<u8> boot_rom);
    void disable_boot_rom() noexcept;
    [[nodiscard]] bool boot_rom_enabled() const noexcept {
        return boot_enabled;
    }
    [[nodiscard]] u8 read(u16 address) const noexcept;
    void write(u16 address, u8 value) noexcept;
    [[nodiscard]] u16 read_u16(u16 address) const noexcept;
    void write_u16(u16 address, u16 value) noexcept;
    // Advance the shared hardware clock by the requested number of T-cycles.
    // Advance all bus-clocked peripherals by the requested T-cycles.
    void tick(unsigned cycles = 1);
    void set_ppu_state(u8 mode, bool lcd_enabled) noexcept;
    [[nodiscard]] u8 read_ppu(u16 address) const noexcept;
    void write_ppu(u16 address, u8 value) noexcept;
    void set_button(button key, bool pressed) noexcept;
    [[nodiscard]] bool dma_active() const noexcept {
        return dma_index_ < 0xA0;
    }
    [[nodiscard]] u8 interrupt_flags() const noexcept {
        return io_[0x0F] & 0x1F;
    }
    [[nodiscard]] u8 interrupt_enable() const noexcept {
        return interrupt_enable_;
    }
    void request_interrupt(u8 mask) noexcept;
    [[nodiscard]] std::string take_serial_output() noexcept;
    [[nodiscard]] std::vector<std::int16_t> take_audio_samples() noexcept {
        return apu_.take_samples();
    }
    void set_serial_output_callback(void (*callback)(char)) noexcept;
    void load_save(const std::filesystem::path& path);
    void save(const std::filesystem::path& path) const;
    [[nodiscard]] const cartridge_t* cartridge() const noexcept {
        return cartridge_.get();
    }
    [[nodiscard]] u8 debug_read_cartridge_ram(const std::size_t offset) const noexcept {
        return cartridge_ ? cartridge_->debug_read_ram(offset) : 0xFF;
    }
    [[nodiscard]] bool cgb_only_cartridge() const noexcept {
        return cartridge_ != nullptr && cartridge_->metadata().cgb_only;
    }

  private:
    std::unique_ptr<cartridge_t> cartridge_;
    apu_t apu_;
    std::array<u8, 0x8000> test_rom_{};
    std::vector<u8> boot_rom_;
    std::array<u8, 0x2000> vram_{};
    std::array<u8, 0x2000> wram_{};
    std::array<u8, 0xA0> oam_{};
    std::array<u8, 0x80> io_{};
    std::array<u8, 0x7F> hram_{};
    u8 interrupt_enable_{};
    bool boot_enabled{};
    u16 divider_{};
    u8 timer_reload_delay_{};
    bool timer_reloaded_this_cycle_{};
    u16 dma_source_{};
    u16 dma_pending_source_{};
    u16 dma_index_{0xA0};
    unsigned dma_phase_{};
    u8 dma_startup_delay_{};
    bool dma_pending_{};
    bool serial_active_{};
    u16 serial_cycles_{};
    u8 serial_bits_{};
    u8 joypad_state_{0xFF};
    u8 ppu_mode_{};
    bool lcd_enabled_{};
    std::string serial_output_;
    void (*serial_callback_)(char){};

    [[nodiscard]] u8 read_io(u16 address) const noexcept;
    void write_io(u16 address, u8 value) noexcept;
    [[nodiscard]] u8 read_unrestricted(u16 address) const noexcept;
    void write_unrestricted(u16 address, u8 value) noexcept;
    [[nodiscard]] bool dma_blocks_cpu_address(u16 address) const noexcept;
    void timer_tick() noexcept;
    void timer_increment() noexcept;
    void joypad_interrupt_if_needed(u8 old_value, u8 new_value) noexcept;
};
} // namespace gb

#endif
