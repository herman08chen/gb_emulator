# Debugger

A simple instruction-level debugger for investigating emulator bugs. It is
part of the existing SDL frontend (no extra GUI framework) and inspects the
**live** emulator state only — there is no shadow copy of CPU or memory, and
nothing executes in the background while paused.

## Opening the debugger

Run the emulator normally (`./cmake-build-debug/gb_emulator <rom>`), then
choose **Debug > Debugger** from the menu (open it with **Alt** or **F9**) or
press **F1** or **`** (backtick) to toggle the debugger panel. The **Debug**
menu also has **Step**, **Clear breakpoints** and the **VRAM viewer**, and
**Emulation > Pause/Run** and **Reset** drive the same debugger. While the
menu is open it takes the keyboard, so the panel keys below wait until it
closes.

## Controls

| Key | Action |
|---|---|
| `F1` / `` ` `` | Toggle the debugger panel |
| `F5` | Run (continue emulation) |
| `F6` | Pause |
| `F10` | Step — execute exactly one instruction, then pause |
| `F12` | Reset the emulator (breakpoints are kept) |
| `B` | Toggle a breakpoint at the current PC |
| `Shift+B` | Add a breakpoint at a typed hex address (e.g. `0150`) |
| `X` | Clear all breakpoints |
| `G` | Jump the memory viewer to a typed hex address |
| `Up` / `Down` | Memory view ± 1 row (16 bytes) |
| `PgUp` / `PgDn` | Memory view ± 16 rows (256 bytes) |
| `Enter` | Confirm hex input |
| `Backspace` | Edit hex input |
| `Esc` | Cancel input → close panel (Esc in the game view quits) |
| `F2` / `F4` | Save / load state (current slot; also in the game view) |

Game keys (arrows, Z/X, Backspace/Enter) are ignored while the panel is
visible. A breakpoint hit pauses execution, opens the panel automatically,
and shows a status message with the breakpoint address.

While the panel is open (or breakpoints exist) the debugger drives execution
instruction-by-instruction and records the instruction log; with the panel
closed and no breakpoints, emulation runs exactly as before.

## Panel sections

- **Registers** — A, F, B, C, D, E, H, L; AF, BC, DE, HL, PC, SP; Z/N/H/C
  flags, IME, HALT, STOP. All values in hex, updated after every executed
  instruction.
- **Hardware state** — LY, LYC, PPU mode, PPU dot, LCDC, STAT, DIV, TIMA,
  IF, IE, current ROM bank, current RAM bank.
- **Disassembly** — instructions around PC; the next instruction to execute
  is highlighted (`>` marker, green row).
- **Memory viewer** — conventional hex-editor layout (address, 16 bytes,
  ASCII) covering `$0000-$FFFF` via goto + scrolling. Reads use
  `memory_bus_t::read_unrestricted()`, which returns the **physical/stored**
  memory bytes and bypasses PPU/OAM/DMA access restrictions that apply to the
  emulated CPU. Thus VRAM/OAM show stored bytes while paused, even though the
  CPU itself would see `0xFF` for those addresses during restricted modes.
  These are debug-inspection values, not necessarily what the emulated CPU
  can currently read.
- **Log** — last 1024 executed instructions: PC, raw bytes, mnemonic, and
  AF/BC/DE/HL/SP as they were *before* the instruction executed.
- **Breakpoints** — list of set addresses; remove with `B` at PC or `X`.

## Implementation notes

- `implementation/disassembler.h/.cpp` — pure GB/CB opcode decoder
  (`disassemble(address, bytes)`), unit-tested directly.
- `implementation/debugger.h/.cpp` — `debugger_t`: breakpoints, `step()`
  (one instruction via `emulator_t::run_instruction()`), `run_for()` (budget
  with between-instruction breakpoint checks, skip-current-PC once on resume),
  bounded log, live `cpu()`/`state()` snapshots, memory reads via
  `memory_bus_t::read_unrestricted()`.
- `implementation/debugger_ui.h/.cpp` — `debugger_view_t`: pure text panel
  composition (`compose()`), input prompts, memory cursor. SDL-free and unit
  tested; `frontend_sdl.cpp` renders the composed lines with
  `SDL_RenderDebugText`.
- `cpu_t::instructions_retired()` is a read-only counter used to stop after
  exactly one instruction; it does not affect emulation behavior.

Tests: `tests/ui_tests.cpp` (`gb_debugger_tests`, part of CTest and
therefore of `run_tests.py`).
