# Game Boy Emulator

A C++26 emulator for the original Game Boy (DMG) and Game Boy Color (CGB),
with a desktop SDL3 frontend and command-line tools for headless execution and
hardware-behavior testing.

| Area | Highlights |
| --- | --- |
| Emulation | Cycle-aware SM83 CPU, pixel-FIFO PPU, timers, interrupts, DMA, audio, and cartridge banking |
| Color hardware | CGB memory banking, palettes, double speed, VRAM DMA, and DMG compatibility mode |
| Desktop tools | SDL3 menus, save states, screenshots, debugger, and VRAM viewer |
| Validation | CTest unit tests and optional Mooneye, Blargg, dmg-acid2, cgb-acid2, and Mealybug ROM suites |

## Get started

### Requirements

- CMake 3.20 or newer.
- A C++26-capable C and C++ compiler. GCC 14 or newer is supported, and the
  project is developed with GCC 16; other compilers are welcome but may need
  adjustments. CMake checks the compiler when configuring and stops with a
  message if it is too old; in that case pass a newer compiler explicitly
  (see below).
- Git and network access to fetch SDL3, unless using an installed SDL3 package.
- Python 3 for the test runner; network access to fetch optional ROM test assets.

The default configuration fetches a pinned SDL3 revision through CMake
FetchContent. CMake can instead use an installed SDL3 package with
`GB_USE_SYSTEM_SDL=ON`.

### Build

From the repository root:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

To select a specific compiler, pass `-DCMAKE_C_COMPILER=...` and
`-DCMAKE_CXX_COMPILER=...` during the first configure (for example
`-DCMAKE_C_COMPILER=gcc-14 -DCMAKE_CXX_COMPILER=g++-14`). To run clang-tidy
during compilation, add `-DGB_ENABLE_CLANG_TIDY=ON`.

For a development build, use `-DCMAKE_BUILD_TYPE=Debug`. Release builds enable
supported optimizations, including LTO when available. CPU-specific native
optimizations are off by default; enable them for a local machine with
`-DGB_ENABLE_NATIVE_OPTIMIZATIONS=ON` (the resulting binary may not run on
other CPUs).

### Launch

```bash
build/gb_emulator                   # Open the desktop frontend
build/gb_emulator game.gb           # Load a ROM
build/gb_emulator game.gb --model dmg
build/gb_emulator game.gb --model cgb
build/gb_emulator --help            # Show command-line options
```

The automatic model is selected from the cartridge header. The desktop
frontend can also open a ROM with **Ctrl+O**, from the menu (**Alt** or **F9**),
or by dropping a file onto the window.

### Controls

| Input | Action |
| --- | --- |
| Arrow keys | D-pad |
| `Z` / `X` | A / B |
| `Enter` / `Backspace` | Start / Select |
| `P` / `Tab` | Pause or resume / change emulation speed |
| `F2` / `F4` | Save / load the selected state slot |
| `F1` or `` ` `` | Toggle the debugger |
| `Esc` | Close the current view or quit |

The menus also provide reset, model and speed selection, state slots, audio
controls, screenshots, the debugger, and the VRAM viewer. The debugger can
step one instruction with **F10**, continue with **F5**, pause with **F6**,
and reset with **F12**. Use **B** to toggle a breakpoint at the current
program counter, **Shift+B** to enter a breakpoint address, **G** to navigate
the memory viewer, and **Esc** to close the panel.

## Command-line execution

The emulator supports bounded frame or cycle runs, headless serial-test
execution, optional boot ROMs, and memory dumps:

```bash
build/gb_emulator game.gb --frames 60
build/gb_emulator game.gb --cycles 100000
build/gb_emulator game.gb --headless 1000000 --mooneye
build/gb_emulator game.gb --boot boot.bin --model cgb
```

Use `build/gb_emulator --help` for all options, including battery-save paths
and serial pass/fail markers. In the desktop frontend, battery-backed saves
default to a `.sav` file beside the ROM. Four quick-save slots are available;
save states are intended for the same ROM and emulator build, not as a stable
cross-version format.

## Tests

The default test run builds the project, runs CTest, and executes the
available ROM suites:

```bash
tools/fetch_test_assets.sh
python3 run_tests.py --build-dir build
```

Test ROMs are fetched at pinned revisions into the ignored `test-roms/`
directory; they are not included in this repository. Fetching requires network
access. The asset script also builds three Mealybug ROMs with RGBDS 0.5.2 when
its pinned Linux x86_64 binary is available. If assets cannot be fetched or
built on a platform, unavailable tests are reported as `MISSING`, not silently
omitted.

The script also assembles the boot ROMs from ISSOtm's disassemblies
(codeberg.org/ISSOtm/gb-bootroms, with a pinned RGBDS 0.9.4), checks them
against that repository's SHA-256 sums, and puts them in `bootroms/`. They are
Nintendo's copyrighted code: `bootroms/` is git-ignored and must never be
committed. The `boot` and `cgb-boot` ROM groups run them (`--boot` in
`gb_test_runner`). Each one has to hand off to `$0100` with the Pan Docs
register values, dmg-acid2/cgb-acid2 have to match their hardware captures
after a real boot, and Mooneye's `boot_*` tests are judged against the
recorded results for each exact machine (DMG 0, DMG ABC, MGB, CGB 0, CGB D,
CGB E).

Useful focused commands:

```bash
ctest --test-dir build --output-on-failure
python3 run_tests.py --help
python3 run_tests.py --build-dir build --only unit
python3 run_tests.py --build-dir build --only rom --filter cgb-
```

The ROM runner classifies results as `PASS`, `FAIL`, `MISSING`, `EXPECTED`,
`KNOWN`, `NO-REF`, or `XPASS`. A JSON summary is written to
`test-results/all/report.json`. To run the framebuffer suite directly, use
`python3 tools/ppu_test_suite.py --help`; its image comparator is
`tools/imgcompare.py` (Pillow is required for image comparison).

## Scope and known limitations

This project emphasizes hardware behavior and regression testing; its test
suite is not a guarantee of compatibility with every commercial game.

- The boot ROM is not emulated by default. A compatible boot ROM can be
  supplied with `--boot`. Without one, the emulator starts in the state the
  DMG (A/B/C) or CGB boot ROM would leave at `$0100`, including the DIV
  phase, the PPU's position in the frame and the sound unit
  (`implementation/boot_timing.h`). Only the boot ROM's scratch RAM and the
  boot animation's last picture differ. The DMG0, MGB and SGB boot states are
  available only with their boot ROMs.
- No game-level smoke-test suite is currently included.
- The OAM corruption test `7-timing_effect` cannot reach its own verdict on
  accurate hardware; its output is checked against a SameBoy reference.

## Dependencies and licensing

The desktop frontend uses SDL3, pinned in CMake. Test assets remain separate
from the application and are downloaded only when requested.

This project is released under the MIT License; see [`LICENSE`](LICENSE).
The license covers this repository's code only. Test ROMs and boot ROMs are
not part of the repository and keep their own licenses and copyrights.
