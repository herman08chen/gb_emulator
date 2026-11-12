#ifndef GB_EMULATOR_EMULATOR_H
#define GB_EMULATOR_EMULATOR_H

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "cpu.h"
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
    void load_rom(const std::filesystem::path& path);
    void set_boot_rom(std::vector<memory_bus_t::u8> boot_rom);
    void reset(bool boot_rom = false) noexcept;
    void load_save(const std::filesystem::path& path);
    void save(const std::filesystem::path& path) const;
    void run_cycles(cycles_t cycles);
    void run_frame();
    // Execute exactly one CPU instruction, advancing the normal shared clock
    // (bus, PPU, CPU). If the CPU is halted or stopped with nothing to wake
    // it, time advances up to max_cycles without retiring an instruction.
    // Returns the number of T-cycles consumed.
    cycles_t run_instruction(cycles_t max_cycles = 4'194'304);
    enum class run_result { stopped, timeout, pass, fail };
    struct run_options {
        cycles_t max_cycles{4'194'304};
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
    memory_bus_t bus_;
    cpu_t cpu_;
    ppu_t ppu_;
    bool running_{true};
    cycles_t clock_cycles_{};
    std::string headless_serial_;
};
} // namespace gb

#endif
