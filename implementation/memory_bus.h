#ifndef GB_EMULATOR_MEMORY_BUS_H
#define GB_EMULATOR_MEMORY_BUS_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "bit_util.h"
#include "apu.h"
#include "boot_timing.h"
#include "cartridge.h"
#include "hardware.h"

namespace gb {
// The console the emulator models. A CGB runs cartridges that advertise CGB
// support (header byte $0143 bit 7) in CGB mode and all others in DMG
// compatibility mode ("Non-CGB mode", KEY0 bit 2 set by the boot ROM).
enum class hardware_model : std::uint8_t { dmg, cgb };

class memory_bus_t {
  public:
    using u8 = std::uint8_t;
    using u16 = std::uint16_t;
    enum class button : u8 { right, left, up, down, a, b, select, start };

    memory_bus_t() noexcept = default;
    explicit memory_bus_t(std::unique_ptr<cartridge_t> cartridge) noexcept;

    void insert_cartridge(std::unique_ptr<cartridge_t> cartridge) noexcept;
    // Selects the console model; takes effect at the next reset().
    void set_model(hardware_model model) noexcept {
        model_ = model;
    }
    [[nodiscard]] hardware_model model() const noexcept {
        return model_;
    }
    // True on CGB hardware (in either CGB or DMG compatibility mode).
    [[nodiscard]] bool cgb_hardware() const noexcept {
        return model_ == hardware_model::cgb;
    }
    // True when the CGB enhancements are enabled (CGB mode). False on DMG
    // hardware and in DMG compatibility mode on a CGB.
    [[nodiscard]] bool cgb_mode() const noexcept {
        // SameBoy: compatibility mode when KEY0 bit 2 or bit 3 is set.
        return cgb_hardware() && (static_cast<unsigned>(key0_) & key0_compat_bits) == 0;
    }
    void reset(bool boot_rom = false) noexcept;
    // When the boot ROM of this model would hand control to the loaded
    // cartridge (the state reset() sets up when it skips the boot ROM).
    [[nodiscard]] boot_timing::handoff post_boot_handoff() const noexcept;
    void set_boot_rom(std::vector<u8> boot_rom);
    void disable_boot_rom() noexcept;
    [[nodiscard]] bool boot_rom_enabled() const noexcept {
        return boot_enabled;
    }
    // Not const: a read during OAM scan triggers the DMG OAM corruption bug.
    [[nodiscard]] u8 read(u16 address) noexcept;
    void write(u16 address, u8 value) noexcept;
    [[nodiscard]] u16 read_u16(u16 address) noexcept;
    void write_u16(u16 address, u16 value) noexcept;
    // Advance the shared hardware clock by the requested number of T-cycles.
    // Advance all bus-clocked peripherals by the requested T-cycles.
    void tick(unsigned cycles = 1);
    // Reports the PPU state to the bus. `oam_scan_row` is the row of OAM the
    // PPU is currently scanning (0-19) or no_oam_scan_row (0xFF) when it is
    // not scanning OAM.
    static constexpr unsigned no_oam_scan_row = 0xFF;
    void set_ppu_state(u8 mode, bool lcd_enabled, unsigned oam_scan_row = no_oam_scan_row) noexcept;
    // OAM/VRAM write blocking reported by the PPU. DMG hardware blocks writes
    // during slightly different windows than reads.
    void set_ppu_write_blocking(bool oam_blocked, bool vram_blocked) noexcept;
    [[nodiscard]] u8 read_ppu(u16 address) const noexcept;
    void write_ppu(u16 address, u8 value) noexcept;
    // DMG STAT write quirk: a CPU write to STAT behaves as if 0xFF had been
    // written for one cycle. The bus records the write; the PPU consumes the
    // flag on its next dot and evaluates the STAT interrupt line with every
    // source enabled once.
    [[nodiscard]] bool take_stat_write_glitch() noexcept {
        const bool glitch = stat_write_glitch_;
        stat_write_glitch_ = false;
        return glitch;
    }
    // CPU writes to the PPU rendering registers (LCDC, SCY, SCX, BGP, OBP0,
    // OBP1, WY, WX). The bus stores the value for CPU reads immediately and
    // queues the write for the PPU, which applies it with the register's
    // hardware write latency (see ppu_t). Returns the number of writes copied.
    struct ppu_register_write {
        u8 index; // register address - 0xFF00
        u8 value;
    };
    static constexpr std::size_t max_ppu_register_writes = 8;
    std::size_t take_ppu_register_writes(
        std::array<ppu_register_write, max_ppu_register_writes>& out) noexcept {
        const std::size_t count = ppu_write_count_;
        for (std::size_t i = 0; i < count; ++i) {
            out.at(i) = ppu_writes_.at(i);
        }
        ppu_write_count_ = 0;
        return count;
    }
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
        return dma_index_ < memory_map::oam_size;
    }
    [[nodiscard]] u8 interrupt_flags() const noexcept {
        return static_cast<u8>(std::get<io::offset(io::if_)>(io_) & irq::all);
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
        return cartridge_ ? cartridge_->debug_read_ram(offset) : memory_map::open_bus;
    }
    [[nodiscard]] bool cgb_only_cartridge() const noexcept {
        return cartridge_ != nullptr && cartridge_->metadata().cgb_only;
    }

    // --- CGB ----------------------------------------------------------------
    static constexpr unsigned key0_dmg_compat = 0x04;
    static constexpr unsigned key0_compat_bits = 0x0C;
    static constexpr std::size_t vram_bank_size = 0x2000;
    static constexpr std::size_t cram_size = std::size_t{cgb_palette::count} * cgb_palette::bytes;

    // PPU view of VRAM: `offset` is relative to 0x8000 (0-0x1FFF). Bank 1
    // exists only on CGB hardware.
    [[nodiscard]] u8 vram_byte(const unsigned bank, const u16 offset) const noexcept {
        return vram_.at(((bank & 1u) * vram_bank_size) + (offset % vram_bank_size));
    }
    // RGB555 colour `color` (0-3) of CGB palette `palette` (0-7) in
    // background (`object` = false) or object colour RAM. Bit 15 is ignored
    // by the hardware and cleared here.
    [[nodiscard]] u16 cram_color(const bool object, const unsigned palette, const unsigned color) const noexcept {
        const auto& ram = object ? obj_cram_ : bg_cram_;
        const std::size_t index = (std::size_t{palette % cgb_palette::count} * cgb_palette::bytes) +
                                  (std::size_t{color % cgb_palette::colors} * cgb_palette::bytes_per_color);
        return static_cast<u16>(make_u16(ram.at(index + 1), ram.at(index)) & rgb555_mask);
    }
    // Object priority mode (OPRI bit 0): 0 = by OAM index (CGB), 1 = by X
    // coordinate (DMG). Always 1 on DMG hardware.
    [[nodiscard]] bool object_priority_by_x() const noexcept {
        return !cgb_hardware() || (static_cast<unsigned>(opri_) & 1u) != 0;
    }
    // CPU-side CGB double speed (KEY1 bit 7).
    [[nodiscard]] bool double_speed() const noexcept {
        return double_speed_;
    }
    // KEY1 bit 0: a STOP instruction performs a speed switch.
    [[nodiscard]] bool speed_switch_armed() const noexcept {
        return cgb_mode() && (static_cast<unsigned>(key1_) & 1u) != 0;
    }
    // Performs the speed switch requested by KEY1 (called by STOP). The
    // CPU then pauses for `speed_switch_pause` machine cycles, during which
    // DIV does not count (Pan Docs, "FF4D — SPD").
    static constexpr unsigned speed_switch_pause = 2050;
    void perform_speed_switch() noexcept;
    // True while the CPU is paused: a VRAM DMA block is being copied or a
    // speed switch is in progress. The emulator does not clock the CPU then.
    [[nodiscard]] bool cpu_stalled() const noexcept {
        return hdma_stall_ != 0 || speed_switch_pause_ != 0;
    }
    // One CPU T-cycle in which the CPU is stalled by a VRAM DMA transfer
    // (the emulator calls this instead of clocking the CPU).
    void cpu_stall_tick() noexcept;
    // The CPU fetched an opcode. A pending VRAM DMA runs now, between the
    // fetch and the execution, as on hardware (SameBoy GB_cpu_run).
    void cpu_opcode_fetched() noexcept;
    // The emulator reports whether the CPU is halted: HBlank DMA blocks do not
    // start while the CPU is in HALT (Pan Docs, "Bit 7 = 1 — HBlank DMA").
    void set_cpu_halted(const bool halted) noexcept {
        cpu_halted_ = halted;
    }
    // Clocked once per dot (4.19 MHz) regardless of the CPU speed: the APU,
    // the cartridge (RTC) and VRAM DMA run in the dot domain on a CGB.
    void tick_dot_domain() noexcept;
    // Clocked once per CPU T-cycle (twice per dot in double speed): timer,
    // serial port and OAM DMA.
    void tick_cpu_domain() noexcept;
    // The PPU reports the start of HBlank (mode 0) on lines 0-143 and whether
    // the LCD is on, which is what an HBlank DMA block waits for.
    void ppu_hblank_started() noexcept;
    [[nodiscard]] u8 vram_bank() const noexcept {
        return vram_bank_;
    }
    [[nodiscard]] unsigned wram_bank() const noexcept {
        return wram_bank_;
    }

    // CGB palette RAM blocking reported by the PPU (mode 3).
    void set_cram_blocking(bool blocked) noexcept;

    // Save states: all bus state, the APU and the cartridge's mapper state.
    // Observers and pending serial text are not state and are kept as they
    // are; the cartridge ROM is not saved (the same ROM must be loaded).
    void serialize(state_io& io) {
        io.section("BUS ");
        io.value(model_);
        io.value(key0_);
        io.value(key1_);
        io.value(double_speed_);
        io.value(speed_switch_pause_);
        io.value(cpu_halted_);
        io.value(vram_bank_);
        io.value(wram_bank_);
        io.value(svbk_);
        io.value(cgb_fea0_);
        io.value(opri_);
        io.value(bcps_);
        io.value(ocps_);
        io.value(bg_cram_);
        io.value(obj_cram_);
        io.value(undocumented_);
        io.value(rp_);
        io.value(cram_blocked_);
        io.value(hdma_source_);
        io.value(hdma_dest_);
        io.value(hdma_length_);
        io.value(hdma_hblank_mode_);
        io.value(hdma_active_);
        io.value(hdma_requested_);
        io.value(hdma_request_delay_);
        io.value(hdma_stall_);
        io.value(hdma_elapsed_);
        io.value(hdma_bytes_left_);
        io.value(hdma_gdma_continue_);
        io.section("MEM ");
        io.value(test_rom_);
        io.bytes(boot_rom_);
        io.value(vram_);
        io.value(wram_);
        io.value(oam_);
        io.value(io_);
        io.value(hram_);
        io.value(interrupt_enable_);
        io.value(boot_enabled);
        io.value(divider_);
        io.value(timer_reload_delay_);
        io.value(timer_reloaded_this_cycle_);
        io.value(dma_source_);
        io.value(dma_pending_source_);
        io.value(dma_index_);
        io.value(dma_phase_);
        io.value(dma_startup_delay_);
        io.value(dma_pending_);
        io.value(serial_active_);
        io.value(serial_bits_);
        io.value(joypad_state_);
        io.value(ppu_mode_);
        io.value(oam_scan_row_);
        io.value(lcd_enabled_);
        io.value(oam_write_blocked_);
        io.value(vram_write_blocked_);
        io.value(stat_write_glitch_);
        io.value(ppu_writes_);
        io.value(ppu_write_count_);
        apu_.serialize(io);
        bool has_cartridge = cartridge_ != nullptr;
        io.value(has_cartridge);
        if (has_cartridge != (cartridge_ != nullptr)) {
            throw std::runtime_error("save state does not match the loaded cartridge");
        }
        if (cartridge_) {
            cartridge_->serialize(io);
        }
    }
    // Dots between STAT reporting mode 0 and an HBlank DMA block being
    // requested from the CPU (SameBoy display state 33). In double speed
    // STAT reports mode 0 one dot later while the request keeps its dot, so
    // the gap is one dot shorter (SameBoy; Mealybug hdma_timing-C).
    static constexpr unsigned hdma_hblank_request_dots = 2;
    static constexpr unsigned hdma_hblank_request_dots_double_speed = 1;

  private:
    // Bit 15 of a palette RAM colour is unused (Pan Docs, "LCD Color
    // Palettes (CGB only)").
    static constexpr unsigned rgb555_mask = 0x7FFF;
    // Eight 4 KiB WRAM banks; bank 0 is fixed at C000-CFFF.
    static constexpr std::size_t wram_banks = 8;
    // P1 button lines are active low: all eight buttons released.
    static constexpr u8 joypad_released = 0xFF;

    void load_post_boot_cgb_state() noexcept;
    [[nodiscard]] bool cgb_registers_enabled() const noexcept;
    [[nodiscard]] u8 read_cgb_io(u16 address) const noexcept;
    void write_cgb_io(u16 address, u8 value) noexcept;
    void write_hdma5(u8 value) noexcept;
    bool cram_blocked_{};
    void hdma_copy_byte() noexcept;
    [[nodiscard]] u8 hdma_source_byte(u16 address) const noexcept;
    void write_cram(bool object, u8 value) noexcept;
    [[nodiscard]] bool cram_blocked() const noexcept;
    [[nodiscard]] std::size_t wram_offset(u16 address) const noexcept;
    [[nodiscard]] static std::size_t fea0_index(u16 address) noexcept;

    hardware_model model_{hardware_model::dmg};
    u8 key0_{};
    u8 key1_{};
    bool double_speed_{};
    unsigned speed_switch_pause_{};
    bool cpu_halted_{};
    u8 vram_bank_{};
    unsigned wram_bank_{1};
    u8 svbk_{};                       // SVBK as written (bits 0-2)
    std::array<u8, memory_map::unusable_end - memory_map::unusable_start> cgb_fea0_{}; // FEA0-FEFF RAM on CGB-D
    u8 opri_{};
    u8 bcps_{};
    u8 ocps_{};
    std::array<u8, cram_size> bg_cram_{};
    std::array<u8, cram_size> obj_cram_{};
    std::array<u8, 4> undocumented_{}; // FF72-FF75
    u8 rp_{};
    // VRAM DMA (HDMA1-HDMA5). Addresses are the internal counters.
    u16 hdma_source_{};
    u16 hdma_dest_{};
    u8 hdma_length_{hdma5::length_mask}; // remaining blocks - 1 (bits 0-6)
    bool hdma_hblank_mode_{};
    bool hdma_active_{};   // an HBlank DMA is armed or a GDMA is running
    // A transfer is requested (GDMA started, or HBlank reached) and runs at
    // the CPU's next opcode fetch. An HBlank request becomes visible
    // hdma_hblank_request_dots after mode 0 starts.
    bool hdma_requested_{};
    unsigned hdma_request_delay_{};
    // The running transfer, in CPU T-cycles: the CPU is stalled while
    // hdma_stall_ != 0; hdma_elapsed_ schedules the byte copies.
    unsigned hdma_stall_{};
    unsigned hdma_elapsed_{};
    unsigned hdma_bytes_left_{};
    bool hdma_gdma_continue_{}; // unused, kept for the state layout
    std::unique_ptr<cartridge_t> cartridge_;
    apu_t apu_;
    std::array<u8, memory_map::rom_end> test_rom_{};
    std::vector<u8> boot_rom_;
    // Two 8 KiB VRAM banks (bank 1 only reachable on CGB hardware) and eight
    // 4 KiB WRAM banks (banks 2-7 only reachable in CGB mode).
    std::array<u8, 2 * vram_bank_size> vram_{};
    std::array<u8, wram_banks * memory_map::wram_bank_size> wram_{};
    std::array<u8, memory_map::oam_size> oam_{};
    std::array<u8, memory_map::io_end - memory_map::io_start> io_{};
    std::array<u8, memory_map::hram_size> hram_{};
    u8 interrupt_enable_{};
    bool boot_enabled{};
    u16 divider_{};
    u8 timer_reload_delay_{};
    bool timer_reloaded_this_cycle_{};
    u16 dma_source_{};
    u16 dma_pending_source_{};
    u16 dma_index_{memory_map::oam_size};
    unsigned dma_phase_{};
    u8 dma_startup_delay_{};
    bool dma_pending_{};
    bool serial_active_{};
    u8 serial_bits_{};
    u8 joypad_state_{joypad_released};
    u8 ppu_mode_{};
    unsigned oam_scan_row_{no_oam_scan_row};
    bool lcd_enabled_{};
    bool oam_write_blocked_{};
    bool vram_write_blocked_{};
    bool stat_write_glitch_{};
    std::array<ppu_register_write, max_ppu_register_writes> ppu_writes_{};
    std::size_t ppu_write_count_{};
    std::string serial_output_;
    std::function<void(char)> serial_output_callback_;
    std::function<void(u16 address, u8 value, bool write)> access_observer_;

    [[nodiscard]] u8 read_memory(u16 address) noexcept;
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
    void load_post_boot_vram() noexcept;
    void timer_tick() noexcept;
    void timer_increment() noexcept;
    void joypad_interrupt_if_needed(u8 old_value, u8 new_value) noexcept;
};
} // namespace gb

#endif
