#ifndef GB_EMULATOR_EMULATOR_H
#define GB_EMULATOR_EMULATOR_H

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "cpu.h"
#include "hardware.h"
#include "memory_bus.h"
#include "ppu.h"

namespace gb {
class emulator_t {
  public:
    using cycles_t = std::uint64_t;

    emulator_t() noexcept;
    emulator_t(const emulator_t&) = delete;
    emulator_t& operator=(const emulator_t&) = delete;
    emulator_t(emulator_t&&) = delete;
    emulator_t& operator=(emulator_t&&) = delete;
    ~emulator_t() = default;
    // Which console to emulate. `automatic` picks the CGB for cartridges
    // that advertise CGB support (header $0143 bit 7) and the DMG otherwise.
    enum class model_preference : std::uint8_t { automatic, dmg, cgb };
    void set_model_preference(model_preference preference) noexcept {
        model_preference_ = preference;
    }
    [[nodiscard]] model_preference preferred_model() const noexcept {
        return model_preference_;
    }
    [[nodiscard]] hardware_model model() const noexcept {
        return bus_.model();
    }
    void load_rom(const std::filesystem::path& path);
    void set_boot_rom(std::vector<memory_bus_t::u8> boot_rom);
    void reset(bool boot_rom = false) noexcept;
    void load_save(const std::filesystem::path& path);

    // Save states. A state holds the complete machine (CPU, bus, PPU, APU,
    // cartridge registers, RAM and RTC) but not the ROM, so it can only be
    // loaded while the same ROM is loaded. load_state() leaves the machine
    // unchanged when the state is rejected (std::runtime_error).
    [[nodiscard]] std::vector<std::uint8_t> save_state();
    void load_state(std::span<const std::uint8_t> state);
    void save_state_file(const std::filesystem::path& path);
    void load_state_file(const std::filesystem::path& path);
    // Identifies the loaded ROM (title and global checksum) in a state.
    [[nodiscard]] std::string rom_identity() const;
    void save(const std::filesystem::path& path) const;
    void run_cycles(cycles_t cycles);
    void run_frame();
    // Execute exactly one CPU instruction, advancing the normal shared clock
    // (bus, PPU, CPU). If the CPU is halted or stopped with nothing to wake
    // it, time advances up to max_cycles without retiring an instruction.
    // Returns the number of T-cycles consumed.
    cycles_t run_instruction(cycles_t max_cycles = timing::master_clock_hz); // one emulated second
    enum class run_result { stopped, timeout, pass, fail };
    struct run_options {
        cycles_t max_cycles{timing::master_clock_hz}; // one emulated second
        std::string pass_marker{"Passed"};
        std::string fail_marker{"Failed"};
        bool mooneye_protocol{};
        // Optional sink for serial output produced during the run. It is
        // called with the bytes in the order they were completed, from the
        // serial byte buffer of the bus. The callable and everything it
        // captures must stay valid until run_headless() returns; the caller
        // owns them. Use set_serial_output_callback() instead to observe the
        // serial stream outside a run.
        std::function<void(char)> serial_sink;
    };
    [[nodiscard]] run_result run_headless(const run_options& options);
    void stop() noexcept {
        running_ = false;
    }
    [[nodiscard]] bool running() const noexcept {
        return running_;
    }
    [[nodiscard]] cpu_t& cpu() noexcept {
        return cpu_;
    }
    [[nodiscard]] const cpu_t& cpu() const noexcept {
        return cpu_;
    }
    [[nodiscard]] memory_bus_t& bus() noexcept {
        return bus_;
    }
    [[nodiscard]] const ppu_t::framebuffer& frame() const noexcept {
        return ppu_.frame();
    }
    [[nodiscard]] const ppu_t& ppu() const noexcept {
        return ppu_;
    }
    // Acknowledges the frame reported by ppu().frame_ready().
    void ppu_frame_consumed() noexcept {
        ppu_.clear_frame_ready();
    }
    [[nodiscard]] std::string take_serial_output() noexcept {
        return bus_.take_serial_output();
    }
    // Registers an observer for bytes completed by the serial port. The
    // ownership and lifetime contract is the one of
    // memory_bus_t::set_serial_output_callback(): the bus copies the
    // callable, the caller owns the captured context and must keep it valid
    // until the observer is replaced or cleared.
    void set_serial_output_callback(std::function<void(char)> callback) {
        bus_.set_serial_output_callback(std::move(callback));
    }
    void clear_serial_output_callback() noexcept {
        bus_.clear_serial_output_callback();
    }
    [[nodiscard]] const std::string& headless_serial() const noexcept {
        return headless_serial_;
    }

  private:
    void serialize(state_io& io);
    memory_bus_t bus_;
    cpu_t cpu_;
    ppu_t ppu_;
    bool running_{true};
    model_preference model_preference_{model_preference::automatic};
    // Master clock in dots (4.194304 MHz) and the CPU clock in CPU T-cycles
    // (equal at normal speed, twice the dot rate in CGB double speed).
    cycles_t clock_cycles_{};
    cycles_t cpu_clock_{};
    void cpu_phase();
    std::string headless_serial_;
};
} // namespace gb

#endif
