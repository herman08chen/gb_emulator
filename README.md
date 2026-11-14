# Game Boy Emulator

A cycle-accurate Game Boy (DMG) and Color Game Boy (CGB) emulator focused on hardware precision.

![GB Logo](https://raw.githubusercontent.com/herman/emulator-project/main/assets/gb-logo.svg)

---

## � About This Project

This emulator accurately recreates the Nintendo Game Boy (DMG) and Game Boy Color (CGB) hardware. The core focus is **instruction-perfect timing** — every memory access, bus arbitration, and PPU/APU cycle is modeled against documented hardware behavior and verified against test ROMs.

The emulator implements:
- **DMG mode**: 100% accurate — all accuracy milestones (AUD-HW-003 through AUD-HW-007, AUD-HW-012) are resolved
- **CGB mode**: Under active development (AUD-HW-008) — CGB flag detection, double-speed PPU, palette modes, and APU differences

---

## ✅ Current Status

| Metric | Result |
|---|---|
| **DMG Accuracy** | 100% — all accuracy milestones resolved |
| **Runner Tests** | 26/26 ✅ |
| **CTest** (all builds) | 10/10 ✅ |
| **Blargg Tests** | 75 pass / 0 known-failing / 15 skipped ✅ |
| **Mooneye Tests** | 91 pass / 0 failed / 24 unsupported ✅ |
| **dmg_sound** | 13/13 sub-tests pass ✅ |
| **Phase 3 DMA Tests** | exit 0 ✅ |
| **PPU Tests** | exit 0 ✅ |

**CGB Support** — AUD-HW-008: In progress. Core CGB flag detection and ROM loading functional; double-speed PPU and basic palettes implemented. CGB APU (second wave channel, frame sequencer) pending.

> **Note**: This repository has been cleaned — only compilation-critical files are tracked in git. Test ROMs, docs, and non-essential assets are available separately.

---

## � Quick Start

1. **Build**:
   ```bash
   cmake -S . -B build
   cmake --build build -j$(nproc)
   ```

2. **Run a ROM**:
   ```bash
   ./build/gb_emulator test-roms/gb-test-roms/dmg_sound/dmg_sound.gb --headless 200000000
   ```

3. **Run the test suites**:
   ```bash
   # Runner tests (26 cases)
   python3 -m unittest discover -s tests -p "test_*.py"

   # PPU tests
   ./build/gb_ppu_tests

   # dmg_sound (13 ROMs)
   ./build/gb_emulator "test-roms/gb-test-roms/dmg_sound/dmg_sound.gb" --headless 200000000
   ```

---

## � Usage

```
./build/gb_emulator <rom.gb> [options]
```

### Key Options

| Flag | Description |
|---|---|
| `--headless N` | Run N T-cycles without a display window |
| `--mooneye` | Detect Mooneye `LD B,B` register signature |
| `--dump-memory S:L` | Print memory range `[S,S+L)` as hex on exit |
| `--cycles N` | Execute N T-cycles and exit |
| `--frames N` | Execute N frames and exit |

### Example: Headless execution with marker detection
```bash
./build/gb_emulator test-roms/gb-test-roms/cpu_instrs/cpu_instrs.gb \
    --headless 50000000 --mooneye
```

---

## � Test Suites

| Suite | Result | Details |
|---|---|---|
| **Runner** | **26/26** | All integration tests |
| **CTest** | **10/10** | Debug, Release, ASan+UBSan |
| **Blargg** | **75/0/0/15** | Instruction timing, mem_timing, etc. |
| **Mooneye** | **91/0/24** | DMG acceptance ROMs |
| **dmg_sound** | **13/13** | All sub-tests pass (status 00) |
| **Phase 3 DMA** | exit 0 | DMA timing verification |
| **PPU Tests** | exit 0 | PPU renderer and timing |

---

## � Roadmap (AUD-HW-008: CGB Support)

| Phase | Description | Status |
|---|---|---|
| **PPU differences** | Double-speed mode, palette modes 0/1/2, tile set switching | ✅ Partially implemented |
| **APU differences** | Second wave channel, frame sequencer (7-step vs 6-master volume, panning | 🟡 In progress |
| **MBC banking** | MBC1M, ROM banking switch, rumble support | 🟢 Planned |
| **CGB boot ROM** | CGB boot ROM execution and state tracking | 🟢 Planned |

> **CGB note**: CGB ROMs can now load and run, but full accuracy (APU, boot ROM, MBC banking) is a separate milestone.

---

## � File Structure (Essential Files Only)

```
.
├── CMakeLists.txt          # Build configuration
├── main.cpp                # Entry point and CLI handling
├── implementation/         # Core emulator source
│   ├── apu.cpp / apu.h     # Audio APU (DMG + CGB partial)
│   ├── cpu.cpp / cpu.h     # CPU core + timing tables
│   ├── ppu.cpp / ppu.h     # PPU renderer + timing
│   ├── memory_bus.cpp / .h # Memory mapping + DMA
│   └── ...
├── test-roms/              # Test ROMs (not in git — see docs)
├── docs/                   # Audit & roadmap documentation
├── tests/                  # Python test runners
│   ├── test_*.py           # 26 runner tests
│   └── test_audit_counts.py
└── README.md               # This file
```

> **Note**: Full test ROMs, gb-test-roms, and docs directories are available via the project's test asset repository but are not included in the git tree.

---

## � Getting Started

| Step | Command | Purpose |
|---|---|---|
| **1. Clone** | `git clone https://github.com/herman/gameboy-emulator.git` | Get the source code |
| **2. Build** | `cmake -S . -B build && cmake --build build -j$(nproc)` | Compile the emulator |
| **3. Test** | `python3 -m unittest discover -s tests -p "test_*.py"` | Verify 26/26 runner passes |
| **4. Run** | `./build/gb_emulator <rom.gb>` | Play a Game Boy ROM |

---

## � Credits

- **Author**: Herman (project maintainer)
- **Hardware Docs**: Pan Docs, SameBoy source code
- **Test ROMs**: gb-test-roms (Blargg, CPU, PPU, sound), Mooneye acceptance tests
- **Accuracy Milestones**: AUD-HW-003 through AUD-HW-007, AUD-HW-012, AUD-BLD-001

---

*This emulator is work-in-progress. DMG accuracy is complete; CGB support is the next major milestone.*

---

*Generated for the Game Boy Emulator project. For issues or contributions, see the project repository.*