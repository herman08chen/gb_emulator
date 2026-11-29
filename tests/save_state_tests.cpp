// Save-state tests.
//
// The main check is determinism across emulators: emulator A runs a ROM to
// an arbitrary T-cycle (not frame aligned) and saves; a fresh emulator B
// runs the same ROM to a *different* point, loads the state, and then both
// run on with the same input. Any state member that serialize() misses
// differs between A and B (B's copy comes from its own, different history),
// so the frames, the audio and the complete re-saved states must agree.
//
// The ROM-based cases use the test ROMs fetched by
// tools/fetch_test_assets.sh and are skipped (with a note) when absent.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <print>
#include <stdexcept>
#include <string>
#include <vector>

#include "../implementation/emulator.h"

namespace {
int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures;
        std::println(stderr, "FAIL: {}", what);
    }
}

using preference = gb::emulator_t::model_preference;

// A fixed, cycle-exact input pattern so that A and B see the same buttons.
void run_with_input(gb::emulator_t& emulator, const std::uint64_t cycles, std::uint64_t& clock) {
    using button = gb::memory_bus_t::button;
    constexpr std::uint64_t chunk = 4567;
    for (std::uint64_t done = 0; done < cycles; done += chunk) {
        const auto phase = (clock / 50'000) % 8;
        emulator.bus().set_button(button::a, phase == 1 || phase == 5);
        emulator.bus().set_button(button::start, phase == 3);
        emulator.bus().set_button(button::down, phase == 6);
        emulator.run_cycles(std::min(chunk, cycles - done));
        clock += std::min(chunk, cycles - done);
    }
}

void determinism_case(const std::filesystem::path& rom, const preference model, const std::uint64_t split,
                      const std::uint64_t perturb, const std::uint64_t after) {
    const auto label = rom.filename().string() + (model == preference::cgb ? " [cgb]" : " [dmg]");
    if (!std::filesystem::exists(rom)) {
        std::println("skip: {} (run tools/fetch_test_assets.sh)", rom.string());
        return;
    }
    gb::emulator_t a;
    a.set_model_preference(model);
    a.load_rom(rom);
    std::uint64_t clock_a = 0;
    run_with_input(a, split, clock_a);
    const auto state = a.save_state();
    (void)a.bus().take_audio_samples(); // queued output is not part of a state
    (void)a.take_serial_output();

    gb::emulator_t b;
    b.set_model_preference(model == preference::cgb ? preference::dmg : preference::cgb);
    b.load_rom(rom);
    std::uint64_t clock_b = 0;
    run_with_input(b, perturb, clock_b);
    b.load_state(state);
    (void)b.take_serial_output();
    check(b.save_state() == state, label + ": state differs right after loading");

    // Continue both with the same input timeline.
    clock_b = clock_a;
    std::vector<std::int16_t> audio_a;
    std::vector<std::int16_t> audio_b;
    std::string serial_a;
    std::string serial_b;
    for (std::uint64_t done = 0; done < after; done += 70224) {
        run_with_input(a, 70224, clock_a);
        run_with_input(b, 70224, clock_b);
        auto sa = a.bus().take_audio_samples();
        auto sb = b.bus().take_audio_samples();
        audio_a.insert(audio_a.end(), sa.begin(), sa.end());
        audio_b.insert(audio_b.end(), sb.begin(), sb.end());
        serial_a += a.take_serial_output();
        serial_b += b.take_serial_output();
    }
    check(a.frame() == b.frame(), label + ": frames differ after loading the state");
    check(a.ppu().color_frame() == b.ppu().color_frame(), label + ": colour frames differ");
    check(audio_a == audio_b, label + ": audio differs");
    check(serial_a == serial_b, label + ": serial output differs");
    check(a.save_state() == b.save_state(), label + ": machine states diverged");
    std::println("ok: {} (state {} bytes)", label, state.size());
}

void rejection_cases(const std::filesystem::path& rom, const std::filesystem::path& other) {
    if (!std::filesystem::exists(rom) || !std::filesystem::exists(other)) {
        std::println("skip: rejection cases (test ROMs missing)");
        return;
    }
    gb::emulator_t emulator;
    emulator.load_rom(rom);
    emulator.run_cycles(1'000'000);
    const auto good = emulator.save_state();

    gb::emulator_t foreign;
    foreign.load_rom(other);
    foreign.run_cycles(1'000'000);
    const auto before = foreign.save_state();
    bool threw = false;
    try {
        foreign.load_state(good);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check(threw, "a state of another ROM is rejected");
    check(foreign.save_state() == before, "a rejected state leaves the machine unchanged");

    // Truncated and corrupted states: rejected, machine restored.
    for (const auto cut : {std::size_t{4}, std::size_t{40}, good.size() / 2, good.size() - 1}) {
        const std::vector<std::uint8_t> truncated(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(cut));
        const auto prior = emulator.save_state();
        threw = false;
        try {
            emulator.load_state(truncated);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw, "a truncated state (" + std::to_string(cut) + " bytes) is rejected");
        check(emulator.save_state() == prior, "a truncated state leaves the machine unchanged");
    }
    auto trailing = good;
    trailing.push_back(0);
    threw = false;
    try {
        emulator.load_state(trailing);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check(threw, "a state with trailing bytes is rejected");

    // File round trip.
    const auto path = std::filesystem::temp_directory_path() / "gb_save_state_test.state";
    emulator.save_state_file(path);
    emulator.run_cycles(500'000);
    emulator.load_state_file(path);
    // The rejected loads above restored the machine to `good`, which the
    // file holds, so loading the file must give exactly that machine.
    check(emulator.save_state() == good, "file round trip restores the saved machine");
    const auto reloaded = emulator.save_state();
    emulator.load_state_file(path);
    check(emulator.save_state() == reloaded, "loading the same file twice gives the same machine");
    std::filesystem::remove(path);
    std::println("ok: rejection and file cases");
}
} // namespace

int main() {
    const std::filesystem::path root = GB_SOURCE_DIR;
    const auto external = root / "test-roms" / "external";
    const auto blargg = external / "gb-test-roms";
    const auto mooneye = root / "test-roms" / "mooneye" / "mts-20260714-0944-31510e1";

    // PPU mid-frame, DMG and CGB colour, MBC1 banking, APU, timers, DMA,
    // OAM bug, MBC5 and HDMA-capable CGB code. Split points are odd so the
    // state is taken mid-instruction, mid-line and mid-DMA.
    determinism_case(external / "dmg-acid2.gb", preference::dmg, 1'234'567, 777'777, 2'000'000);
    determinism_case(external / "cgb-acid2.gbc", preference::cgb, 1'234'567, 777'777, 2'000'000);
    determinism_case(external / "mealybug-roms" / "m3_scx_low_3_bits.gb", preference::dmg, 2'345'679, 123'457, 1'500'000);
    determinism_case(external / "mealybug-roms" / "m3_scy_change2.gb", preference::cgb, 2'345'679, 123'457, 1'500'000);
    determinism_case(blargg / "cpu_instrs" / "cpu_instrs.gb", preference::dmg, 9'876'543, 1'111'111, 6'000'000);
    determinism_case(blargg / "cpu_instrs" / "cpu_instrs.gb", preference::cgb, 9'876'543, 1'111'111, 6'000'000);
    determinism_case(blargg / "dmg_sound" / "dmg_sound.gb", preference::dmg, 5'555'557, 2'222'223, 4'000'000);
    determinism_case(blargg / "cgb_sound" / "cgb_sound.gb", preference::cgb, 5'555'557, 2'222'223, 4'000'000);
    determinism_case(blargg / "oam_bug" / "oam_bug.gb", preference::dmg, 3'333'331, 1'000'003, 3'000'000);
    determinism_case(blargg / "interrupt_time" / "interrupt_time.gb", preference::cgb, 1'000'001, 500'001, 2'000'000);
    determinism_case(mooneye / "acceptance" / "oam_dma_timing.gb", preference::dmg, 400'001, 100'003, 1'000'000);
    determinism_case(mooneye / "emulator-only" / "mbc5" / "rom_8Mb.gb", preference::cgb, 600'001, 100'003, 1'000'000);
    determinism_case(mooneye / "emulator-only" / "mbc1" / "ram_256kb.gb", preference::dmg, 600'001, 100'003, 1'000'000);
    determinism_case(mooneye / "emulator-only" / "mbc2" / "ram.gb", preference::dmg, 600'001, 100'003, 1'000'000);

    rejection_cases(external / "dmg-acid2.gb", external / "cgb-acid2.gbc");

    if (failures != 0) {
        std::println(stderr, "{} save-state check(s) failed", failures);
        return 1;
    }
    std::println("all save-state checks passed");
    return 0;
}
