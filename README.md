# gb_emulator

Game Boy (DMG-oriented) emulator in C++26 with SDL3 frontend, headless ROM testing, and CTest/Python test runners.

## How it works

The project is split into a core library (`gb_core`) and a thin frontend (`gb_emulator`):

- **`cpu_t`** — SM83 (LR35902) instruction core. It uses a 256-entry primary opcode table plus a
  256-entry CB table, with cycle-visible M-cycle staging for selected instruction families,
  interrupt dispatch (IME/EI/DI delay, IF/IE re-evaluation), and HALT/STOP handling.
- **`memory_bus_t`** — the 16-bit address map: cartridge ROM/RAM, VRAM, WRAM, OAM, I/O
  registers, HRAM, and IE. It routes timer, OAM DMA, joypad, serial, PPU, and APU register
  accesses, and implements VRAM/OAM access restrictions during PPU modes.
- **`ppu_t`** — scanline renderer with background, window, and sprite rendering, LCD mode
  timing, LY/LYC coincidence, STAT interrupt sources, and a 160×144 framebuffer.
- **`apu_t`** — initial DMG APU model: four channels, frame sequencer, length/envelope/sweep,
  noise LFSR, and 48 kHz stereo sampling.
- **`cartridge_t`** — ROM header parsing and MBC1/MBC1M/MBC2/MBC3 (with RTC)/MBC5 mapping,
  including battery-backed save files.
- **`emulator_t`** — wires the CPU, bus, PPU, and APU together and provides headless run modes,
  serial capture, and the Mooneye signature protocol.
- **`frontend_sdl` / `debugger_ui`** — SDL3 window, input, and audio, plus the instruction-level
  debugger (registers, disassembly, memory, breakpoints, hardware state, instruction log).

Execution is cycle-driven: each CPU step advances the bus, timer, DMA, PPU, and APU so
peripheral timing stays correlated. Headless mode runs the same core without SDL, which is how
the automated ROM suites are executed.

## Implemented functionality

- DMG CPU instruction execution, interrupts, timer, OAM DMA, joypad, and serial I/O.
- MBC1, MBC1M (multicart), MBC2, MBC3 (including RTC), and MBC5 cartridge mappers.
- Battery-backed save/load with atomic MBC2 saves.
- Scanline PPU rendering: background, window, sprites, LY/LYC, and STAT interrupts.
- Initial DMG APU: four channels, frame sequencer, envelope, sweep, length counters, noise,
  and 48 kHz stereo sample generation.
- Optional boot ROM loading (`--boot`) and save-file selection (`--save`).
- Headless execution (`--headless`, `--cycles`, `--frames`), serial pass/fail markers, and the
  Mooneye `LD B,B` register signature (`--mooneye`).
- SDL3 frontend with an instruction-level debugger.

## Limitations

- **DMG-oriented.** CGB hardware is not implemented: CGB VRAM/WRAM banking, CGB PPU/APU
  behavior, and CGB double-speed mode are absent. CGB-only cartridges are rejected by the
  interactive path (exit code 4).
- **APU is initial and unvalidated.** The DMG APU model is not yet validated against the
  Blargg sound ROM suite, and CGB audio is unsupported. Sound ROMs are classified as
  unsupported rather than pass/fail.
- **PPU timing is approximate.** Three Mooneye PPU/STAT timing ROMs fail on direct invocation but are outside the configured suite: `lcdon_timing-GS.gb`, `lcdon_write_timing-GS.gb`, and `hblank_ly_scx_timing-GS.gb`. The configured `vblank_stat_intr-GS.gb` passes (`ie_push.gb` also passes after the interrupt-dispatch fix); configured Mooneye is 86/86.
- **Memory timing is incomplete.** `halt_bug.gb` and the `mem_timing-2` suite time out, and STOP
  micro-stage behavior is under investigation. Interrupt-dispatch cancellation follows hardware
  (`ie_push.gb` passes).
- **OAM corruption** and MBC1/MBC2 hardware quirks beyond those listed are not implemented.
- **Debugger UI rendering and frontend event routing** are code-reviewed and unit-tested at the
  composition level but are not visually verified in a headless environment.

## Third-party dependencies

Runtime dependency:

- **SDL3** — window, input, and audio frontend: <https://github.com/libsdl-org/SDL>
  (pinned by `FetchContent` to commit `87f0e4a25fc5a4146cde74f6f6d934df36eba080`)

Test-only ROM suites (not linked into the emulator):

- **Blargg's Game Boy hardware test ROMs** — <https://github.com/retrio/gb-test-roms>
- **Mooneye Test Suite** — <https://github.com/Gekkio/mooneye-test-suite>
- **dmg-acid2** — <https://github.com/mattcurrie/dmg-acid2>
- **Mealybug Tearoom Tests** — <https://github.com/mattcurrie/mealybug-tearoom-tests>

Build requirements (not vendored dependencies): CMake 3.20+, GCC 15+ or Clang 18+ (C++26),
and Python 3 for the test runner. The C++ Standard Library is provided by the toolchain and is
not a third-party dependency.

## Build

### Debug (development)
```bash
cmake -S . -B cmake-build-debug -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=g++-15
cmake --build cmake-build-debug -j
ctest --test-dir cmake-build-debug --output-on-failure
```

### Optimized Release (production/performance)
```bash
cmake -S . -B cmake-build-release \
  -DCMAKE_BUILD_TYPE=Release \
  -DGB_ENABLE_CLANG_TIDY=OFF \
  -DCMAKE_CXX_COMPILER=g++-15
cmake --build cmake-build-release -j
ctest --test-dir cmake-build-release --output-on-failure
```

**C++26 requirement:** The project uses C++26 features (`std::print`, `std::span`, `std::string_view`, etc.) and requires GCC 15+ or Clang 18+. Use `-DCMAKE_CXX_COMPILER=g++-15` (or `clang++-18+`) if your system's default compiler is older.

## Optimizations (Release-like configs)
Configured in `CMakeLists.txt` using CMake-native mechanisms where possible:
- **Compiler:** `-O3 -DNDEBUG` (CMake Release defaults), `-ffunction-sections -fdata-sections` (for linker GC), plus project warnings.
- **LTO/IPO:** enabled when supported via `CheckIPOSupported` + `CMAKE_INTERPROCEDURAL_OPTIMIZATION_{RELEASE,RELWITHDEBINFO,MINSIZEREL}` (GCC: `-flto=auto -fno-fat-lto-objects`).
- **Linker:** `-Wl,--gc-sections` (dead section elimination). `--icf=safe` is probed and added only when supported by the selected linker (not supported by bfd `ld` in the verified environment). `mold`/`lld` are preferred when available and `GB_PREFER_FAST_LINKER=ON` (not required).
- **Native CPU (non-portable):** `GB_ENABLE_NATIVE_OPTIMIZATIONS=ON` adds `-march=native -mtune=native` for `Release` only. **Default OFF** for portable builds.
- **Sanitizers:** `GB_ENABLE_SANITIZERS=ON` disables LTO (compatibility) and is intended for debug/analysis builds, not maximum performance.

### Options
| Option | Default | Description |
|---|---:|---|
| `GB_ENABLE_LTO` | ON | Enable LTO/IPO for optimized configs when supported (disabled if sanitizers enabled). |
| `GB_ENABLE_LINKER_OPTIMIZATIONS` | ON | Enable `-ffunction-sections/-fdata-sections` and `-Wl,--gc-sections`; probe ICF. |
| `GB_ENABLE_NATIVE_OPTIMIZATIONS` | OFF | Non-portable `-march=native -mtune=native` (Release). |
| `GB_PREFER_FAST_LINKER` | ON | Prefer `mold`/`lld` when available (no required dependency). |
| `GB_ENABLE_SANITIZERS` | OFF | ASan+UBSan (debug/analysis). |
| `GB_ENABLE_CLANG_TIDY` | ON | Run clang-tidy during compilation when found. |
| `GB_ENABLE_STRICT_WARNINGS` | ON | Extra warnings. |
| `GB_USE_SYSTEM_SDL` | OFF | Use installed SDL3 instead of FetchContent. |

## Verify optimization flags
```bash
cmake -S . -B cmake-build-release -DCMAKE_BUILD_TYPE=Release -DGB_ENABLE_CLANG_TIDY=OFF
cmake --build cmake-build-release --target gb_emulator --verbose
grep -m1 emulator.cpp cmake-build-release/compile_commands.json
cat cmake-build-release/CMakeFiles/gb_emulator.dir/link.txt
```

Expected (GCC, verified example): compile includes `-O3 -DNDEBUG ... -flto=auto -fno-fat-lto-objects -ffunction-sections -fdata-sections`; link includes `-O3 -DNDEBUG -flto=auto ... -Wl,--gc-sections`. ICF/fast linker appear only when supported.

## Test ROM runners
```bash
python3 run_all_tests.py --build-dir ./cmake-build-release
python3 run_all_tests.py --only mooneye --binary ./cmake-build-release/gb_emulator
python3 run_all_tests.py --only rom --binary ./cmake-build-release/gb_emulator --jobs 2
```

## Debugger
The SDL frontend includes a built-in instruction-level debugger (registers,
disassembly, step/run/pause/reset, hex memory viewer, breakpoints, hardware
state, bounded instruction log). Press **F1** or **`** while running a ROM to
toggle the panel. Full controls: `docs/debugger.md`.

## Documentation
- `docs/master-audit.md` — technical audit/status.
- `docs/debugger.md` — debugger features, controls, and implementation notes.
- `docs/cpp-core-guidelines-compliance.md` — C++ Core Guidelines review/compliance notes.
- `docs/build-release.md` — detailed Release optimization/build verification.
