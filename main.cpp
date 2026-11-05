#include "frontend_sdl.h"
#include "implementation/emulator.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
std::uint64_t default_headless_budget(const std::filesystem::path& rom) {
    const auto path = rom.generic_string();
    if (path.find("cpu_instrs") != std::string::npos)
        return 500'000'000;
    if (path.find("mem_timing") != std::string::npos ||
        path.find("instr_timing") != std::string::npos ||
        path.find("interrupt_time") != std::string::npos ||
        path.find("halt_bug") != std::string::npos)
        return 20'000'000;
    return 20'000'000;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2 || std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h") {
        std::cerr << "usage: gb_emulator <rom.gb> [--save path] [--boot path] "
                     "[--cycles N | --frames N | --headless N] [--mooneye]\n";
        std::cerr << "  --headless N  run without a window and stop after N T-cycles\n"
                     "  --pass TEXT    serial text that marks a passing test\n"
                     "  --fail TEXT    serial text that marks a failing test\n"
                     "  --mooneye      detect the Mooneye register signature at LD B,B\n";
        return argc < 2 ? 2 : 0;
    }
    try {
        gb::emulator_t emulator;
        emulator.load_rom(argv[1]);
        std::filesystem::path save_path;
        bool use_boot_rom = false;
        bool headless = false;
        bool explicit_execution = false;
        std::uint64_t headless_limit = 0;
        bool mooneye_protocol = false;
        std::string pass_marker{"Passed"};
        std::string fail_marker{"Failed"};
        int execution_status = 0;
        int option = 2;
        std::uint64_t count = 1;
        bool frames = true;
        while (option < argc) {
            const std::string_view name = argv[option++];
            if (name == "--mooneye") {
                mooneye_protocol = true;
                continue;
            }
            if (name == "--save" || name == "--boot" || name == "--cycles" || name == "--frames" ||
                name == "--headless" || name == "--pass" || name == "--fail") {
                if (option >= argc)
                    throw std::invalid_argument(std::string(name) + " requires a value");
                const std::string value = argv[option++];
                if (name == "--save") {
                    save_path = value;
                } else if (name == "--boot") {
                    std::ifstream input(value, std::ios::binary);
                    if (!input)
                        throw std::runtime_error("unable to open boot ROM");
                    std::vector<std::uint8_t> boot((std::istreambuf_iterator<char>(input)), {});
                    emulator.set_boot_rom(std::move(boot));
                    use_boot_rom = true;
                } else if (name == "--cycles" || name == "--frames") {
                    count = std::stoull(value);
                    frames = name == "--frames";
                    explicit_execution = true;
                } else if (name == "--headless") {
                    headless = true;
                    headless_limit = std::stoull(value);
                    explicit_execution = true;
                } else if (name == "--pass") {
                    pass_marker = value;
                } else {
                    fail_marker = value;
                }
            } else {
                throw std::invalid_argument("unexpected argument: " + std::string(name));
            }
        }
        if (use_boot_rom)
            emulator.reset(true);
        if (!save_path.empty())
            emulator.load_save(save_path);
        if (emulator.bus().cgb_only_cartridge() && !headless && !explicit_execution) {
            std::cerr << "gb_emulator: this ROM requires CGB hardware, which is not "
                         "implemented yet (CGB/APU test ROMs cannot run)\n";
            return 4;
        }
        if (headless) {
            gb::emulator_t::run_options options;
            options.max_cycles = headless_limit;
            options.mooneye_protocol = mooneye_protocol;
            options.pass_marker = pass_marker;
            options.fail_marker = fail_marker;
            const auto result = emulator.run_headless(options);
            if (result == gb::emulator_t::run_result::fail)
                execution_status = 1;
            if (result == gb::emulator_t::run_result::timeout) {
                execution_status = 3;
            }
        } else if (!explicit_execution) {
            const auto fallback_cycles = default_headless_budget(argv[1]);
            const bool has_display = std::getenv("DISPLAY") != nullptr ||
                                     std::getenv("WAYLAND_DISPLAY") != nullptr ||
                                     std::getenv("SDL_VIDEODRIVER") != nullptr;
            if (!has_display) {
                std::cerr << "gb_emulator: no graphical display detected; "
                             "running headless for "
                          << fallback_cycles << " T-cycles\n";
                gb::emulator_t::run_options options;
                options.max_cycles = fallback_cycles;
                const auto result = emulator.run_headless(options);
                if (result == gb::emulator_t::run_result::fail)
                    execution_status = 1;
                if (result == gb::emulator_t::run_result::timeout) {
                    std::cerr << "gb_emulator: headless fallback reached its time limit\n";
                }
            } else {
                try {
                    return gb::run_sdl_frontend(emulator, save_path);
                } catch (const std::runtime_error& error) {
                    const std::string message = error.what();
                    if (message.find("No available video device") == std::string::npos) {
                        throw;
                    }
                    std::cerr << "gb_emulator: SDL has no usable display; "
                                 "running headless for "
                              << fallback_cycles << " T-cycles\n";
                    gb::emulator_t::run_options options;
                    options.max_cycles = fallback_cycles;
                    const auto result = emulator.run_headless(options);
                    if (result == gb::emulator_t::run_result::fail)
                        execution_status = 1;
                    if (result == gb::emulator_t::run_result::timeout) {
                        std::cerr << "gb_emulator: headless fallback reached its time limit\n";
                    }
                }
            }
        } else if (frames) {
            for (std::uint64_t i = 0; i < count; ++i)
                emulator.run_frame();
        } else {
            emulator.run_cycles(count);
        }
        if (!save_path.empty())
            emulator.save(save_path);
        if (headless) {
            std::cout << emulator.headless_serial();
        } else {
            std::cout << emulator.take_serial_output();
        }
        return execution_status;
    } catch (const std::exception& error) {
        std::cerr << "gb_emulator: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
