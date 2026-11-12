#include "emulator.h"

#include <cstdio>
#include <cstdlib>

namespace gb {

emulator_t::emulator_t() noexcept : bus_(), cpu_(bus_), ppu_(bus_) {}

void emulator_t::load_rom(const std::filesystem::path& path) {
    bus_.insert_cartridge(cartridge_t::from_file(path));
    reset();
}

void emulator_t::set_boot_rom(std::vector<memory_bus_t::u8> boot_rom) {
    bus_.set_boot_rom(std::move(boot_rom));
}

void emulator_t::load_save(const std::filesystem::path& path) {
    bus_.load_save(path);
}

void emulator_t::save(const std::filesystem::path& path) const {
    bus_.save(path);
}

void emulator_t::reset(const bool boot_rom) noexcept {
    bus_.reset(boot_rom);
    cpu_.reset(boot_rom ? cpu_t::reset_mode::boot_rom : cpu_t::reset_mode::post_boot);
    ppu_.reset();
    running_ = true;
    clock_cycles_ = 0;
    headless_serial_.clear();
}

void emulator_t::run_cycles(const cycles_t cycles) {
    for (cycles_t i = 0; i < cycles && running_; ++i, ++clock_cycles_) {
        // All devices advance on the same master T-cycle. The LR35902 runs
        // once at the end of each four-T-cycle machine cycle.
        bus_.tick();
        ppu_.tick();
        if ((clock_cycles_ & 3u) == 3) {
            cpu_.step();
        }
    }
}

void emulator_t::run_frame() {
    run_cycles(70224);
}

emulator_t::cycles_t emulator_t::run_instruction(const cycles_t max_cycles) {
    const cycles_t start = cpu_.instructions_retired();
    cycles_t executed = 0;
    while (cpu_.instructions_retired() == start && executed < max_cycles) {
        run_cycles(1);
        ++executed;
    }
    return executed;
}

emulator_t::run_result emulator_t::run_headless(const run_options& options) {
    headless_serial_.clear();
    for (cycles_t elapsed = 0; elapsed < options.max_cycles && running_; ++elapsed) {
        const std::uint16_t instruction_pc = cpu_.program_counter();
        const auto previous_cpu_cycle = cpu_.cycles();
        run_cycles(1);
        if (options.mooneye_protocol && cpu_.cycles() != previous_cpu_cycle &&
            bus_.read(instruction_pc) == 0x40) {
            const auto state = cpu_.snapshot();
            if (state.b == 3 && state.c == 5 && state.d == 8 && state.e == 13 && state.h == 21 &&
                state.l == 34) {
                return run_result::pass;
            }
            if (state.b == 0x42 && state.c == 0x42 && state.d == 0x42 && state.e == 0x42 &&
                state.h == 0x42 && state.l == 0x42) {
                if (std::getenv("GB_MOONEYE_DEBUG")) {
                    std::fprintf(stderr,
                                 "MOONEYE_FAIL pc=%04X af=%02X%02X bc=%02X%02X de=%02X%02X hl=%02X%02X sp=%04X "
                                 "ly=%02X stat=%02X lcdc=%02X lyc=%02X if=%02X ie=%02X div=%02X\n",
                                 state.pc, state.a, state.f, state.b, state.c, state.d, state.e, state.h,
                                 state.l, state.sp,
                                 bus_.read(0xFF44), bus_.read(0xFF41), bus_.read(0xFF40), bus_.read(0xFF45),
                                 bus_.read(0xFF0F), bus_.read(0xFFFF), bus_.read(0xFF04));
                }
                return run_result::fail;
            }
        }
        const auto output = bus_.take_serial_output();
        if (output.empty()) {
            continue;
        }
        headless_serial_ += output;
        if (options.serial_sink) {
            for (const char value : output) {
                options.serial_sink(value);
            }
        }
        if (!options.pass_marker.empty() && headless_serial_.contains(options.pass_marker)) {
            return run_result::pass;
        }
        if (!options.fail_marker.empty() && headless_serial_.contains(options.fail_marker)) {
            return run_result::fail;
        }
    }
    return running_ ? run_result::timeout : run_result::stopped;
}

} // namespace gb
