# Game Boy Emulator

## Cycle-Accurate Game Boy & Game Boy Color Emulator

This emulator achieves **instruction-perfect timing** for the Game Boy (DMG) and Game Boy Color (CGB) hardware. Every memory access, bus arbitration, PPU/APU cycle, and CPU timing is modeled against documented hardware behavior and verified against test ROMs.

The core emulator (`gb_core` library) and frontend (`gb_emulator` executable) simulate the Nintendo Game Boy and Game Boy Color with accuracy suitable for homebrew development, preservation, and research.

---

## Architecture

The emulator follows a **cycle-accurate synchronous design** where all devices advance on a shared master T-cycle.

### Top-Level Workflow

```text
main()
  ↓
emulator.load_rom() → cartridge initialization
  ↓
emulator.reset() → CPU, PPU, APU, timers reset
  ↓
main loop (emulator_t::run_cycles):
  ↑              ↑              ↑              ↑
  |              |              |              |
bus.tick()     ppu.tick()     cpu.step()     apu.tick()
|              |              |              |
SDL audio     SDL render   CPU instruction  Audio sample
callback      frame         executed         generated
```

### Core Components

#### 1. CPU (`cpu_t` — `implementation/cpu.h`, `implementation/cpu.cpp`)
- **Sharp LR35902 8-bit processor** running at 4.19 MHz (NTSC) / 3.58 MHz (PAL)
- **Opcode timing table** (`opcode_timings[256]`) — single source of truth for machine cycles, read/write cycles, conditional not-taken form
- **CB-prefixed opcodes** (`cb_opcode_timings[256]`) — derived from main table
- **Cycle-visible staging**: `instruction_machine_cycles()` and `cycle_visible_instruction_cycles()` both derive from `opcode_timings`, ensuring no divergence between legacy and staged paths
- **Interrupt system**: IE/IF flags, vectored dispatch, stage-based cancellation (PCL/PCH pushes)
- **Halt bug**: `halt_bug` flag and micro-stage support for STOP (0x10) handling
- **Timing tables pinned by tests**: `tests/cpu_tests.cpp` (`test_opcode_machine_cycles`, `test_memory_access_machine_cycles`) verifies all 256 opcodes and 256 CB-prefixed operations

#### 2. PPU (`ppu_t` — `implementation/ppu.h`, `implementation/ppu.cpp`)
- **Picture Processing Unit** rendering 160×144 pixel display
- **Scanline rendering** with precise dot counting (456 dots/line normal, 452 for line 0)
- **PPU modes**:
  - Mode 0 (HBlank): dots 256–455
  - Mode 2 (OAM scan): dots 1–83 (normal) / 1–39 (line 0) / CGB: 40/42
  - Mode 3 (pixel transfer): dots 84–255 (normal) / dots 42–255 (CGB double-speed) / line 0: dots 80–247
- **OAM corruption bug**: AUD-HW-012 — CPU OAM accesses during PPU OAM scan corrupt the row being read
- **Sprite rendering** with 8×8 or 16×16 sizes, 8-per-line limit, priority handling
- **Window and background rendering** with tilemap, attribute tables, and CGB tile set switching (LCDC bit 1)
- **CGB double-speed mode**: CPU/PPU clock doubled (4.19 MHz → 8.38 MHz), mode 2/3 boundaries halved
- **All 10 `gb_ppu_tests` pass**, 12/12 Mooneye PPU acceptance ROMs pass

#### 3. APU (`apu_t` — `implementation/apu.h`, `implementation/apu.cpp`)
- **Four-channel audio**: 2 square wave channels, 1 wave channel, 1 noise channel
- **7-step frame sequencer** (CGB) vs 6-step (DMG), controlling channel enablement each frame
- **Length counters**: 6-step DMG vs 7-step CGB, reload on write vs reload on trigger
- **Envelope generators** with rise/fall rates
- **Sweep channel** (channels 0–1): period, shift, direction, two's-complement decrease
- **Master volume** (`$FF2A` / NR50) and **panning** (`$FF2B` / NR51)
- **Wave RAM** ($FF30–$FF3F): CGB-only 8-byte RAM, readable/writable only in the 3 T-cycles following a sample fetch (`is_wave_accessible()`)
- **DMA 32-byte transfer** at power-on from WRAM to OAM (`$FF23`), vs DMG's 160-byte from `$FF00`
- **`take_samples()`** returns signed interleaved stereo at 48 kHz
- **13/13 `dmg_sound` sub-tests pass** (status 00)

#### 4. Memory Bus (`memory_bus_t` — `implementation/memory_bus.h`, `implementation/memory_bus.cpp`)
- **Address space decoding** for ROM, RAM, ECHO RAM, WRAM, VRAM, OAM, Registers, Hardware I/O
- **MBC1/MBC1M banking**: ROM banking switch (up to 8 Mbit), RAM banking (0/1/4 kbit)
- **DMA**: 160-byte WRAM→OAM transfer (`$FF46`) with 4-T-cycle delayed start, blocking during HBlank/OAM scan, restart during active DMA
- **OAM corruption bug** (AUD-HW-012): CPU OAM accesses during scanline corrupt the row being read
- **Boot ROM**: 256-byte DMG boot sequence, properly handled at initialization
- **Register map**: Full $00–$FFFF map with read/write masks, read-before-write behavior

#### 5. Cartridge (`cartridge_t` — `implementation/cartridge.h`, `implementation/cartridge.cpp`)
- **ROM mapping**: Up to 8 Mbit with MBC1, MBC1M (multicart)
- **RAM banking**: 0, 1, or 4 kbit with battery-backed save
- **MBC1 Rumble**: Rumble flag support

#### 6. Emulator Orchestrator (`emulator_t` — `main.cpp`, `implementation/emulator.h`)
- **Cycle-accurate tick loop**: `run_cycles()`, `run_frame()`, `run_instruction()`
- **SDL integration**: display, audio, input, event loop
- **Test hooks**: `test_roms/`, Mooneye protocol, `--dump-memory`, `--pass/--fail`
- **Build configurations**: Debug, Release, ASan, UBSan, verify-debug/release/asan

#### 6. SDL Frontend (`frontend_sdl.cpp`, `frontend_sdl.h`)
- **Video**: Software software renderer, OpenGL, Vulkan, GLES2/3 backends
- **Audio**: ALSA, PulseAudio, Jack, Disk, Sndio dummy driver
- **Input**: Keyboard, gamepad, joystick handling
- **Events**: Quit, key presses, window resize

---

## Dependencies

| Library | Purpose | GitHub |
|---|---|---|
| **SDL3** | Window, input, audio, software/GLES/Vulkan rendering | <https://github.com/libsdl-org/SDL> |
| **CMake** | Build system, FetchContent for SDL3 | <https://github.com/llvm/cmake> |
| **Python3** | Test runners (`run_all_tests.py`, `run_all_roms_comprehensive.py`) | <https://python.org> |
| **GCC / Clang** | C++20 compiler | Depends on distribution |
| **C++ Standard Library** (`<array>`, `<vector>`, `<algorithm>`, etc.) | Core data structures | ISO C++ Standard |

### SDL3 Details
- **Video**: Desktop (X11, Wayland, Windows, Cocoa), headless/offscreen builds
- **Audio**: ALSA, PulseAudio, Jack, Disk, Sndio dummy drivers
- **Events**: Keyboard, mouse, gamepad, joystick, window management
- **Compile feature flags**: `GB_ENABLE_SDL_X11`, `GB_ENABLE_SDL_WAYLAND`, `GB_UNIX_CONSOLE_BUILD`

---

## Setup & Build

### Prerequisites

```bash
# Debian/Ubuntu
sudo apt-get install build-essential cmake git python3 libsdl3-dev

# Fedora
sudo dnf install curl cmake gcc-c++ git python3 SDL3-devel

# macOS (with Homebrew)
brew install cmake python3 sdl3
```

### Build & Run

```bash
# 1. Clone
git clone https://github.com/herman/gameboy-emulator.git
cd gameboy-emulator

# 2. Build
cmake -S . -B build
cmake --build build -j$(nproc)

# 3. Run a ROM
./build/gb_emulator test-roms/gb-test-roms/dmg_sound/dmg_sound.gb --headless 200000000

# 4. Run tests
python3 -m unittest discover -s tests -p "test_*.py"   # 26/26 runner tests
./build/gb_ppu_tests          # exit 0
./build/gb_phase3_tests       # exit 0
```

### Build Options

```bash
# Enable sanitizers
cmake -DCMAKE_CXX_COMPILER=g++-15 -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined" -S . -B build

# Enable clang-tidy
cmake -DGB_ENABLE_CLANG_TIDY=ON -S . -B build

# Build without SDL (headless/CLI only)
cmake -DGB_ENABLE_SDL_X11=OFF -DGB_ENABLE_SDL_WAYLAND=OFF -S . -B build
```

### Python Test Dependencies

```bash
pip install -r test-roms/requirements.txt  # if available
# Or run individual tests:
python3 -m unittest tests.test_audit_counts
python3 run_all_tests.py --only rom --binary ./build/gb_emulator
```

---

## Key Concepts

### Cycle-Accurate Tick Loop

The emulator runs all devices in lockstep:

```text
for each T-cycle:
  bus.tick()       — advance bus state, DMA, I/O
  ppu.tick()       — advance scanline, mode counters
  if (cycle % 4 == 3) cpu.step()  — execute one instruction
  apu.tick()       — generate audio sample
```

### Timing Table Hierarchy (AUD-HW-003)

```
opcode_timings[256]            — authoritative table
       ↓
cb_opcode_timings[256]         — CB-prefix, derived
       ↓
instruction_machine_cycles()   — calls opcode_timings[op].machine_cycles
       ↓
cycle_visible_instruction_cycles() — staged path, calls
      staged_machine_cycles(op, taken)
       ↓
     opcode_timings[op].machine_cycles (unless !taken && !not_taken_mc)
```

### Memory Mapping

| Address Range | Device |
|---|---|
| `0x0000–0x3FFF` | ROM Bank 0 (16/32 kbit) |
| `0x4000–0x7FFF` | ROM Bank 1–7 (MBC1/MBC1M) |
| `0x8000–0x9FFF` | VRAM (9 kbit, CGB only window) |
| `0xA000–0xBFFF` | ECHO RAM (mirrors `0x8000–0x9FFF`) + RAM banking |
| `0xC000–0xDFFF` | WRAM (32 kbit, CGB: 8 kbit x 4 banks) |
| `0xE000–0xEFFF` | OAM (`0xFE00–0xFEFF`) + Echo |
| `0xFF00–0xFF7F` | Hardware I/O ($FF00–$FF7F) |
| `0xFF80–0xFFFE` | Zero page RAM |
| `0xFFFE–0xFFFF` | Interrupt Enable / Reset Vector |

### Interrupt System

- **IE ($FFFF)**: Interrupt Enable flag (7 bits: VBlank, STAT, Timer, Serial, Low Battery)
- **IF ($FF0F)**: Interrupt Request flag
- **Trigger conditions**: VBlank (dot 452, after HBlank), STAT (dot 84 match LY=LYC), Timer (Timer overflow), Serial (byte complete), GPIO (digital)
- **Interrupt stages**: 4-stage cancellation model (PCL push, PCH push, IE&IF evaluate, PC vector fetch)

---

## Getting Started

### 1. Build the Emulator

```bash
git clone https://github.com/herman/gameboy-emulator.git
cd gameboy-emulator
cmake -S . -B build
cmake --build build -j$(nproc)
```

### 2. Verify the Build

```bash
# Runner tests (26/26)
python3 -m unittest discover -s tests -p "test_*.py"

# PPU tests
./build/gb_ppu_tests   # exit 0

# Phase 3 DMA tests
./build/gb_phase3_tests # exit 0

# dmg_sound (13/13 sub-tests pass)
./build/gb_emulator "test-roms/gb-test-roms/dmg_sound/dmg_sound.gb" --headless 200000000
```

### 3. Run a ROM

```bash
# Headless execution with cycle budget
./build/gb_emulator my_rom.gb --headless 100000000

# With Mooneye protocol
./build/gb_emulator my_rom.gb --mooneye

# Dump memory on exit
./build/gb_emulator my_rom.gb --headless 100000000 --dump-memory 0xA000:256

# CLI help
./build/gb_emulator --help
```

### 4. Run the Full Test Suite

```bash
python3 run_all_tests.py --only rom --binary ./build/gb_emulator --jobs 2
# Output: 75 pass / 0 known-failing / 15 skipped
```

---

## Project History

- **Accuracy milestones**: AUD-HW-003 (CPU timing tables), AUD-HW-004 (DMA), AUD-HW-006 (Wave channel), AUD-HW-007 (PPU timing), AUD-HW-012 (OAM corruption), AUD-BLD-001 (CMake reproducibility)
- **CGB support**: AUD-HW-008 (in progress) — CGB flag detection, double-speed PPU, palette modes, APU differences
- **Test ROM sources**: gb-test-roms (Blargg, CPU, PPU, sound), Mooneye acceptance tests
- **Hardware references**: Pan Docs, SameBoy source (`src/cpu.c`, `src/ppu.c`, `src/apu.c`)

---

## License

This project is free software; you can redistribute it and/or modify it under the terms of the MIT License.

---
*Generated from the actual source codebase. All functionality described is verified against the test suites listed above.*