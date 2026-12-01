#include "emulator.h"

#include "byte_io.h"
#include "cgb_compat_palettes.h"
#include "hardware.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iterator>
#include <print>
#include <stdexcept>
#include <type_traits>

namespace gb {
namespace {
// T-cycle of the machine cycle (0-3) after which a halted CPU samples the
// interrupt lines. The CPU itself runs after T-cycle 3.
constexpr std::uint64_t halt_sample_phase = 1;

// Mooneye test protocol: a test ends by executing LD B,B and reports
// success with the Fibonacci numbers 3, 5, 8, 13, 21, 34 in B, C, D, E, H
// and L, or failure with 0x42 in all six.
constexpr std::uint8_t ld_b_b_opcode = 0x40;
constexpr std::array<std::uint8_t, 6> mooneye_pass_registers{3, 5, 8, 13, 21, 34};
constexpr std::uint8_t mooneye_fail_register = 0x42;
// The DMG boot ROM's header check starts its sum at $19 (see
// cpu_t::load_dmg_post_boot_flags).
constexpr unsigned dmg_header_check_seed = 0x19;
} // namespace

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
    hardware_model model = hardware_model::dmg;
    switch (model_preference_) {
    case model_preference::dmg:
        break;
    case model_preference::cgb:
        model = hardware_model::cgb;
        break;
    case model_preference::automatic:
        if (const auto* cartridge = bus_.cartridge();
            cartridge != nullptr &&
            (static_cast<unsigned>(cartridge->read(cart_header::cgb_flag)) & cart_header::cgb_flag_compatible) != 0) {
            model = hardware_model::cgb;
        }
        break;
    }
    bus_.set_model(model);
    bus_.reset(boot_rom);
    cpu_.reset(boot_rom ? cpu_t::reset_mode::boot_rom : cpu_t::reset_mode::post_boot);
    if (const auto* cartridge = bus_.cartridge();
        model == hardware_model::dmg && !bus_.boot_rom_enabled() && cartridge != nullptr) {
        unsigned sum = dmg_header_check_seed;
        for (std::uint16_t address = cart_header::title; address < cart_header::header_checksum; ++address) {
            sum += cartridge->read(address);
        }
        cpu_.load_dmg_post_boot_flags(static_cast<std::uint8_t>(sum), cartridge->read(cart_header::header_checksum));
    }
    if (model == hardware_model::cgb && !bus_.boot_rom_enabled()) {
        const auto* cartridge = bus_.cartridge();
        const auto checksum =
            cartridge != nullptr ? cgb_compat::title_checksum(cgb_compat::header_info(*cartridge)) : std::uint8_t{0};
        cpu_.load_cgb_post_boot_registers(!bus_.cgb_mode(), checksum);
    }
    ppu_.reset();
    if (!bus_.boot_rom_enabled()) {
        // The boot ROM switched the LCD on part way through its run: bring the
        // PPU from the start of a frame to its position at the hand-off.
        for (auto dots = boot_timing::frame_position(bus_.post_boot_handoff()); dots != 0; --dots) {
            ppu_.tick();
        }
        ppu_.clear_frame_ready();
    }
    running_ = true;
    clock_cycles_ = 0;
    cpu_clock_ = 0;
    headless_serial_.clear();
}

// Runs the CPU side of one CPU T-cycle after the CPU-clocked peripherals
// have advanced: the CPU executes at the end of each four-T-cycle machine
// cycle unless a VRAM DMA block or a speed switch has paused it.
void emulator_t::cpu_phase() {
    const auto phase = cpu_clock_ & 3u;
    ++cpu_clock_;
    if (bus_.cpu_stalled()) {
        bus_.cpu_stall_tick();
        return;
    }
    // HALT wake-up sampling (SameBoy GB_cpu_run). A halted DMG samples IF/IE
    // two T-cycles into the machine cycle and acts at its end. A halted CGB
    // samples them at the start of the machine cycle, i.e. right after the
    // previous CPU step, and acts at its end: an interrupt raised in the
    // first half of a machine cycle wakes a DMG in that cycle but a CGB one
    // cycle later (Mooneye intr_1_2_timing-GS, which real CGBs fail).
    const bool cgb = bus_.cgb_hardware();
    if (!cgb && phase == halt_sample_phase) {
        cpu_.latch_halt_wakeup();
    }
    if (phase == 3) {
        cpu_.step();
        bus_.set_cpu_halted(cpu_.is_halted());
        if (cgb) {
            cpu_.latch_halt_wakeup();
        }
    }
}

void emulator_t::run_cycles(const cycles_t cycles) {
    for (cycles_t i = 0; i < cycles && running_; ++i, ++clock_cycles_) {
        // `cycles` counts dots (4.194304 MHz). At normal speed every device
        // advances on the same master T-cycle: peripherals, PPU, then the
        // CPU. In CGB double speed the CPU domain (CPU, timer, serial, OAM
        // DMA) runs two T-cycles per dot while the PPU, APU and VRAM DMA
        // keep the dot rate.
        bus_.tick_dot_domain();
        bus_.tick_cpu_domain();
        if (bus_.double_speed()) {
            cpu_phase();
            bus_.tick_cpu_domain();
        }
        ppu_.tick();
        cpu_phase();
    }
}

void emulator_t::run_frame() {
    run_cycles(timing::dots_per_frame);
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
            bus_.read(instruction_pc) == ld_b_b_opcode) {
            const auto state = cpu_.snapshot();
            const std::array registers{state.b, state.c, state.d, state.e, state.h, state.l};
            if (registers == mooneye_pass_registers) {
                return run_result::pass;
            }
            if (std::ranges::all_of(registers,
                                    [](const std::uint8_t value) { return value == mooneye_fail_register; })) {
                if (std::getenv("GB_MOONEYE_DEBUG")) {
                    std::println(stderr,
                                 "MOONEYE_FAIL pc={:04X} af={:02X}{:02X} bc={:02X}{:02X} de={:02X}{:02X} "
                                 "hl={:02X}{:02X} sp={:04X} ly={:02X} stat={:02X} lcdc={:02X} lyc={:02X} "
                                 "if={:02X} ie={:02X} div={:02X}",
                                 state.pc, state.a, state.f, state.b, state.c, state.d, state.e, state.h,
                                 state.l, state.sp,
                                 bus_.read(io::ly), bus_.read(io::stat), bus_.read(io::lcdc), bus_.read(io::lyc),
                                 bus_.read(io::if_), bus_.read(io::ie), bus_.read(io::div));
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

namespace {
constexpr std::array state_magic{'G', 'B', 'S', 'T', 'A', 'T', 'E', '1'};
using state_magic_t = std::remove_const_t<decltype(state_magic)>;
// Bump when the layout of any serialize() changes.
// 2: the APU wave channel state changed (2 MHz timer, sample buffer, model).
constexpr std::uint32_t state_version = 2;
} // namespace

std::string emulator_t::rom_identity() const {
    const auto* cartridge = bus_.cartridge();
    if (cartridge == nullptr) {
        return "(no cartridge)";
    }
    const auto byte = [cartridge](const std::uint16_t address) {
        return static_cast<unsigned>(cartridge->read(address));
    };
    return std::format("{} {:02X}{:02X}{:02X} {}", cartridge->metadata().title, byte(cart_header::header_checksum),
                       byte(cart_header::global_checksum), byte(cart_header::global_checksum + 1),
                       cartridge->metadata().rom_size);
}

void emulator_t::serialize(state_io& io) {
    io.section("EMU ");
    io.value(running_);
    io.value(model_preference_);
    io.value(clock_cycles_);
    io.value(cpu_clock_);
    bus_.serialize(io);
    cpu_.serialize(io);
    ppu_.serialize(io);
    io.section("END ");
}

std::vector<std::uint8_t> emulator_t::save_state() {
    state_io io;
    auto magic = state_magic;
    auto version = state_version;
    auto identity = rom_identity();
    std::vector<std::uint8_t> identity_bytes(identity.begin(), identity.end());
    io.value(magic);
    io.value(version);
    io.bytes(identity_bytes);
    serialize(io);
    return io.data();
}

void emulator_t::load_state(const std::span<const std::uint8_t> state) {
    {
        // Validate the header before touching the machine.
        state_io header(state);
        state_magic_t magic{};
        std::uint32_t version = 0;
        std::vector<std::uint8_t> identity;
        header.value(magic);
        if (magic != state_magic) {
            throw std::runtime_error("not a save state of this emulator");
        }
        header.value(version);
        if (version != state_version) {
            throw std::runtime_error(std::format("save state version {} is not supported (this build: {})",
                                                 version, state_version));
        }
        header.bytes(identity);
        if (std::string(identity.begin(), identity.end()) != rom_identity()) {
            throw std::runtime_error("save state belongs to another ROM (" +
                                     std::string(identity.begin(), identity.end()) + ")");
        }
    }
    // Apply it; on any error restore the machine as it was.
    const auto backup = save_state();
    try {
        state_io io(state);
        state_magic_t magic{};
        std::uint32_t version = 0;
        std::vector<std::uint8_t> identity;
        io.value(magic);
        io.value(version);
        io.bytes(identity);
        serialize(io);
        if (!io.at_end()) {
            throw std::runtime_error("save state has trailing data");
        }
    } catch (...) {
        state_io restore(backup);
        state_magic_t magic{};
        std::uint32_t version = 0;
        std::vector<std::uint8_t> identity;
        restore.value(magic);
        restore.value(version);
        restore.bytes(identity);
        serialize(restore);
        throw;
    }
    headless_serial_.clear();
}

void emulator_t::save_state_file(const std::filesystem::path& path) {
    const auto data = save_state();
    const auto temporary = path.string() + ".tmp";
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        write_bytes(file, data);
        if (!file) {
            throw std::runtime_error("unable to write " + temporary);
        }
    }
    std::filesystem::rename(temporary, path);
}

void emulator_t::load_state_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("unable to open " + path.string());
    }
    const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    load_state(data);
}

} // namespace gb
