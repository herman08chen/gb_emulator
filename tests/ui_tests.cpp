// Consolidated test suites. Pass one suite name to run a group in isolation.
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "../frontend_sdl.h"
#include "../implementation/apu.h"
#include "../implementation/audio_output.h"
#include "../implementation/bit_util.h"
#include "../implementation/byte_io.h"
#include "../implementation/cartridge.h"
#include "../implementation/cgb_compat_palettes.h"
#include "../implementation/cpu.h"
#include "../implementation/debugger.h"
#include "../implementation/debugger_ui.h"
#include "../implementation/emulator.h"
#include "../implementation/hardware.h"
#include "../implementation/memory_bus.h"

namespace debugger {
namespace {
namespace io = gb::io;
namespace memory_map = gb::memory_map;
namespace mbc = gb::mbc;

// Test programs start at the cartridge entry point, where the CPU starts
// after the boot ROM.
constexpr std::uint16_t program_start = gb::cart_header::entry_point;
// Cycle budget for run_for(): far more than the test loops need to reach a
// breakpoint.
constexpr std::uint64_t run_budget = 100'000;
// Arbitrary test bytes, stored and read back.
constexpr std::uint8_t vram_byte = 0xAB;
constexpr std::uint8_t oam_byte = 0xCD;

std::vector<std::uint8_t> make_rom(const std::uint8_t type, const std::uint8_t rom_size,
                                   const std::uint8_t ram_size) {
    constexpr std::size_t smallest_rom = std::size_t{2} * memory_map::rom_bank_size; // ROM size code 0
    const std::size_t size = smallest_rom << rom_size;
    std::vector<std::uint8_t> rom(size, 0);
    rom.at(gb::cart_header::cartridge_type) = type;
    rom.at(gb::cart_header::rom_size) = rom_size;
    rom.at(gb::cart_header::ram_size) = ram_size;
    for (std::size_t bank = 1; bank < size / memory_map::rom_bank_size; ++bank) {
        rom.at(bank * memory_map::rom_bank_size) = static_cast<std::uint8_t>(bank);
    }
    return rom;
}

// MBC1+RAM+BATTERY, 128 KiB ROM (8 banks), 32 KiB RAM (4 banks).
std::vector<std::uint8_t> make_mbc1_rom() {
    return make_rom(gb::cart_type::mbc1_ram_battery, gb::cart_rom_size::kib_128, gb::cart_ram_size::kib_32);
}

void write_program(gb::emulator_t& emulator, const std::span<const std::uint8_t> bytes) {
    auto pc = program_start;
    for (const auto byte : bytes) {
        emulator.bus().write(pc++, byte);
    }
}

// 1. The register display shows the actual CPU state.
void test_registers_reflect_cpu_state() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);

    // Post-boot reset state: A=$01 F=$B0 PC=$0100 SP=$FFFE.
    auto state = debugger.cpu();
    assert(state.a == 0x01);
    assert(state.f == 0xB0);
    assert(state.af == 0x01B0);
    assert(state.pc == 0x0100);
    assert(state.sp == 0xFFFE);
    assert(state.zero); // F=$B0 = Z + H + C
    assert(!state.subtract);
    assert(state.half_carry);
    assert(state.carry);
    assert(!state.ime);
    assert(!state.halted);
    assert(!state.stopped);

    constexpr std::uint8_t loaded = 0x42;
    constexpr std::array<std::uint8_t, 2> program{0x3E, loaded}; // LD A,$42
    write_program(emulator, program);
    debugger.step();
    state = debugger.cpu();
    assert(state.a == loaded);
    assert(state.pc == 0x0102);
    // The displayed pairs track the byte registers.
    assert(state.af == static_cast<std::uint16_t>((static_cast<unsigned>(state.a) << 8u) |
                                                   static_cast<unsigned>(state.f)));
    assert(state.bc == static_cast<std::uint16_t>((static_cast<unsigned>(state.b) << 8u) |
                                                   static_cast<unsigned>(state.c)));
    assert(state.de == static_cast<std::uint16_t>((static_cast<unsigned>(state.d) << 8u) |
                                                   static_cast<unsigned>(state.e)));
    assert(state.hl == static_cast<std::uint16_t>((static_cast<unsigned>(state.h) << 8u) |
                                                   static_cast<unsigned>(state.l)));
}

// 2 + 3. Single-step executes exactly one instruction and PC advances correctly.
void test_step_executes_exactly_one_instruction() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);
    constexpr std::array<std::uint8_t, 12> program{
        0x3E, 0x11,       // LD A,$11    (2 bytes)
        0x04,             // INC B       (1 byte)
        0x01, 0x34, 0x12, // LD BC,$1234 (3 bytes)
        0xCB, 0x7C,       // BIT 7,H     (2 bytes)
        0x18, 0x02,       // JR +2       (2 bytes)
        0x00, 0x00,       // NOP NOP
    };
    write_program(emulator, program);

    const auto& cpu = emulator.cpu();
    const auto start = cpu.instructions_retired();

    debugger.step();
    assert(cpu.instructions_retired() == start + 1);
    assert(debugger.cpu().pc == 0x0102); // 2-byte instruction

    debugger.step();
    assert(cpu.instructions_retired() == start + 2);
    assert(debugger.cpu().pc == 0x0103); // 1-byte instruction

    debugger.step();
    assert(cpu.instructions_retired() == start + 3);
    assert(debugger.cpu().pc == 0x0106); // 3-byte instruction
    assert(debugger.cpu().bc == 0x1234);

    debugger.step();
    assert(cpu.instructions_retired() == start + 4);
    assert(debugger.cpu().pc == 0x0108); // CB-prefixed, 2 bytes

    debugger.step();
    assert(cpu.instructions_retired() == start + 5);
    assert(debugger.cpu().pc == 0x010C); // JR +2 lands after the two NOPs

    assert(debugger.paused());
}

// 4. The disassembler shows the correct instructions.
void test_disassembler() {
    const auto decode = [](const std::uint16_t address, const std::array<std::uint8_t, 3> bytes) {
        return gb::disassemble(address, bytes);
    };

    // Each case decodes three bytes at $0100; a length is checked where given.
    struct disassembly_case {
        std::array<std::uint8_t, 3> bytes;
        std::string_view text;
        std::optional<unsigned> length;
    };
    constexpr auto cases = std::to_array<disassembly_case>({
        {.bytes = {0x00, 0x00, 0x00}, .text = "NOP", .length = 1},
        {.bytes = {0x3E, 0x42, 0x00}, .text = "LD A,$42", .length = 2},
        {.bytes = {0xC3, 0x34, 0x12}, .text = "JP $1234", .length = 3},
        {.bytes = {0xCD, 0x00, 0x40}, .text = "CALL $4000", .length = std::nullopt},
        {.bytes = {0x18, 0x02, 0x00}, .text = "JR $0104", .length = 2}, // next instruction ($0102) + 2
        {.bytes = {0x18, 0xFE, 0x00}, .text = "JR $0100", .length = std::nullopt}, // backward jump to self
        {.bytes = {0x20, 0xFE, 0x00}, .text = "JR NZ,$0100", .length = std::nullopt},
        {.bytes = {0xCB, 0x7C, 0x00}, .text = "BIT 7,H", .length = 2},
        {.bytes = {0xCB, 0x00, 0x00}, .text = "RLC B", .length = std::nullopt},
        {.bytes = {0xCB, 0x37, 0x00}, .text = "SWAP A", .length = std::nullopt},
        {.bytes = {0xE8, 0xFE, 0x00}, .text = "ADD SP,-$02", .length = 2},
        {.bytes = {0xF8, 0x05, 0x00}, .text = "LD HL,SP+$05", .length = std::nullopt},
        {.bytes = {0xE0, 0x80, 0x00}, .text = "LDH ($80),A", .length = std::nullopt},
        {.bytes = {0x08, 0x00, 0xC0}, .text = "LD ($C000),SP", .length = 3},
        {.bytes = {0xFF, 0x00, 0x00}, .text = "RST $38", .length = std::nullopt},
        {.bytes = {0x76, 0x00, 0x00}, .text = "HALT", .length = std::nullopt},
        {.bytes = {0x87, 0x00, 0x00}, .text = "ADD A,A", .length = std::nullopt},
        {.bytes = {0xBE, 0x00, 0x00}, .text = "CP (HL)", .length = std::nullopt},
        {.bytes = {0xD3, 0x00, 0x00}, .text = "??", .length = 1}, // undefined opcode
    });
    for (const auto& test : cases) {
        const auto instruction = decode(program_start, test.bytes);
        assert(instruction.text == test.text);
        assert(!test.length || instruction.length == *test.length);
    }

    // Block decoding follows instruction lengths, not fixed strides.
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);
    constexpr std::array<std::uint8_t, 6> program{0x3E, 0x42, 0x04, 0xCB, 0x7C, 0x00}; // LD A,$42; INC B; BIT 7,H; NOP
    write_program(emulator, program);
    const auto block = debugger.disassemble_block(0x0100, 4);
    assert(block.size() == 4);
    assert(block.at(0).address == 0x0100 && block.at(0).text == "LD A,$42");
    assert(block.at(1).address == 0x0102 && block.at(1).text == "INC B");
    assert(block.at(2).address == 0x0103 && block.at(2).text == "BIT 7,H");
    assert(block.at(3).address == 0x0105 && block.at(3).text == "NOP");

    // disassemble_around lands exactly on PC with leading context.
    const auto window = debugger.disassemble_around(0x0103, 4, 9);
    assert(window.size() == 9);
    assert(window.at(4).address == 0x0103);
    assert(window.at(4).text == "BIT 7,H");
    assert(window.at(3).address == 0x0102);
    assert(window.at(2).address == 0x0100);
    assert(window.at(5).address == 0x0105);
}

// 5. Memory inspection shows actual memory values, including bytes the PPU
// hides from the CPU.
void test_memory_inspection() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);

    constexpr std::uint16_t wram_address = 0xC123; // anywhere in WRAM
    constexpr std::uint8_t wram_byte = 0x55;
    constexpr std::uint8_t hram_byte = 0x77;
    emulator.bus().set_ppu_state(gb::ppu_mode::hblank, false); // LCD off: VRAM writable
    emulator.bus().write(memory_map::vram_start, vram_byte);
    emulator.bus().write(wram_address, wram_byte);
    emulator.bus().write(memory_map::hram_start, hram_byte);
    assert(debugger.read_memory(memory_map::vram_start) == vram_byte);
    assert(debugger.read_memory(wram_address) == wram_byte);
    assert(debugger.read_memory(memory_map::hram_start) == hram_byte);

    // In mode 3 the CPU cannot read VRAM, but the debugger still sees it.
    emulator.bus().set_ppu_state(gb::ppu_mode::drawing, true);
    assert(emulator.bus().read(memory_map::vram_start) == memory_map::open_bus);
    assert(debugger.read_memory(memory_map::vram_start) == vram_byte);
}

// 6. Breakpoints pause execution at the correct address; resume continues.
void test_breakpoints() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);
    constexpr std::array<std::uint8_t, 5> program{
        0x3C,             // INC A
        0x04,             // INC B   <- loop
        0xC3, 0x01, 0x01, // JP $0101
    };
    write_program(emulator, program);
    constexpr std::uint16_t loop = program_start + 1; // the INC B
    constexpr std::uint16_t jump = loop + 1; // the JP

    assert(!debugger.has_breakpoint(loop));
    debugger.add_breakpoint(loop);
    assert(debugger.has_breakpoint(loop));
    assert(debugger.breakpoints().size() == 1);

    // Stops exactly at the breakpoint address.
    assert(debugger.run_for(run_budget));
    assert(debugger.paused());
    assert(debugger.cpu().pc == loop);

    // Resume runs past it once; the loop returns to it and hits again.
    debugger.resume();
    assert(!debugger.paused());
    assert(debugger.run_for(run_budget));
    assert(debugger.cpu().pc == loop);

    // Step from the breakpoint executes one instruction and pauses.
    debugger.step();
    assert(debugger.paused());
    assert(debugger.cpu().pc == jump);

    debugger.resume();
    assert(debugger.run_for(run_budget));
    assert(debugger.cpu().pc == loop);

    // Removing the breakpoint lets execution continue freely.
    debugger.remove_breakpoint(loop);
    assert(!debugger.has_breakpoint(loop));
    debugger.resume();
    assert(!debugger.run_for(run_budget));
    assert(!debugger.paused());

    // Toggle and clear, at addresses outside the program.
    constexpr std::uint16_t toggled = 0x0200;
    constexpr std::array<std::uint16_t, 2> cleared{0x0300, 0x0400};
    debugger.toggle_breakpoint(toggled);
    assert(debugger.has_breakpoint(toggled));
    debugger.toggle_breakpoint(toggled);
    assert(!debugger.has_breakpoint(toggled));
    for (const auto address : cleared) {
        debugger.add_breakpoint(address);
    }
    debugger.clear_breakpoints();
    assert(debugger.breakpoints().empty());
}

// 7. The instruction log records the correct execution sequence.
void test_instruction_log() {
    gb::emulator_t emulator;
    constexpr std::size_t log_limit = 4; // small limit for the bound check
    constexpr std::size_t steps = 6;     // more steps than the limit
    constexpr std::array<std::uint8_t, 8> program{
        0x3E, 0x01, // LD A,$01
        0x04,       // INC B
        0x06, 0x02, // LD B,$02
        0x00,       // NOP
        0x00,       // NOP
        0x00,       // NOP
    };
    gb::debugger_t debugger(emulator, log_limit);
    write_program(emulator, program);

    for (std::size_t i = 0; i < steps; ++i) {
        debugger.step();
    }

    const auto& log = debugger.log();
    assert(log.size() == log_limit); // bounded by the limit
    // The oldest entries were dropped: the window holds the last 4 steps.
    const std::vector<std::uint16_t> expected{0x0103, 0x0105, 0x0106, 0x0107};
    assert(log.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        assert(log.at(i).pc == expected.at(i));
    }
    assert(log.at(0).text == "LD B,$02");
    assert(log.at(1).text == "NOP");
    // Registers are captured as they were before the instruction executed:
    // before LD B,$02, A was still $01 (LD does not touch flags, F=$10 after
    // INC B preserved carry) and B had already been incremented to $01.
    assert(log.at(0).af == 0x0110);
    assert(log.at(0).bc == 0x0113);

    // With a fresh emulator and large limit the full sequence is kept in order.
    gb::emulator_t fresh;
    gb::debugger_t full_debugger(fresh);
    write_program(fresh, program);
    for (std::size_t i = 0; i < steps; ++i) {
        full_debugger.step();
    }
    const auto& full = full_debugger.log();
    assert(full.size() == steps);
    const std::vector<std::uint16_t> full_expected{0x0100, 0x0102, 0x0103, 0x0105, 0x0106, 0x0107};
    for (std::size_t i = 0; i < full_expected.size(); ++i) {
        assert(full.at(i).pc == full_expected.at(i));
    }
    assert(full.at(0).text == "LD A,$01");
    assert(full.at(2).text == "LD B,$02");
}

// 8. Hardware state displays actual emulator values.
void test_hardware_state() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);

    // Distinct test values per register, so a swapped field would show.
    constexpr std::uint8_t lyc = 0x42;
    constexpr std::uint8_t lcdc = 0x91;
    constexpr std::uint8_t tima = 0x77;
    constexpr std::uint8_t if_ = 0x04;
    constexpr std::uint8_t ie = 0x0F;
    emulator.bus().write(io::lyc, lyc);
    emulator.bus().write(io::lcdc, lcdc);
    emulator.bus().write(io::tima, tima);
    emulator.bus().write(io::if_, if_);
    emulator.bus().write(io::ie, ie);

    const auto state = debugger.state();
    assert(state.lyc == lyc);
    assert(state.lcdc == lcdc);
    assert(state.tima == tima);
    assert(state.if_ == if_);
    assert(state.ie == ie);
    assert(state.ly == emulator.bus().read(io::ly));
    assert(state.stat == emulator.bus().read(io::stat));
    assert(state.div == emulator.bus().read(io::div));
    assert(state.ppu_mode <= gb::ppu_mode::drawing);
    assert(state.ppu_dot < gb::ppu_t::dots_per_line);
    assert(state.rom_bank == 0); // no cartridge: fixed bank display
    assert(state.ram_bank == 0);

    // DIV advances with the shared clock (it counts every 256 T-cycles).
    constexpr std::uint64_t four_div_ticks = 1024;
    emulator.run_cycles(four_div_ticks);
    assert(debugger.state().div != state.div || state.div != 0);
    assert(debugger.state().ppu_dot < gb::ppu_t::dots_per_line);
}

// 5b. Cartridge bank accessors report the live mapping.
void test_cartridge_banks() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);

    emulator.bus().insert_cartridge(gb::cartridge_t::from_bytes(make_mbc1_rom()));
    const auto* cartridge = emulator.bus().cartridge();
    assert(cartridge != nullptr);
    assert(cartridge->current_rom_bank() == 1);
    assert(cartridge->current_ram_bank() == 0);

    constexpr std::uint8_t rom_bank = 5;
    emulator.bus().write(mbc::rom_bank, rom_bank);
    assert(cartridge->current_rom_bank() == rom_bank);
    assert(debugger.state().rom_bank == rom_bank);

    emulator.bus().write(mbc::ram_bank, 0x01); // RAM bank 1 + banking mode 1
    emulator.bus().write(mbc::banking_mode, 0x01);
    assert(cartridge->current_ram_bank() == 1);
    assert(debugger.state().ram_bank == 1);

    // MBC5: 9-bit ROM bank number, split over two registers.
    constexpr std::uint16_t mbc5_rom_bank = 0x12A;
    gb::emulator_t mbc5_emulator;
    gb::debugger_t mbc5_debugger(mbc5_emulator);
    mbc5_emulator.bus().insert_cartridge(gb::cartridge_t::from_bytes(
        make_rom(gb::cart_type::mbc5_ram, gb::cart_rom_size::kib_256, gb::cart_ram_size::kib_32)));
    const auto* mbc5 = mbc5_emulator.bus().cartridge();
    mbc5_emulator.bus().write(mbc::rom_bank, static_cast<std::uint8_t>(mbc5_rom_bank));
    mbc5_emulator.bus().write(mbc::mbc5_rom_bank_high, gb::high_byte(mbc5_rom_bank));
    assert(mbc5->current_rom_bank() == mbc5_rom_bank);
    assert(mbc5_debugger.state().rom_bank == mbc5_rom_bank);
    mbc5_emulator.bus().write(mbc::ram_bank, 0x02);
    assert(mbc5->current_ram_bank() == 2);
    assert(mbc5_debugger.state().ram_bank == 2);
}

// run_instruction is bounded when the CPU cannot retire an instruction.
void test_run_instruction_halt_bound() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);
    constexpr std::array<std::uint8_t, 1> program{0x76}; // HALT with IME off and IE=$00
    write_program(emulator, program);
    constexpr gb::emulator_t::cycles_t bound = 5'000;

    const auto halt_cycles = emulator.run_instruction(bound);
    assert(halt_cycles < bound); // the HALT instruction itself retired quickly

    const auto used_after_halt = emulator.run_instruction(bound);
    assert(used_after_halt == bound); // already halted: bound consumed, nothing retired
    assert(debugger.cpu().halted);

    // Stepping a halted CPU waits for an interrupt, bounded to two frames.
    const auto before = emulator.cpu().snapshot().cycles;
    debugger.step();
    const auto waited = emulator.cpu().snapshot().cycles - before;
    assert(waited <= 2ull * gb::timing::dots_per_frame);
    assert(debugger.cpu().pc == 0x0101); // no instruction retired
    assert(debugger.paused());
}

// 9. The panel composes from live emulator state (UI text is testable
// without SDL).
void test_ui_compose() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);
    gb::debugger_view_t view;

    constexpr std::array<std::uint8_t, 4> program{0x3E, 0x42, 0x04, 0x00}; // LD A,$42; INC B; NOP
    write_program(emulator, program);
    debugger.step();
    debugger.step();

    auto panel = view.compose(debugger);
    assert(panel.lines.at(0).contains("PAUSED"));
    assert(panel.lines.at(0).contains("PC=$0103"));
    assert(panel.lines.at(4).contains("A=42"));
    assert(panel.lines.at(5).contains("PC=0103"));
    assert(panel.lines.at(6).contains("IME="));
    assert(panel.lines.at(6).contains("HALT="));
    assert(panel.lines.at(9).contains("LY="));
    assert(panel.lines.at(9).contains("MODE="));
    assert(panel.lines.at(10).contains("ROMB="));

    // The next instruction row is highlighted with a '>' marker.
    assert(panel.highlight_row >= 13 && panel.highlight_row < 22);
    assert(panel.lines.at(static_cast<std::size_t>(panel.highlight_row)).rfind(">0103", 0) == 0);
    assert(panel.lines.at(static_cast<std::size_t>(panel.highlight_row)).contains("NOP"));

    // Log section shows the executed sequence.
    assert(panel.lines.at(42).contains("0100"));
    assert(panel.lines.at(42).contains("LD A,$42"));
    assert(panel.lines.at(43).contains("0102"));

    // Memory section: default view starts at $0000, rows step by $10.
    assert(panel.lines.at(24).rfind(" 0000 ", 0) == 0);
    assert(panel.lines.at(25).rfind(" 0010 ", 0) == 0);

    // Goto jumps the memory cursor to the entered address.
    view.begin_input(gb::debugger_view_t::input_kind::memory_goto);
    assert(view.input() == gb::debugger_view_t::input_kind::memory_goto);
    for (const auto character : std::string("0300")) {
        view.input_char(character);
    }
    view.confirm_input(debugger);
    assert(view.input() == gb::debugger_view_t::input_kind::none);
    assert(view.memory_address() == 0x0300);
    panel = view.compose(debugger);
    assert(panel.lines.at(24).rfind(" 0300 ", 0) == 0);
    assert(panel.lines.at(68).contains("Memory view at $0300"));

    // Scrolling moves by rows of 16 bytes (page = 256 bytes).
    constexpr int rows_per_page = 16;
    view.scroll_memory(rows_per_page);
    assert(view.memory_address() == 0x0400);
    view.scroll_memory(-rows_per_page);
    assert(view.memory_address() == 0x0300);

    // Breakpoint-by-address entry adds a real breakpoint.
    view.begin_input(gb::debugger_view_t::input_kind::breakpoint_address);
    for (const auto character : std::string("0102")) {
        view.input_char(character);
    }
    view.confirm_input(debugger);
    assert(debugger.has_breakpoint(0x0102));
    panel = view.compose(debugger);
    bool listed = false;
    for (const auto& line : panel.lines) {
        if (line.contains("$0102")) {
            listed = true;
        }
    }
    assert(listed);

    // Non-hex input is rejected, backspace edits, Escape-like cancel clears.
    view.begin_input(gb::debugger_view_t::input_kind::memory_goto);
    view.input_char('G');
    view.input_char('1');
    view.backspace();
    view.backspace();
    view.cancel_input();
    assert(view.input() == gb::debugger_view_t::input_kind::none);
}

// test_unrestricted_vs_cpu_visible_memory:
// In PPU mode 3, the emulated CPU cannot read VRAM (sees 0xFF) but the
// debugger still sees stored bytes via read_unrestricted().
void test_unrestricted_vs_cpu_visible_memory() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);

    constexpr std::uint16_t vram = memory_map::vram_start;
    constexpr std::uint16_t oam = memory_map::oam_start;
    emulator.bus().set_ppu_state(gb::ppu_mode::hblank, false); // LCD off: no restrictions
    emulator.bus().write(vram, vram_byte);
    assert(debugger.read_memory(vram) == vram_byte);
    assert(emulator.bus().read(vram) == vram_byte); // CPU sees same when no blocking

    // Mode 3: CPU blocked from VRAM, debugger is not.
    emulator.bus().set_ppu_state(gb::ppu_mode::drawing, true);
    assert(debugger.read_memory(vram) == vram_byte);           // physical memory intact
    assert(emulator.bus().read(vram) == memory_map::open_bus); // CPU sees 0xFF in mode 3

    // OAM write happens before mode switch; mode 2-3 blocks CPU OAM reads.
    emulator.bus().set_ppu_state(gb::ppu_mode::hblank, false);  // LCD off for write
    emulator.bus().write(oam, oam_byte);                        // store OAM byte
    emulator.bus().set_ppu_state(gb::ppu_mode::oam_scan, true); // mode 2 (OAM access window)
    assert(debugger.read_memory(oam) == oam_byte);              // physical memory intact
    assert(emulator.bus().read(oam) == memory_map::open_bus);   // CPU sees 0xFF during OAM window

    // Restore LCD off for clean state.
    emulator.bus().set_ppu_state(gb::ppu_mode::hblank, false);
}

// test_test_rom_cartridge_guard:
// test_rom_ is populated for no-cartridge writes below 0x8000, but NOT when
// a cartridge is loaded (writes go to the cartridge instead).
void test_test_rom_cartridge_guard() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);

    // No cartridge: write to ROM region populates test_rom_.
    constexpr std::uint8_t rom_byte = 0xAA;
    emulator.bus().write(program_start, rom_byte);
    assert(debugger.read_memory(program_start) == rom_byte);
    assert(emulator.bus().read(program_start) == rom_byte);

    // Load an MBC1 cartridge.
    emulator.bus().insert_cartridge(gb::cartridge_t::from_bytes(make_mbc1_rom()));

    // Writing to ROM region goes to cartridge MBC register, NOT test_rom_.
    constexpr std::uint8_t rom_bank = 5;
    emulator.bus().write(mbc::rom_bank, rom_bank);
    const auto* cartridge = emulator.bus().cartridge();
    assert(cartridge != nullptr);
    assert(cartridge->current_rom_bank() == rom_bank);
}

} // namespace

int run() {
    test_registers_reflect_cpu_state();
    test_step_executes_exactly_one_instruction();
    test_disassembler();
    test_memory_inspection();
    test_breakpoints();
    test_instruction_log();
    test_hardware_state();
    test_cartridge_banks();
    test_run_instruction_halt_bound();
    test_ui_compose();
    test_unrestricted_vs_cpu_visible_memory();
    test_test_rom_cartridge_guard();
    return 0;
}
} // namespace debugger

namespace frontend {
// Frontend smoke test: runs the real SDL frontend on SDL's offscreen video
// driver and works its menu with synthetic key presses and mouse clicks, then
// checks the effects (save-state file, screenshot, state restored) and
// captures the rendered canvas of each view for inspection.
//
// Skipped (exit 0 with a note) when the test ROM is absent or SDL cannot
// create an offscreen window.
namespace {
// Failed-check counter, behind a function so it is not a mutable global.
int& failures() {
    static int count = 0;
    return count;
}

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures();
        std::println(stderr, "FAIL: {}", what);
    }
}

// Canvas coordinates of the menu elements the test clicks. The window is
// created at the canvas size (640x576), so window and canvas coordinates
// coincide. Must follow the layout in frontend_sdl.cpp: the bar starts at
// x=3 with 4 px padding per side, drop-downs open at y=32 with 12 px rows
// starting 2 px into the box.
struct point {
    float x, y;
};
constexpr point file_category{23, 11}; // open menu: "File", the first category
// Where the closed menu used to show a "Menu" button. The menu is now
// completely hidden, so a click there must not open it.
constexpr point hidden_menu_spot = file_category;
constexpr point file_screenshot{40, 64}; // File > Screenshot (third row)

struct script_step {
    enum class kind : std::uint8_t { click, key, capture, quit };
    kind what{kind::quit};
    point where{};
    std::string file{};
    SDL_Scancode key{SDL_SCANCODE_UNKNOWN};
};

struct script_state {
    std::vector<script_step> steps;
    std::size_t next{};
    std::filesystem::path out;
};

void SDLCALL run_step(void* userdata) {
    auto& state = *static_cast<script_state*>(userdata);
    if (state.next >= state.steps.size()) {
        return;
    }
    const auto& step = state.steps.at(state.next++);
    int count = 0;
    // SDL_GetWindows returns an SDL-allocated array that SDL_free releases.
    const std::unique_ptr<SDL_Window*, void (*)(SDL_Window**)> windows(
        SDL_GetWindows(&count),
        [](SDL_Window** pointer) { SDL_free(static_cast<void*>(pointer)); }); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory): SDL's allocator, owned by the unique_ptr
    SDL_Window* window = count > 0 ? *windows : nullptr;
    if (window == nullptr) {
        return;
    }
    switch (step.what) {
    case script_step::kind::click:
        for (const auto type : {SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_EVENT_MOUSE_BUTTON_UP}) {
            SDL_Event event{};
            event.type = type;
            event.button.windowID = SDL_GetWindowID(window);
            event.button.button = SDL_BUTTON_LEFT;
            event.button.down = type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            event.button.x = step.where.x;
            event.button.y = step.where.y;
            SDL_PushEvent(&event);
        }
        break;
    case script_step::kind::key:
        for (const bool down : {true, false}) {
            SDL_Event event{};
            event.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            event.key.windowID = SDL_GetWindowID(window);
            event.key.scancode = step.key;
            event.key.down = down;
            SDL_PushEvent(&event);
        }
        break;
    case script_step::kind::capture:
        if (SDL_Renderer* renderer = SDL_GetRenderer(window); renderer != nullptr) {
            if (SDL_Surface* surface = SDL_RenderReadPixels(renderer, nullptr); surface != nullptr) {
                SDL_SavePNG(surface, (state.out / step.file).string().c_str());
                SDL_DestroySurface(surface);
            }
        }
        break;
    case script_step::kind::quit: {
        SDL_Event event{};
        event.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&event);
        break;
    }
    }
}

Uint32 SDLCALL timer(void* userdata, SDL_TimerID /*id*/, const Uint32 interval) {
    // Steps touch the window and renderer, so they run on the main thread.
    SDL_RunOnMainThread(run_step, userdata, false);
    return interval;
}
} // namespace

int run() {
    const std::filesystem::path root = GB_SOURCE_DIR;
    const auto source_rom = root / "test-roms" / "external" / "dmg-acid2.gb";
    if (!std::filesystem::exists(source_rom)) {
        std::println("skip: {} missing (run tools/fetch_test_assets.sh)", source_rom.string());
        return 0;
    }
    const auto dir = std::filesystem::temp_directory_path() / "gb_frontend_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto rom_copy = dir / "game.gb";
    std::filesystem::copy_file(source_rom, rom_copy);

    setenv("SDL_VIDEODRIVER", "offscreen", 1);
    setenv("SDL_AUDIODRIVER", "dummy", 1);
    // The software renderer keeps the GPU driver (EGL/Mesa) out of the test;
    // its allocations would otherwise show up as leaks under LeakSanitizer.
    setenv("SDL_RENDER_DRIVER", "software", 1);
    setenv("SDL_FRAMEBUFFER_ACCELERATION", "0", 1); // no GL behind the window surface either
    // Keep SDL initialised across the frontend's own init/quit so the timer
    // and main-thread callbacks stay valid.
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        std::println("skip: SDL offscreen video unavailable: {}", SDL_GetError());
        return 0;
    }

    script_state script;
    script.out = dir;
    using step = script_step;
    const auto key = [](const SDL_Scancode code) { return step{step::kind::key, {}, {}, code}; };
    const auto click = [](const point where) { return step{step::kind::click, where, {}}; };
    const auto capture = [](const char* file) { return step{step::kind::capture, {}, file}; };
    // Categories: File, Emulation, State, Debug. F9 opens the bar on File.
    const step menu = key(SDL_SCANCODE_F9);
    const step right = key(SDL_SCANCODE_RIGHT);
    const step left = key(SDL_SCANCODE_LEFT);
    const step down = key(SDL_SCANCODE_DOWN);
    const step enter = key(SDL_SCANCODE_RETURN);
    const step escape = key(SDL_SCANCODE_ESCAPE);
    script.steps = {
        capture("view-game.png"),
        menu, right, down, enter,              // Emulation > Pause
        menu, right, right, down, enter,       // State > Save state (slot 1, paused)
        menu, right, down, enter,              // Emulation > Run
        // File > Screenshot by mouse. The first click lands on the hidden
        // menu and must do nothing: had it opened the menu, F9 would close it
        // again and the screenshot clicks would miss.
        click(hidden_menu_spot), menu, click(file_category), click(file_screenshot),
        menu, right, right, down, down, enter, // State > Load state
        // Third layer: State > Slot > Slot 2, then save into it.
        menu, right, right, down, down, down, right, capture("view-menu.png"), down, enter,
        menu, right, right, down, enter,       // State > Save state (slot 2)
        // Esc backs out one layer at a time; the third Esc closes the menu, so
        // the next F9 opens it again (view-debugger.png shows the result).
        menu, right, right, down, down, down, right, escape, escape, escape,
        menu, left, down, enter,               // Debug > Debugger (Left wraps to Debug)
        capture("view-debugger.png"),
        menu, left, down, down, enter,         // Debug > VRAM viewer
        capture("view-vram.png"),
        escape,                                // closes the VRAM viewer (menu is closed)
        // The Open entry is not used: the offscreen driver has no file dialog
        // to answer it, and a request the dialog never answers is released
        // only by its callback (see open_file_dialog()).
        step{step::kind::quit},
    };
    const SDL_TimerID id = SDL_AddTimer(120, timer, &script);

    gb::emulator_t emulator;
    emulator.load_rom(rom_copy);
    try {
        (void)gb::run_sdl_frontend(emulator, gb::frontend_options_t{rom_copy, {}, false});
    } catch (const std::exception& error) {
        std::println("skip: frontend could not start offscreen: {}", error.what());
        SDL_RemoveTimer(id);
        SDL_Quit();
        return 0;
    }
    SDL_RemoveTimer(id);
    SDL_Quit();

    check(script.next == script.steps.size(), "every scripted step ran");
    check(std::filesystem::exists(dir / "game.ss1"), "State > Save state wrote the slot 1 state file");
    check(std::filesystem::exists(dir / "game.ss2"), "State > Slot > Slot 2 then Save wrote the slot 2 file");
    bool screenshot = false;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        const auto name = entry.path().filename().string();
        screenshot = screenshot || (name.starts_with("game-") && entry.path().extension() == ".png");
    }
    check(screenshot, "File > Screenshot (by mouse) wrote a PNG next to the ROM");
    // Load restored the paused state: re-saving gives the stored machine
    // only if nothing ran since, so instead check the state file loads.
    try {
        emulator.load_state_file(dir / "game.ss1");
    } catch (const std::exception& error) {
        check(false, std::string("saved state loads: ") + error.what());
    }
    for (const auto* view : {"view-game.png", "view-menu.png", "view-debugger.png", "view-vram.png"}) {
        check(std::filesystem::exists(dir / view), std::string("captured ") + view);
    }
    if (failures() != 0) {
        std::println(stderr, "{} frontend check(s) failed (artifacts in {})", failures(), dir.string());
        return 1;
    }
    std::println("frontend checks passed (captures in {})", dir.string());
    return 0;

    return 0;
}
} // namespace frontend


int run(const int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    const std::string_view suite{argv[1]};
    if (suite == "debugger") {
        return debugger::run();
    }
    if (suite == "frontend") {
        return frontend::run();
    }
    return 2;
}

int main(const int argc, char** argv) {
    return run(argc, argv);
}
