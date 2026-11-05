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
    enum class run_result { stopped, timeout, pass, fail };
    struct run_options {
        cycles_t max_cycles{4'194'304};
        std::string pass_marker{"Passed"};
        std::string fail_marker{"Failed"};
        bool mooneye_protocol{};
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
    [[nodiscard]] std::string take_serial_output() noexcept {
        return bus_.take_serial_output();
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
