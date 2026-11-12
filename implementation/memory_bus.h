#ifndef GB_EMULATOR_MEMORY_BUS_H
#define GB_EMULATOR_MEMORY_BUS_H

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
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
    // Reports the PPU state to the bus. `oam_scan_row` is the row of OAM the
    // PPU is currently scanning (0-19) or 0xFF when it is not scanning OAM.
    void set_ppu_state(u8 mode, bool lcd_enabled, unsigned oam_scan_row = 0xFF) noexcept;
    // OAM/VRAM write blocking reported by the PPU. DMG hardware blocks writes
    // during slightly different windows than reads.
    void set_ppu_write_blocking(bool oam_blocked, bool vram_blocked) noexcept;
    [[nodiscard]] u8 read_ppu(u16 address) const noexcept;
    void write_ppu(u16 address, u8 value) noexcept;
    // PPU mode last reported to the bus (0-3); mirrors the STAT mode bits.
    [[nodiscard]] u8 ppu_mode() const noexcept {
        return ppu_mode_;
    }
    // DMG OAM corruption bug.
    //
    // The 16-bit increment/decrement unit of the CPU drives the address bus
    // even when the instruction performs no memory access of its own. While
    // the PPU scans OAM, any access to the OAM address range corrupts the
    // row of OAM that the PPU is reading.
    //
    // `oam_bug_read` and `oam_bug_write` perform a memory access that shares
    // its machine cycle with an increment/decrement unit access; `oam_bug_idu`
    // reports an increment/decrement unit access on its own. All three behave
    // like an ordinary access when the address is outside the OAM range.
    [[nodiscard]] u8 oam_bug_read(u16 address) noexcept;
    void oam_bug_write(u16 address, u8 value) noexcept;
    void oam_bug_idu(u16 address) noexcept;
    // Read a memory location as stored, bypassing CPU access restrictions
    // (OAM/VRAM PPU blocking, DMA blocking). For debugger inspection only.
    [[nodiscard]] u8 read_unrestricted(u16 address) const noexcept;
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
    // Serial output observer.
    //
    // The observer is called synchronously from tick() in the T-cycle in which
    // the serial port completed the byte, before the serial interrupt is
    // requested. The callable and everything it captures must stay valid until
    // the observer is replaced or cleared, or until the bus is destroyed: the
    // bus copies the callable but never owns what the callable captures. The
    // captured context is the caller's responsibility; register a callback
    // that captures by reference only for objects that outlive the bus (or
    // the registration). Registering an empty callable clears the
    // notification, and an observer may replace or clear itself from inside
    // the call.
    void set_serial_output_callback(std::function<void(char)> callback);
    void clear_serial_output_callback() noexcept;
    [[nodiscard]] bool serial_output_callback_registered() const noexcept {
        return static_cast<bool>(serial_output_callback_);
    }
    // Bus access observer.
    //
    // The observer is called synchronously from read() and write(), in the
    // machine cycle in which the CPU performs the access. It reports the
    // address, the value that was read or written and whether the access was
    // a write. The same rules as for the serial output observer apply: the
    // callable and everything it captures must stay valid until the observer
    // is replaced or cleared, or until the bus is destroyed.
    void set_access_observer(std::function<void(u16 address, u8 value, bool write)> observer);
    void clear_access_observer() noexcept;
    [[nodiscard]] bool access_observer_registered() const noexcept {
        return static_cast<bool>(access_observer_);
    }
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
    unsigned oam_scan_row_{0xFF};
    bool lcd_enabled_{};
    bool oam_write_blocked_{};
    bool vram_write_blocked_{};
    std::string serial_output_;
    std::function<void(char)> serial_output_callback_;
    std::function<void(u16 address, u8 value, bool write)> access_observer_;

    [[nodiscard]] u8 read_memory(u16 address) const noexcept;
    void write_memory(u16 address, u8 value) noexcept;
    [[nodiscard]] u8 read_io(u16 address) const noexcept;
    void write_io(u16 address, u8 value) noexcept;
    void write_unrestricted(u16 address, u8 value) noexcept;
    [[nodiscard]] bool dma_blocks_cpu_address(u16 address) const noexcept;
    [[nodiscard]] bool oam_scan_hits(u16 address) const noexcept;
    void apply_oam_write_corruption() noexcept;
    void apply_oam_read_corruption() noexcept;
    void apply_oam_read_idu_corruption() noexcept;
    [[nodiscard]] u16 oam_word(std::size_t row, unsigned index) const noexcept;
    void set_oam_word(std::size_t row, unsigned index, u16 value) noexcept;
    void timer_tick() noexcept;
    void timer_increment() noexcept;
    void joypad_interrupt_if_needed(u8 old_value, u8 new_value) noexcept;
};
} // namespace gb

#endif
