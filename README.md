# gb_emulator

Game Boy (DMG) and Game Boy Color (CGB) emulator with a dot-accurate pixel-FIFO PPU.
The console model follows the cartridge header by default (`--model auto|dmg|cgb`);
see [`docs/cgb.md`](docs/cgb.md) for the CGB implementation, research notes and results.

## Release Build Instructions

### Optimized Release (production/performance)

```bash
cmake -S . -B cmake-build-release \
  -DCMAKE_BUILD_TYPE=Release \
  -DGB_ENABLE_CLANG_TIDY=OFF \
  -DCMAKE_CXX_COMPILER=g++-15
cmake --build cmake-build-release -j
```

**C++26 requirement:** The project uses C++26 features (`std::print`, `std::span`, `std::string_view`, etc.) and requires GCC 15+ or Clang 18+. Use `-DCMAKE_CXX_COMPILER=g++-15` (or `clang++-18+`) if your system's default compiler is older.

### Optimizations (Release-like configs)

Configured in `CMakeLists.txt` using CMake-native mechanisms where possible:
- **Compiler:** `-O3 -DNDEBUG` (CMake Release defaults), `-ffunction-sections -fdata-sections` (for linker GC), plus project warnings.

## Using the emulator

```bash
cmake-build-release/gb_emulator                 # opens the window; load a ROM from the toolbar
cmake-build-release/gb_emulator game.gb         # starts the ROM directly
cmake-build-release/gb_emulator game.gb --boot dmg_boot.bin   # through a boot ROM
```

The window has a toolbar across the top:

| Button | What it does |
|---|---|
| **Open** | Load a ROM (file dialog). Dropping a file on the window works too. |
| **Boot** | Load a boot ROM (256 bytes: DMG, 2304 bytes: CGB); it then runs on every reset. Click again to stop using it. |
| **Reset** | Reset the console (through the boot ROM if one is loaded). |
| **Pause / Run** | Pause or resume. **Step** runs one instruction while paused. |
| **Save / Load** | Save state to / load state from the current slot (`<rom>.ss1` ... `.ss4`). |
| **Slot N** | Cycle the state slot 1-4. |
| **1x / 2x / 4x** | Fast forward (sound is off while fast forwarding). |
| **Mute** | Sound on/off. |
| **Auto / DMG / CGB** | Console model: Auto picks the CGB for CGB-capable cartridges. Changing it restarts the ROM. |
| **Shot** | Save the screen as `<rom>-<date>-<time>.png` next to the ROM. |
| **Debug** | Debugger panel: registers, disassembly, memory, instruction log, breakpoints (see [`docs/debugger.md`](docs/debugger.md)). |
| **VRAM** | Tile data viewer (both banks on a CGB) with the scroll/window/palette registers. |

Keys: arrows = D-pad, Z = A, X = B, Enter = Start, Backspace = Select;
Ctrl+O open, F2 save state, F4 load state, P pause, Tab fast forward,
F1 or ` debugger, Esc closes a panel / quits. Battery-backed cartridge RAM is
kept in `<rom>.sav` (override with `--save`). Save states hold the whole
machine but not the ROM, so they load only with the same ROM and build.

## Running all tests

```bash
tools/fetch_test_assets.sh     # once: pinned test ROMs + references
python3 run_tests.py           # build, CTest, Python self-tests, every ROM suite
python3 run_tests.py --help    # --no-build, --only unit|python|rom, --filter, -v
```

The fetch script also builds Mealybug Tearoom's HDMA and MBC3 RTC tests, which
ship only as source, with a pinned RGBDS 0.5.2 download (Linux x86_64).

`run_tests.py` sorts every result into PASS, FAIL, MISSING (not run),
EXPECTED (real hardware of the emulated model fails it too, or it targets
another model), KNOWN (documented emulator limitation), NO-REF (no hardware
reference) or XPASS (expected to fail but passed). For Mooneye ROMs the
verified hardware results in each ROM's source header decide, so an emulator
that passes a test the real console fails is reported as FAIL. It prints a
summary table, writes `test-results/all/report.json` and exits non-zero on
any FAIL or MISSING result.

## PPU test suite

The PPU is a dot-accurate DMG pixel-FIFO implementation; see
[`docs/ppu.md`](docs/ppu.md) for the design, timing model and known limitations.

```bash
tools/fetch_test_assets.sh                      # once: pinned test ROMs + references
cmake --build cmake-build-release --target ppu_test_suite
# or: python3 tools/ppu_test_suite.py [--only acid2|mealybug|mooneye-ppu|...] [--filter NAME]
```

The suite runs dmg-acid2, the 24 DMG Mealybug Tearoom tests and Mooneye
`sprite_priority` with exact framebuffer comparison, plus the Mooneye
acceptance and Blargg ROMs. The CGB groups (`cgb-acid2`, `cgb-mealybug`,
`cgb-mooneye`, `cgb-mooneye-acceptance`, `cgb-blargg`) run on the CGB model;
CGB screenshots are RGB with each 5-bit component expanded as
`(c << 3) | (c >> 2)`. Artifacts (screenshots, diff images, overlays,
JSON reports) go to `test-results/ppu/`. The comparator `tools/imgcompare.py`
works on any two image files (needs Pillow); `gb_test_runner` captures
framebuffers headlessly.

## Third-party dependencies

Runtime dependency:

- **SDL3** — window, input, and audio frontend: <https://github.com/libsdl-org/SDL>
  (pinned by `FetchContent` to commit `87f0e4a25fc5a4146cde74f6f6d934df36eba080`)

## Limitations

- **CGB:** PPU, VRAM/WRAM banking, palette RAM, VRAM DMA, double speed and DMG compatibility mode (with the boot ROM's compatibility palettes) are implemented; the boot ROM itself is skipped. Known inaccuracies are listed in `docs/cgb.md`.
- **APU:** the Blargg sound ROMs pass (`dmg_sound` 12/12 on the DMG, `cgb_sound` 12/12 on the CGB).
- **PPU:** see "Unverified behaviour" in `docs/ppu.md`. Boot-ROM-dependent Mooneye tests (`boot_*`, `boot_sclk_align`) and non-DMG-model tests are expected to fail.
- **OAM corruption:** all `oam_bug` ROMs pass on the DMG. The single `7-timing_effect` cannot reach its own verdict on any accurate emulator (its text output overflows into its code), so it is checked against SameBoy's output (`tests/reference/`; see `docs/master-audit.md`, AUD-HW-012).
- **CGB double speed:** three STAT reads in Mealybug `hdma_timing-C` differ from hardware by about one dot (AUD-HW-015 in `docs/master-audit.md`); the other 45 results of that test match.
- **Tests:** three Mealybug Tearoom ROMs (HDMA, MBC3 RTC) are built from source by `tools/fetch_test_assets.sh` with a pinned RGBDS (Linux x86_64); elsewhere they report MISSING.

## License

MIT (or appropriate license)
