#include "frontend_sdl.h"
#include "implementation/emulator.h"

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
std::uint64_t default_headless_budget(const std::filesystem::path& rom) {
    const auto path = rom.generic_string();
    if (path.contains("cpu_instrs")) {
        return 500'000'000;
    }
    if (path.contains("mem_timing") || path.contains("instr_timing") || path.contains("interrupt_time") || path.contains("halt_bug")) {
        return 20'000'000;
    }
    return 20'000'000;
}

std::uint32_t parse_u32(std::string_view value) {
    int base = 10;
    if (value.starts_with("0x") || value.starts_with("0X")) {
        base = 16;
        value.remove_prefix(2);
    }
    std::uint32_t parsed = 0;
    const auto* begin = value.data();
    const auto* end = value.data() + value.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed, base);
    if (ec != std::errc{} || ptr != end) {
        throw std::invalid_argument("invalid integer value: " + std::string(value));
    }
    return parsed;
}

std::pair<std::uint16_t, std::uint16_t> parse_memory_dump_spec(std::string_view spec) {
    const auto sep = spec.find(':');
    if (sep == std::string_view::npos) {
        throw std::invalid_argument("memory dump spec must be START:LENGTH");
    }
    const auto start = parse_u32(spec.substr(0, sep));
    const auto length = parse_u32(spec.substr(sep + 1));
    if (start > 0xFFFFu || length > 0x10000u || start + length > 0x10000u) {
        throw std::invalid_argument("memory dump range out of bounds");
    }
    return {static_cast<std::uint16_t>(start), static_cast<std::uint16_t>(length)};
}

void print_memory_dump(gb::emulator_t& emulator, std::uint16_t start, std::uint16_t length) {
    std::print("GB_MEMORY_DUMP {:04X} {:04X}\n", start, length);
    for (std::uint16_t i = 0; i < length; ++i) {
        const auto addr = static_cast<std::uint16_t>(start + i);
        const auto value = emulator.bus().read(addr);
        std::print("{:02X}", value);
        if ((i & 0x0Fu) == 0x0Fu || i + 1 == length) {
            std::print("\n");
        }
    }
    std::print("GB_MEMORY_DUMP_END\n");
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        // No ROM: open the window and let the user pick one.
        try {
            gb::emulator_t emulator;
            const auto result = gb::run_sdl_frontend(emulator, gb::frontend_options_t{});
            return result.exit_code;
        } catch (const std::exception& error) {
            std::println("gb_emulator: {}", error.what());
            std::println("usage: gb_emulator <rom.gb> [options]   (gb_emulator --help for details)");
            return 2;
        }
    }
    if (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h") {
        std::println("usage: gb_emulator [rom.gb] [--save path] [--boot path] [--cycles N | --frames N | --headless N] [--mooneye]");
        std::println("  (no arguments)      open the window without a ROM; use the toolbar to load one");
        std::println("  --save PATH         battery save file (window default: the ROM path with .sav)");
        std::println("  --headless N       run without a window and stop after N T-cycles");
        std::println("  --pass TEXT         serial text that marks a passing test");
        std::println("  --fail TEXT         serial text that marks a failing test");
        std::println("  --mooneye           detect the Mooneye register signature at LD B,B");
        std::println("  --dump-memory S:L   print memory range [S,S+L) as hex on exit (e.g. 0xA000:256)");
        std::println("  --model M           console: auto (default: CGB for CGB-flagged ROMs), dmg or cgb");
        return argc < 2 ? 2 : 0;
    }
    try {
        gb::emulator_t emulator;
        // The console model must be known before the ROM is loaded (reset).
        for (int i = 2; i + 1 < argc; ++i) {
            if (std::string_view(argv[i]) == "--model") {
                const std::string_view model = argv[i + 1];
                if (model == "dmg") {
                    emulator.set_model_preference(gb::emulator_t::model_preference::dmg);
                } else if (model == "cgb") {
                    emulator.set_model_preference(gb::emulator_t::model_preference::cgb);
                } else if (model != "auto") {
                    throw std::invalid_argument("--model must be auto, dmg or cgb");
                }
            }
        }
        emulator.load_rom(argv[1]);
        std::filesystem::path save_path;
        bool use_boot_rom = false;
        bool headless = false;
        bool explicit_execution = false;
        std::uint64_t headless_limit = 0;
        bool mooneye_protocol = false;
        std::string pass_marker{"Passed"};
        std::string fail_marker{"Failed"};
        std::optional<std::pair<std::uint16_t, std::uint16_t>> memory_dump;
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
            if (name == "--model") {
                ++option; // handled before the ROM was loaded
                continue;
            }
            if (name == "--save" || name == "--boot" || name == "--cycles" || name == "--frames" ||
                name == "--headless" || name == "--pass" || name == "--fail" || name == "--dump-memory") {
                if (option >= argc) {
                    throw std::invalid_argument(std::string(name) + " requires a value");
                }
                const std::string value = argv[option++];
                if (name == "--save") {
                    save_path = value;
                } else if (name == "--boot") {
                    std::ifstream input(value, std::ios::binary);
                    if (!input) {
                        throw std::runtime_error("unable to open boot ROM");
                    }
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
                } else if (name == "--fail") {
                    fail_marker = value;
                } else {
                    memory_dump = parse_memory_dump_spec(value);
                }
            } else {
                throw std::invalid_argument("unexpected argument: " + std::string(name));
            }
        }
        if (use_boot_rom) {
            emulator.reset(true);
        }
        if (!save_path.empty()) {
            emulator.load_save(save_path);
        }
        if (emulator.bus().cgb_only_cartridge() && emulator.model() != gb::hardware_model::cgb) {
            std::println("gb_emulator: this cartridge requires a Game Boy Color; running it on the "
                         "DMG model (--model dmg) shows its \"CGB required\" path");
        }
        if (headless) {
            gb::emulator_t::run_options options;
            options.max_cycles = headless_limit;
            options.mooneye_protocol = mooneye_protocol;
            options.pass_marker = pass_marker;
            options.fail_marker = fail_marker;
            const auto result = emulator.run_headless(options);
            if (result == gb::emulator_t::run_result::fail) {
                execution_status = 1;
            }
            if (result == gb::emulator_t::run_result::timeout) {
                execution_status = 3;
            }
        } else if (!explicit_execution) {
            const auto fallback_cycles = default_headless_budget(argv[1]);
            const bool has_display = std::getenv("DISPLAY") != nullptr ||
                                     std::getenv("WAYLAND_DISPLAY") != nullptr ||
                                     std::getenv("SDL_VIDEODRIVER") != nullptr;
            if (!has_display) {
                std::println("gb_emulator: no graphical display detected; running headless for "
                             "{} T-cycles",
                             fallback_cycles);
                gb::emulator_t::run_options options;
                options.max_cycles = fallback_cycles;
                const auto result = emulator.run_headless(options);
                if (result == gb::emulator_t::run_result::fail) {
                    execution_status = 1;
                }
                if (result == gb::emulator_t::run_result::timeout) {
                    std::println("gb_emulator: headless fallback reached its time limit");
                }
            } else {
                try {
                    const auto result = gb::run_sdl_frontend(
                        emulator, gb::frontend_options_t{argv[1], save_path, use_boot_rom});
                    if (!result.audio.audible()) {
                        // The frontend reported the failure details while it
                        // ran; this is the resulting state of the audio output.
                        std::println(stderr, "gb_emulator: {}", result.audio.describe());
                    }
                    return result.exit_code;
                } catch (const std::runtime_error& error) {
                    const std::string message = error.what();
                    if (!message.contains("No available video device")) {
                        throw;
                    }
                    std::println("gb_emulator: SDL has no usable display; running headless for "
                                 "{} T-cycles",
                                 fallback_cycles);
                    gb::emulator_t::run_options options;
                    options.max_cycles = fallback_cycles;
                    const auto result = emulator.run_headless(options);
                    if (result == gb::emulator_t::run_result::fail) {
                        execution_status = 1;
                    }
                    if (result == gb::emulator_t::run_result::timeout) {
                        std::println("gb_emulator: headless fallback reached its time limit");
                    }
                }
            }
        } else if (frames) {
            for (std::uint64_t i = 0; i < count; ++i) {
                emulator.run_frame();
            }
        } else {
            emulator.run_cycles(count);
        }
        if (!save_path.empty()) {
            emulator.save(save_path);
        }
        if (headless) {
            std::print("{}", emulator.headless_serial());
        } else {
            std::print("{}", emulator.take_serial_output());
        }
        if (memory_dump) {
            print_memory_dump(emulator, memory_dump->first, memory_dump->second);
        }
        return execution_status;
    } catch (const std::exception& error) {
        std::println("gb_emulator: {}", error.what());
        return 1;
    }
    return 0;
}
