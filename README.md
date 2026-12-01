# Game Boy Emulator

A Game Boy (DMG) and Game Boy Color (CGB) emulator written in C++26. It has a
dot-accurate pixel-FIFO PPU, a desktop SDL3 frontend, headless ROM execution,
save states, and a debugger. The default console model is selected from the
cartridge header; use `--model` to override it.

## Features

- DMG and CGB hardware models, cartridge banking, battery-backed saves, and
  optional boot ROM execution.
- Pixel-FIFO PPU, CGB palettes and memory banking, DMA, timers, interrupts,
  audio, and save-state support.
- Desktop frontend with keyboard/mouse menus, screenshots, debugger, and VRAM
  viewer.
- Headless execution and ROM test tools for repeatable hardware-behavior checks.

See [CGB notes](docs/cgb.md), [PPU notes](docs/ppu.md),
[debugger guide](docs/debugger.md), and the [hardware audit](docs/master-audit.md)
for implementation details and known limitations.

## Requirements

- CMake 3.20 or newer.
- GCC 15 or newer for C++ (the only supported C++ compiler), and the GNU C
  compiler for SDL3's C sources. Clang and other compiler toolchains are
  intentionally unsupported; CMake rejects them.
- Git and network access for the default SDL3 FetchContent build.
- Python 3 for the test runner and optional test suites.

The project requires C++26. Build support is intentionally limited to GCC so
that the project can be tested against one compiler toolchain. This is not a
claim that other compilers cannot compile the code.

## Build

Configure and build a Release executable:

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=gcc \
  -DCMAKE_CXX_COMPILER=g++-15 \
  -DGB_ENABLE_CLANG_TIDY=OFF
cmake --build build --parallel
```

For a Debug build, use `-DCMAKE_BUILD_TYPE=Debug`. CMake downloads and builds
the pinned SDL3 dependency by default. To use an installed SDL3 package instead,
configure with `-DGB_USE_SYSTEM_SDL=ON`.

The default Release profile enables standard CMake optimizations, IPO/LTO and
linker section garbage collection where supported. Native CPU-specific
optimizations are off by default to keep binaries portable. See
[Release build details](docs/build-release.md) for available options.

## Run

```bash
build/gb_emulator                         # open the window, then use File > Open ROM
build/gb_emulator game.gb                 # load and run a cartridge
build/gb_emulator game.gb --model dmg     # force DMG mode
build/gb_emulator game.gb --model cgb     # force CGB mode
build/gb_emulator game.gb --boot boot.bin # start through a boot ROM
build/gb_emulator --help                  # list command-line options
```

Without a ROM argument the window opens to the menu. Press **Alt** or **F9** to
show it; use the arrow keys, Enter, Esc, or the mouse. ROM files can also be
dropped onto the window. The menus provide pause/reset, speed selection, model
selection, save states, screenshots, the debugger, and the VRAM viewer.

Controls: arrows for the D-pad, **Z** for A, **X** for B, **Enter** for Start,
and **Backspace** for Select. **Ctrl+O** opens a ROM, **F2/F4** save/load the
current state slot, **P** pauses, **Tab** fast-forwards, and **F1** or `` ` ``
opens the debugger. **Esc** closes a panel or quits.

Battery-backed RAM is saved beside the cartridge as `<rom>.sav` by default;
override the path with `--save PATH`. The UI supports DMG boot ROMs of 256
bytes and CGB boot ROMs of 2304 bytes. Save states (`<rom>.ss1` through
`.ss4`) include the machine state but not the cartridge ROM and are intended
for the same ROM and emulator build.

## Tests

No Game Boy ROMs are stored in this repository. This keeps the GitHub checkout
small; test ROMs and their references are downloaded into the ignored
`test-roms/` directory when needed.

Fetch the pinned external ROM suites first, then build and run the complete
available test set:

```bash
tools/fetch_test_assets.sh
python3 run_tests.py
```

The C++ tests are grouped into core, memory/cartridge, video, audio, and UI
source files; CTest still runs each module independently.

The fetch step requires network access. The script pins upstream revisions and
builds three Mealybug Tearoom HDMA/MBC3 RTC test ROMs with RGBDS 0.5.2 on Linux
x86_64. Other platforms can still run the tests whose assets are available;
missing assets are reported rather than silently skipped.

Useful test-runner options:

```bash
python3 run_tests.py --help
python3 run_tests.py --only unit
python3 run_tests.py --only python
python3 run_tests.py --only rom --filter cgb-
python3 run_tests.py --no-build
```

The runner reports PASS, FAIL, MISSING, EXPECTED (tests known to fail on the
emulated hardware model), KNOWN (documented emulator limitations), NO-REF
(without an applicable hardware reference), and XPASS (an expected failure
that passed). FAIL and MISSING results make the run exit non-zero. A JSON
report is written to `test-results/all/report.json`.

The PPU test suite uses exact framebuffer comparisons:

```bash
cmake --build build --target ppu_test_suite
# Or run it directly:
python3 tools/ppu_test_suite.py --help
```

Its results and image artifacts are written beneath the ignored
`test-results/ppu/` directory. The image comparator can compare arbitrary
images; Pillow is needed for image comparison.

The C++ tests are registered with CTest and can also be run directly:

```bash
ctest --test-dir build --output-on-failure
```

## Known limitations

- The CGB boot ROM is not emulated by default; see [CGB notes](docs/cgb.md).
- Known PPU behavior gaps and unverified cases are listed in
  [PPU notes](docs/ppu.md).
- Three CGB double-speed STAT reads in Mealybug `hdma_timing-C` differ from
  hardware by about one dot; see `AUD-HW-015` in the
  [hardware audit](docs/master-audit.md).
- The OAM corruption test `7-timing_effect` cannot reach its own verdict on
  accurate hardware; the project checks its output against the SameBoy
  reference in `tests/reference/`.

## Dependency

The desktop frontend uses SDL3, pinned in CMake to commit
`87f0e4a25fc5a4146cde74f6f6d934df36eba080`. No test ROMs are included; use
`tools/fetch_test_assets.sh` to fetch the external validation assets.

## License

MIT (or appropriate license)
