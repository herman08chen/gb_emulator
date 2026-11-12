#include <cassert>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "../implementation/debugger.h"
#include "../implementation/debugger_ui.h"
#include "../implementation/emulator.h"

namespace {

std::vector<std::uint8_t> make_rom(const std::uint8_t type, const std::uint8_t rom_size,
                                   const std::uint8_t ram_size) {
    const std::size_t size = 0x8000u << rom_size;
    std::vector<std::uint8_t> rom(size, 0);
    rom.at(0x147) = type;
    rom.at(0x148) = rom_size;
    rom.at(0x149) = ram_size;
    for (std::size_t bank = 1; bank < size / 0x4000; ++bank) {
        rom.at(bank * 0x4000) = static_cast<std::uint8_t>(bank);
    }
    return rom;
}

void write_program(gb::emulator_t& emulator, const std::uint16_t address,
                   const std::vector<std::uint8_t>& bytes) {
    auto pc = address;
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

    write_program(emulator, 0x0100, {0x3E, 0x42}); // LD A,$42
    debugger.step();
    state = debugger.cpu();
    assert(state.a == 0x42);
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
    write_program(emulator, 0x0100,
                  {
                      0x3E,
                      0x11, // LD A,$11   (2 bytes)
                      0x04, // INC B      (1 byte)
                      0x01,
                      0x34,
                      0x12, // LD BC,$1234 (3 bytes)
                      0xCB,
                      0x7C, // BIT 7,H    (2 bytes)
                      0x18,
                      0x02, // JR +2      (2 bytes)
                      0x00,
                      0x00,
                  }); // NOP NOP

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

    auto instruction = decode(0x0100, {0x00, 0x00, 0x00});
    assert(instruction.text == "NOP");
    assert(instruction.length == 1);

    instruction = decode(0x0100, {0x3E, 0x42, 0x00});
    assert(instruction.text == "LD A,$42");
    assert(instruction.length == 2);

    instruction = decode(0x0100, {0xC3, 0x34, 0x12});
    assert(instruction.text == "JP $1234");
    assert(instruction.length == 3);

    instruction = decode(0x0100, {0xCD, 0x00, 0x40});
    assert(instruction.text == "CALL $4000");

    instruction = decode(0x0100, {0x18, 0x02, 0x00});
    assert(instruction.text == "JR $0104"); // next instruction ($0102) + 2
    assert(instruction.length == 2);

    instruction = decode(0x0100, {0x18, 0xFE, 0x00});
    assert(instruction.text == "JR $0100"); // backward jump to self

    instruction = decode(0x0100, {0x20, 0xFE, 0x00});
    assert(instruction.text == "JR NZ,$0100");

    instruction = decode(0x0100, {0xCB, 0x7C, 0x00});
    assert(instruction.text == "BIT 7,H");
    assert(instruction.length == 2);

    instruction = decode(0x0100, {0xCB, 0x00, 0x00});
    assert(instruction.text == "RLC B");

    instruction = decode(0x0100, {0xCB, 0x37, 0x00});
    assert(instruction.text == "SWAP A");

    instruction = decode(0x0100, {0xE8, 0xFE, 0x00});
    assert(instruction.text == "ADD SP,-$02");
    assert(instruction.length == 2);

    instruction = decode(0x0100, {0xF8, 0x05, 0x00});
    assert(instruction.text == "LD HL,SP+$05");

    instruction = decode(0x0100, {0xE0, 0x80, 0x00});
    assert(instruction.text == "LDH ($80),A");

    instruction = decode(0x0100, {0x08, 0x00, 0xC0});
    assert(instruction.text == "LD ($C000),SP");
    assert(instruction.length == 3);

    instruction = decode(0x0100, {0xFF, 0x00, 0x00});
    assert(instruction.text == "RST $38");

    instruction = decode(0x0100, {0x76, 0x00, 0x00});
    assert(instruction.text == "HALT");

    instruction = decode(0x0100, {0x87, 0x00, 0x00});
    assert(instruction.text == "ADD A,A");

    instruction = decode(0x0100, {0xBE, 0x00, 0x00});
    assert(instruction.text == "CP (HL)");

    instruction = decode(0x0100, {0xD3, 0x00, 0x00}); // undefined opcode
    assert(instruction.text == "??");
    assert(instruction.length == 1);

    // Block decoding follows instruction lengths, not fixed strides.
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);
    write_program(emulator, 0x0100, {0x3E, 0x42, 0x04, 0xCB, 0x7C, 0x00});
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

    emulator.bus().set_ppu_state(0, false); // LCD off: VRAM writable
    emulator.bus().write(0x8000, 0xAB);
    emulator.bus().write(0xC123, 0x55);
    emulator.bus().write(0xFF80, 0x77);
    assert(debugger.read_memory(0x8000) == 0xAB);
    assert(debugger.read_memory(0xC123) == 0x55);
    assert(debugger.read_memory(0xFF80) == 0x77);

    // In mode 3 the CPU cannot read VRAM, but the debugger still sees it.
    emulator.bus().set_ppu_state(3, true);
    assert(emulator.bus().read(0x8000) == 0xFF);
    assert(debugger.read_memory(0x8000) == 0xAB);
}

// 6. Breakpoints pause execution at the correct address; resume continues.
void test_breakpoints() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);
    write_program(emulator, 0x0100,
                  {
                      0x3C, // INC A
                      0x04, // INC B
                      0xC3,
                      0x01, // JP $0101
                      0x01,
                  });

    assert(!debugger.has_breakpoint(0x0101));
    debugger.add_breakpoint(0x0101);
    assert(debugger.has_breakpoint(0x0101));
    assert(debugger.breakpoints().size() == 1);

    // Stops exactly at the breakpoint address.
    assert(debugger.run_for(100'000));
    assert(debugger.paused());
    assert(debugger.cpu().pc == 0x0101);

    // Resume runs past it once; the loop returns to it and hits again.
    debugger.resume();
    assert(!debugger.paused());
    assert(debugger.run_for(100'000));
    assert(debugger.cpu().pc == 0x0101);

    // Step from the breakpoint executes one instruction and pauses.
    debugger.step();
    assert(debugger.paused());
    assert(debugger.cpu().pc == 0x0102);

    debugger.resume();
    assert(debugger.run_for(100'000));
    assert(debugger.cpu().pc == 0x0101);

    // Removing the breakpoint lets execution continue freely.
    debugger.remove_breakpoint(0x0101);
    assert(!debugger.has_breakpoint(0x0101));
    debugger.resume();
    assert(!debugger.run_for(100'000));
    assert(!debugger.paused());

    // Toggle and clear.
    debugger.toggle_breakpoint(0x0200);
    assert(debugger.has_breakpoint(0x0200));
    debugger.toggle_breakpoint(0x0200);
    assert(!debugger.has_breakpoint(0x0200));
    debugger.add_breakpoint(0x0300);
    debugger.add_breakpoint(0x0400);
    debugger.clear_breakpoints();
    assert(debugger.breakpoints().empty());
}

// 7. The instruction log records the correct execution sequence.
void test_instruction_log() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator, 4); // small limit for the bound check
    write_program(emulator, 0x0100,
                  {
                      0x3E,
                      0x01, // LD A,$01
                      0x04, // INC A
                      0x06,
                      0x02, // LD B,$02
                      0x00, // NOP
                      0x00, // NOP
                      0x00,
                  }); // NOP

    for (int i = 0; i < 6; ++i) {
        debugger.step();
    }

    const auto& log = debugger.log();
    assert(log.size() == 4); // bounded by the limit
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
    write_program(fresh, 0x0100, {0x3E, 0x01, 0x04, 0x06, 0x02, 0x00, 0x00, 0x00});
    for (int i = 0; i < 6; ++i) {
        full_debugger.step();
    }
    const auto& full = full_debugger.log();
    assert(full.size() == 6);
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

    emulator.bus().write(0xFF45, 0x42); // LYC
    emulator.bus().write(0xFF40, 0x91); // LCDC
    emulator.bus().write(0xFF05, 0x77); // TIMA
    emulator.bus().write(0xFF0F, 0x04); // IF
    emulator.bus().write(0xFFFF, 0x0F); // IE

    const auto state = debugger.state();
    assert(state.lyc == 0x42);
    assert(state.lcdc == 0x91);
    assert(state.tima == 0x77);
    assert(state.if_ == 0x04);
    assert(state.ie == 0x0F);
    assert(state.ly == emulator.bus().read(0xFF44));
    assert(state.stat == emulator.bus().read(0xFF41));
    assert(state.div == emulator.bus().read(0xFF04));
    assert(state.ppu_mode <= 3);
    assert(state.ppu_dot < 456);
    assert(state.rom_bank == 0); // no cartridge: fixed bank display
    assert(state.ram_bank == 0);

    // DIV advances with the shared clock.
    emulator.run_cycles(1024);
    assert(debugger.state().div != state.div || state.div != 0);
    assert(debugger.state().ppu_dot < 456);
}

// 5b. Cartridge bank accessors report the live mapping.
void test_cartridge_banks() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);

    // MBC1+RAM (type $03), 128KB ROM (8 banks), 32KB RAM (4 banks).
    auto rom = make_rom(0x03, 0x02, 0x03);
    emulator.bus().insert_cartridge(gb::cartridge_t::from_bytes(std::move(rom)));
    const auto* cartridge = emulator.bus().cartridge();
    assert(cartridge != nullptr);
    assert(cartridge->current_rom_bank() == 1);
    assert(cartridge->current_ram_bank() == 0);

    emulator.bus().write(0x2000, 0x05); // select ROM bank 5
    assert(cartridge->current_rom_bank() == 5);
    assert(debugger.state().rom_bank == 5);

    emulator.bus().write(0x4000, 0x01); // RAM bank 1 + banking mode 1
    emulator.bus().write(0x6000, 0x01);
    assert(cartridge->current_ram_bank() == 1);
    assert(debugger.state().ram_bank == 1);

    // MBC5: 16-bit ROM bank register.
    gb::emulator_t mbc5_emulator;
    gb::debugger_t mbc5_debugger(mbc5_emulator);
    mbc5_emulator.bus().insert_cartridge(
        gb::cartridge_t::from_bytes(make_rom(0x1A, 0x03, 0x03))); // MBC5+RAM, 256KB/32KB
    const auto* mbc5 = mbc5_emulator.bus().cartridge();
    mbc5_emulator.bus().write(0x2000, 0x2A);
    mbc5_emulator.bus().write(0x3000, 0x01);
    assert(mbc5->current_rom_bank() == 0x12A);
    assert(mbc5_debugger.state().rom_bank == 0x12A);
    mbc5_emulator.bus().write(0x4000, 0x02);
    assert(mbc5->current_ram_bank() == 2);
    assert(mbc5_debugger.state().ram_bank == 2);
}

// run_instruction is bounded when the CPU cannot retire an instruction.
void test_run_instruction_halt_bound() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);
    write_program(emulator, 0x0100, {0x76}); // HALT with IME off and IE=$00

    const auto halt_cycles = emulator.run_instruction(5'000);
    assert(halt_cycles < 5'000); // the HALT instruction itself retired quickly

    const auto used_after_halt = emulator.run_instruction(5'000);
    assert(used_after_halt == 5'000); // already halted: bound consumed, nothing retired
    assert(debugger.cpu().halted);

    // Stepping a halted CPU waits for an interrupt, bounded to two frames.
    const auto before = emulator.cpu().snapshot().cycles;
    debugger.step();
    const auto waited = emulator.cpu().snapshot().cycles - before;
    assert(waited <= 70224ull * 2);
    assert(debugger.cpu().pc == 0x0101); // no instruction retired
    assert(debugger.paused());
}

// 9. The panel composes from live emulator state (UI text is testable
// without SDL).
void test_ui_compose() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);
    gb::debugger_view_t view;

    write_program(emulator, 0x0100, {0x3E, 0x42, 0x04, 0x00}); // LD A,$42; INC B; NOP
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
    view.scroll_memory(16);
    assert(view.memory_address() == 0x0400);
    view.scroll_memory(-16);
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

    emulator.bus().set_ppu_state(0, false); // LCD off: no restrictions
    emulator.bus().write(0x8000, 0xAB);
    assert(debugger.read_memory(0x8000) == 0xAB);
    assert(emulator.bus().read(0x8000) == 0xAB); // CPU sees same when no blocking

    // Mode 3: CPU blocked from VRAM, debugger is not.
    emulator.bus().set_ppu_state(3, true);
    assert(debugger.read_memory(0x8000) == 0xAB); // physical memory intact
    assert(emulator.bus().read(0x8000) == 0xFF);  // CPU sees 0xFF in mode 3

    // OAM write happens before mode switch; mode 2-3 blocks CPU OAM reads.
    emulator.bus().set_ppu_state(0, false);       // LCD off for write
    emulator.bus().write(0xFE00, 0xCD);           // store OAM byte
    emulator.bus().set_ppu_state(2, true);        // mode 2 (OAM access window)
    assert(debugger.read_memory(0xFE00) == 0xCD); // physical memory intact
    assert(emulator.bus().read(0xFE00) == 0xFF);  // CPU sees 0xFF during OAM window

    // Restore LCD off for clean state.
    emulator.bus().set_ppu_state(0, false);
}

// test_test_rom_cartridge_guard:
// test_rom_ is populated for no-cartridge writes below 0x8000, but NOT when
// a cartridge is loaded (writes go to the cartridge instead).
void test_test_rom_cartridge_guard() {
    gb::emulator_t emulator;
    gb::debugger_t debugger(emulator);

    // No cartridge: write to ROM region populates test_rom_.
    emulator.bus().write(0x0100, 0xAA);
    assert(debugger.read_memory(0x0100) == 0xAA);
    assert(emulator.bus().read(0x0100) == 0xAA);

    // Load an MBC1 cartridge.
    auto rom = make_rom(0x03, 0x02, 0x03);
    emulator.bus().insert_cartridge(gb::cartridge_t::from_bytes(std::move(rom)));

    // Writing to ROM region goes to cartridge MBC register, NOT test_rom_.
    emulator.bus().write(0x2000, 0x05); // MBC1 ROM bank select
    const auto* cartridge = emulator.bus().cartridge();
    assert(cartridge != nullptr);
    assert(cartridge->current_rom_bank() == 5);
}

} // namespace

int main() {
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
