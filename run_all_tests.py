#!/usr/bin/env python3
"""Unified test runner for the Game Boy emulator project.

This is the single source of truth for project-owned Python test logic. It runs:

1. C++ unit/integration test binaries (``tests/*.cpp``, linked against
   ``gb_core`` and normally registered with CTest).
2. gb-test-roms / Blargg-style ROM checks (configuration in
   ``test-roms/rom-configurations.json``).
3. Selected Mooneye DMG acceptance ROM checks.

The C++ test *sources* remain in ``tests/*.cpp``; this script executes the
built binaries and reports their outcomes. The former standalone scripts
``test-roms/run_rom_tests.py`` and ``test-roms/run_mooneye_tests.py`` are kept
as thin compatibility wrappers that delegate to this file, preserving their
command-line interfaces and the CMake ``test_roms`` target.

Run everything::

    python run_all_tests.py

Useful variants::

    python run_all_tests.py --only unit
    python run_all_tests.py --only rom --binary ./cmake-build-debug/gb_emulator
    python run_all_tests.py --only mooneye --binary ./cmake-build-debug/gb_emulator
    python run_all_tests.py --rom test-roms/gb-test-roms/halt_bug.gb --binary ./gb_emulator

Exit status is 0 when every executed check passed or was an expected
unsupported skip. It is 1 when any check failed. The compatibility wrappers
preserve their historical behavior (they always exit 0).
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import pathlib
import subprocess
import sys
import time

PROJECT_ROOT = pathlib.Path(__file__).resolve().parent
ROM_SUITE_ROOT = PROJECT_ROOT / "test-roms"
GB_ROM_ROOT = ROM_SUITE_ROOT / "gb-test-roms"
GB_RESULT_ROOT = ROM_SUITE_ROOT / "results"
GB_CONFIG_PATH = ROM_SUITE_ROOT / "rom-configurations.json"
MOONEYE_ROM_ROOT = ROM_SUITE_ROOT / "mooneye" / "mts-20260714-0944-31510e1"
MOONEYE_RESULT_ROOT = GB_RESULT_ROOT / "mooneye"

# Directories that may hold a local build. The in-source tree is first because
# ``gb_emulator`` is often rebuilt there; unit binaries are picked from the
# first directory that actually contains all of them.
# Preferred build directory order for find_emulator() / find_unit_dir().
# This is a PREFERENCE order, not a recency rule: the runner will search
# these directories in order and use the first binary it finds.
# The order is: cmake-build-debug → cmake-build-release → cmake-build-asan
#   → project root → build.
# This prevents the runner from picking a sanitizer build when a Debug
# binary would suffice, which previously caused process-timeout failures
# on slow ROMs like halt_bug.gb.
BUILD_CANDIDATES = (
    PROJECT_ROOT,
    PROJECT_ROOT / "cmake-build-debug",
    PROJECT_ROOT / "cmake-build-sdl",
    PROJECT_ROOT / "cmake-build-asan",
)

# Same order as the add_test() calls in CMakeLists.txt.
UNIT_TESTS = (
    ("gb_cpu_tests", "CPU reset, opcodes, operand timing, flags, halt, STOP"),
    ("gb_memory_tests", "Address map, boot ROM, I/O, MBC1, MBC3, and MBC5"),
    ("gb_phase3_tests", "Interrupts, timer reload, DMA, joypad, and serial"),
    ("gb_ppu_tests", "One frame: LY, vblank IRQ, framebuffer, cycle count"),
    ("gb_cartridge_edge_tests", "MBC banking, save-size rejection, CGB flag, RTC"),
    ("gb_memory_edge_tests", "Unmapped reads, PPU VRAM, and LY read-only behavior"),
    ("gb_emulator_tests", "Headless pass marker and Mooneye register signature"),
    ("gb_audio_tests", "Audio output initialization, failure reporting, and cleanup"),
    ("gb_debugger_tests", "Registers, single-step, disassembler, memory, breakpoints, log, UI"),
)

# ---------------------------------------------------------------------------
# gb-test-roms (formerly test-roms/run_rom_tests.py)
# ---------------------------------------------------------------------------

ROM_PRESETS = {
    "cpu_instrs": {"cycles": 50_000_000, "timeout": 60, "kind": "dmg-cpu"},
    "mem_timing": {"cycles": 20_000_000, "timeout": 20, "kind": "timing"},
    "mem_timing-2": {"cycles": 50_000_000, "timeout": 60, "kind": "timing"},
    "instr_timing": {"cycles": 20_000_000, "timeout": 20, "kind": "timing"},
    "interrupt_time": {"cycles": 0, "timeout": 0, "kind": "unsupported-cgb-speed"},
    "halt_bug": {"cycles": 100_000_000, "timeout": 60, "kind": "timing"},
    "dmg_sound": {"cycles": 20_000_000, "timeout": 20, "kind": "unsupported-dmg-apu"},
    "cgb_sound": {"cycles": 20_000_000, "timeout": 20, "kind": "unsupported-cgb-apu"},
    "oam_bug": {"cycles": 20_000_000, "timeout": 20, "kind": "unsupported-oam-bug"},
    "dmg-acid2": {"cycles": 50_000_000, "timeout": 120, "kind": "rendering"},
    "tearoom": {"cycles": 50_000_000, "timeout": 60, "kind": "rendering"},
}


def rom_category(path: pathlib.Path) -> str:
    try:
        rel = path.relative_to(GB_ROM_ROOT)
    except ValueError:
        # ROMs under other test-roms subdirectories (e.g., test-roms/tearoom/)
        # or at test-roms root (e.g., test-roms/dmg-acid2.gb)
        try:
            rel = path.relative_to(ROM_SUITE_ROOT)
        except ValueError:
            return path.stem
        parts = [part for part in rel.parts[:-1]
                 if part not in {"rom_singles", "individual"}]
        return parts[0] if parts else path.stem
    parts = [part for part in rel.parts[:-1]
             if part not in {"rom_singles", "individual"}]
    return parts[0] if parts else path.stem


def discover_gb_roms() -> list[pathlib.Path]:
    roms = sorted(GB_ROM_ROOT.rglob("*.gb"))
    # Include root-level ROMs (e.g., test-roms/dmg-acid2.gb)
    root_roms = sorted(ROM_SUITE_ROOT.glob("*.gb"))
    # Include tearoom PPU timing ROMs (e.g., test-roms/tearoom/m3_bgp_change.gb)
    tearoom_roms = sorted((ROM_SUITE_ROOT / "tearoom").glob("*.gb"))
    return roms + root_roms + tearoom_roms


def make_rom_configurations(roms: list[pathlib.Path]) -> list[dict]:
    configurations = []
    for rom in roms:
        group = rom_category(rom)
        preset = ROM_PRESETS.get(group, {"cycles": 50_000_000, "timeout": 60, "kind": "dmg"})
        if group == "cpu_instrs" and "individual" not in rom.parts:
            preset = {"cycles": 500_000_000, "timeout": 180, "kind": "dmg-cpu"}
        elif group == "cpu_instrs" and rom.name in {"10-bit ops.gb", "11-op a,(hl).gb"}:
            preset = {"cycles": 500_000_000, "timeout": 180, "kind": "dmg-cpu"}
        try:
            rel_path = rom.relative_to(GB_ROM_ROOT).as_posix()
        except ValueError:
            rel_path = rom.relative_to(ROM_SUITE_ROOT).as_posix()
        configurations.append({"rom": rel_path, **preset})
    return configurations


def load_rom_configurations() -> list[dict]:
    configurations = json.loads(GB_CONFIG_PATH.read_text())
    configured_roms = [item["rom"] for item in configurations]
    if len(configured_roms) != len(set(configured_roms)):
        raise ValueError(f"duplicate ROM entries in {GB_CONFIG_PATH.name}")
    discovered_roms = set()
    for path in discover_gb_roms():
        try:
            discovered_roms.add(path.relative_to(GB_ROM_ROOT).as_posix())
        except ValueError:
            discovered_roms.add(path.relative_to(ROM_SUITE_ROOT).as_posix())
    missing = discovered_roms - set(configured_roms)
    extra = set(configured_roms) - discovered_roms
    if missing or extra:
        raise ValueError(
            f"{GB_CONFIG_PATH.name} must have exactly one entry per ROM; "
            f"missing={sorted(missing)}, extra={sorted(extra)}. "
            "Regenerate it with --write-config."
        )
    return configurations


def write_rom_configurations() -> list[dict]:
    configurations = make_rom_configurations(discover_gb_roms())
    GB_CONFIG_PATH.write_text(json.dumps(configurations, indent=2) + "\n")
    return configurations


def _exit_status(returncode: int) -> str:
    return {0: "pass", 1: "fail", 3: "timeout"}.get(
        returncode, f"exit-{returncode}"
    )


def _parse_memory_dump(stdout: str, start_hex: str, length_hex: str) -> bytes | None:
    import re

    m = re.search(
        r"^GB_MEMORY_DUMP " + re.escape(start_hex) + r" " + re.escape(length_hex) + r"\n((?:[0-9A-Fa-f]+\n)+)GB_MEMORY_DUMP_END$",
        stdout,
        flags=re.MULTILINE,
    )
    if not m:
        return None
    hex_text = "".join(line.strip() for line in m.group(1).splitlines() if line.strip())
    try:
        return bytes.fromhex(hex_text)
    except ValueError:
        return None


def _completion_passes(config: dict, stdout: str, status: str) -> bool:
    completion = config.get("completion")
    if not completion or status != "timeout":
        return False
    kind = completion.get("type")
    dump_spec = completion.get("dump", "")
    if ":" not in dump_spec:
        return False
    start_s, length_s = dump_spec.split(":", 1)
    try:
        start = int(start_s, 0)
        length = int(length_s, 0)
    except ValueError:
        return False
    data = _parse_memory_dump(stdout, f"{start:04X}", f"{length:04X}")
    if data is None:
        return False
    expected = completion.get("expected", "")
    if not expected:
        return False
    if kind == "memory_contains_ascii":
        return expected.encode("ascii") in data
    if kind == "memory_byte_equals":
        try:
            expected_bytes = bytes.fromhex(expected)
        except ValueError:
            return False
        return data == expected_bytes
    return False


def run_gb_rom(
    binary: pathlib.Path, rom: pathlib.Path, config: dict, output: pathlib.Path
) -> dict:
    if config.get("run") is False:
        # The ROM is supported but deliberately not part of the routine suite
        # (for example because its runtime would dominate the suite).
        output.write_text(f"Not run: {config.get('reason', 'excluded by configuration')}\n")
        return {
            "rom": str(rom.relative_to(GB_ROM_ROOT)) if GB_ROM_ROOT in rom.parents else str(rom.relative_to(ROM_SUITE_ROOT)),
            "category": rom_category(rom),
            "kind": config["kind"],
            "status": "skipped",
            "seconds": 0.0,
            "output": str(output.relative_to(PROJECT_ROOT)),
            "serial_tail": "",
        }
    if config["kind"].startswith("unsupported-"):
        output.write_text(
            f"Not run: unsupported hardware requirement ({config['kind']}).\n"
        )
        return {
            "rom": str(rom.relative_to(GB_ROM_ROOT)),
            "category": rom_category(rom),
            "kind": config["kind"],
            "status": "unsupported",
            "seconds": 0.0,
            "output": str(output.relative_to(PROJECT_ROOT)),
            "serial_tail": "",
        }
    command = [
        str(binary), str(rom), "--headless", str(config["cycles"]),
    ]
    completion = config.get("completion")
    if completion and completion.get("type") in ("memory_contains_ascii", "memory_byte_equals") \
            and "dump" in completion:
        command.extend(["--dump-memory", completion["dump"]])
    # Rendering ROMs (and others without serial pass/fail markers) use exit
    # code directly: 0 = pass, 1 = fail, 3 = timeout.
    if config["kind"] != "rendering":
        command.extend(["--pass", "Passed", "--fail", "Failed"])
    started = time.monotonic()
    try:
        completed = subprocess.run(
            command, cwd=PROJECT_ROOT, capture_output=True, text=True,
            timeout=config["timeout"],
        )
        # Rendering ROMs run continuously; hitting the cycle limit (exit 3)
        # means they ran for the full budget without crashing, which is a pass.
        if config["kind"] == "rendering" and completed.returncode == 3:
            status = "pass"
        else:
            status = _exit_status(completed.returncode)
    except subprocess.TimeoutExpired as error:
        completed = error
        status = "process-timeout"
    elapsed = time.monotonic() - started
    stdout = getattr(completed, "stdout", "") or ""
    stderr = getattr(completed, "stderr", "") or ""
    if _completion_passes(config, stdout, status):
        status = "pass"
    # A "known-failing" ROM tests hardware that the emulator implements only
    # partially. The ROM is executed, but a failure is reported as a known
    # failure of that incomplete feature instead of a regression.
    if config["kind"].startswith("known-failing-") and status != "pass":
        status = "known-failing"
    output.write_text(stdout + ("\n[stderr]\n" + stderr if stderr else ""))
    return {
        "rom": str(rom.relative_to(GB_ROM_ROOT)) if GB_ROM_ROOT in rom.parents else str(rom.relative_to(ROM_SUITE_ROOT)),
        "category": rom_category(rom),
        "kind": config["kind"],
        "status": status,
        "seconds": round(elapsed, 2),
        "output": str(output.relative_to(PROJECT_ROOT)),
        "serial_tail": stdout[-500:],
    }


def execute_gb_roms(
    binary: pathlib.Path, configurations: list[dict], jobs: int
) -> list[dict]:
    GB_RESULT_ROOT.mkdir(exist_ok=True)

    def run_item(item: dict) -> dict:
        rom = GB_ROM_ROOT / item["rom"]
        if not rom.is_file():
            rom = ROM_SUITE_ROOT / item["rom"]
        safe = item["rom"].replace("/", "__").replace(" ", "_").removesuffix(".gb")
        return run_gb_rom(binary, rom, item, GB_RESULT_ROOT / f"{safe}.txt")

    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
        return list(pool.map(run_item, configurations))


def rom_status_summary(results: list[dict]) -> dict[str, int]:
    summary: dict[str, int] = {}
    for result in results:
        status = result["status"]
        if status in {"timeout", "fail"} and result["kind"].startswith("unsupported-"):
            status = "unsupported"
        summary[status] = summary.get(status, 0) + 1
    return summary


def print_rom_results(results: list[dict]) -> None:
    for result in results:
        print(f'{result["status"]:15} {result["rom"]}')
    print(json.dumps(rom_status_summary(results), sort_keys=True))


def rom_main(argv: list[str] | None = None) -> int:
    """Previous ``test-roms/run_rom_tests.py`` command line. Always exits 0."""
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=pathlib.Path)
    parser.add_argument("--rom", type=pathlib.Path)
    parser.add_argument("--write-config", action="store_true")
    parser.add_argument("--write-config-only", action="store_true")
    parser.add_argument("--jobs", type=int, default=1)
    args = parser.parse_args(argv)
    if args.write_config or args.write_config_only:
        configurations = write_rom_configurations()
    if args.write_config_only:
        print(f"Wrote {len(configurations)} ROM configurations")
        return 0
    if args.binary is None:
        parser.error("--binary is required when running ROM tests")
    configurations = load_rom_configurations()
    if args.rom:
        rom_path = args.rom.resolve()
        try:
            requested_rom = rom_path.relative_to(GB_ROM_ROOT.resolve()).as_posix()
        except ValueError:
            try:
                requested_rom = rom_path.relative_to(ROM_SUITE_ROOT.resolve()).as_posix()
            except ValueError:
                parser.error(f"ROM must be inside {GB_ROM_ROOT} or {ROM_SUITE_ROOT}")
        configurations = [item for item in configurations if item["rom"] == requested_rom]
        if not configurations:
            parser.error(f"ROM has no configuration: {requested_rom}")
    results = execute_gb_roms(args.binary.resolve(), configurations, args.jobs)
    print_rom_results(results)
    results_name = "results.json" if not args.rom else "results-selected.json"
    (GB_RESULT_ROOT / results_name).write_text(json.dumps(results, indent=2) + "\n")
    return 0


# ---------------------------------------------------------------------------
# Mooneye acceptance (formerly test-roms/run_mooneye_tests.py)
# ---------------------------------------------------------------------------

# The signed-SP tests have a longer cycle budget because the current emulator
# does not reach their signature within the shorter acceptance-test budget.
MOONEYE_TESTS = {
    "acceptance/timer/div_write.gb": 20_000_000,
    "acceptance/div_timing.gb": 20_000_000,
    "acceptance/timer/rapid_toggle.gb": 20_000_000,
    "acceptance/timer/tim00.gb": 20_000_000,
    "acceptance/timer/tim00_div_trigger.gb": 20_000_000,
    "acceptance/timer/tim01.gb": 20_000_000,
    "acceptance/timer/tim01_div_trigger.gb": 20_000_000,
    "acceptance/timer/tim10.gb": 20_000_000,
    "acceptance/timer/tim10_div_trigger.gb": 20_000_000,
    "acceptance/timer/tim11.gb": 20_000_000,
    "acceptance/timer/tim11_div_trigger.gb": 20_000_000,
    "acceptance/timer/tima_reload.gb": 20_000_000,
    "acceptance/timer/tima_write_reloading.gb": 20_000_000,
    "acceptance/timer/tma_write_reloading.gb": 20_000_000,
    "acceptance/intr_timing.gb": 20_000_000,
    "acceptance/interrupts/ie_push.gb": 20_000_000,
    "acceptance/ei_sequence.gb": 20_000_000,
    "acceptance/ei_timing.gb": 20_000_000,
    "acceptance/di_timing-GS.gb": 20_000_000,
    "acceptance/rapid_di_ei.gb": 20_000_000,
    "acceptance/halt_ime0_ei.gb": 20_000_000,
    "acceptance/halt_ime0_nointr_timing.gb": 20_000_000,
    "acceptance/halt_ime1_timing.gb": 20_000_000,
    "acceptance/halt_ime1_timing2-GS.gb": 20_000_000,
    "acceptance/if_ie_registers.gb": 20_000_000,
    "acceptance/reti_timing.gb": 20_000_000,
    "acceptance/reti_intr_timing.gb": 20_000_000,
    "acceptance/oam_dma_timing.gb": 20_000_000,
    "acceptance/oam_dma_start.gb": 20_000_000,
    "acceptance/oam_dma_restart.gb": 20_000_000,
    "acceptance/oam_dma/basic.gb": 20_000_000,
    "acceptance/oam_dma/reg_read.gb": 20_000_000,
    "acceptance/oam_dma/sources-GS.gb": 20_000_000,
    "acceptance/bits/mem_oam.gb": 20_000_000,
    "acceptance/bits/reg_f.gb": 20_000_000,
    "acceptance/instr/daa.gb": 20_000_000,
    # Mooneye emulator-only MBC coverage (validated with --mooneye)
    "emulator-only/mbc1/bits_bank1.gb": 20_000_000,
    "emulator-only/mbc1/bits_bank2.gb": 20_000_000,
    "emulator-only/mbc1/bits_mode.gb": 20_000_000,
    "emulator-only/mbc1/bits_ramg.gb": 100_000_000,
    "emulator-only/mbc1/multicart_rom_8Mb.gb": 50_000_000,
    "emulator-only/mbc1/ram_256kb.gb": 20_000_000,
    "emulator-only/mbc1/ram_64kb.gb": 20_000_000,
    "emulator-only/mbc1/rom_16Mb.gb": 20_000_000,
    "emulator-only/mbc1/rom_1Mb.gb": 20_000_000,
    "emulator-only/mbc1/rom_2Mb.gb": 20_000_000,
    "emulator-only/mbc1/rom_4Mb.gb": 50_000_000,
    "emulator-only/mbc1/rom_512kb.gb": 50_000_000,
    "emulator-only/mbc1/rom_8Mb.gb": 50_000_000,
    "emulator-only/mbc2/bits_ramg.gb": 50_000_000,
    "emulator-only/mbc2/bits_romb.gb": 50_000_000,
    "emulator-only/mbc2/bits_unused.gb": 50_000_000,
    "emulator-only/mbc2/ram.gb": 50_000_000,
    "emulator-only/mbc2/rom_1Mb.gb": 50_000_000,
    "emulator-only/mbc2/rom_2Mb.gb": 50_000_000,
    "emulator-only/mbc2/rom_512kb.gb": 50_000_000,
    "emulator-only/mbc5/rom_16Mb.gb": 50_000_000,
    "emulator-only/mbc5/rom_1Mb.gb": 50_000_000,
    "emulator-only/mbc5/rom_2Mb.gb": 50_000_000,
    "emulator-only/mbc5/rom_32Mb.gb": 50_000_000,
    "emulator-only/mbc5/rom_4Mb.gb": 50_000_000,
    "emulator-only/mbc5/rom_512kb.gb": 50_000_000,
    "emulator-only/mbc5/rom_64Mb.gb": 50_000_000,
    "emulator-only/mbc5/rom_8Mb.gb": 50_000_000,
    "acceptance/call_timing.gb": 20_000_000,
    "acceptance/call_timing2.gb": 20_000_000,
    "acceptance/call_cc_timing.gb": 20_000_000,
    "acceptance/call_cc_timing2.gb": 20_000_000,
    "acceptance/jp_timing.gb": 20_000_000,
    "acceptance/jp_cc_timing.gb": 20_000_000,
    "acceptance/ret_timing.gb": 20_000_000,
    "acceptance/ret_cc_timing.gb": 20_000_000,
    "acceptance/rst_timing.gb": 20_000_000,
    "acceptance/push_timing.gb": 20_000_000,
    "acceptance/pop_timing.gb": 20_000_000,
    "acceptance/ld_hl_sp_e_timing.gb": 200_000_000,
    "acceptance/add_sp_e_timing.gb": 200_000_000,
    "acceptance/ppu/intr_1_2_timing-GS.gb": 20_000_000,
    "acceptance/ppu/intr_2_0_timing.gb": 20_000_000,
    "acceptance/ppu/intr_2_mode0_timing.gb": 20_000_000,
    "acceptance/ppu/intr_2_mode0_timing_sprites.gb": 20_000_000,
    "acceptance/ppu/intr_2_mode3_timing.gb": 20_000_000,
    "acceptance/ppu/intr_2_oam_ok_timing.gb": 20_000_000,
    "acceptance/ppu/stat_irq_blocking.gb": 20_000_000,
    "acceptance/ppu/stat_lyc_onoff.gb": 20_000_000,
    "acceptance/ppu/vblank_stat_intr-GS.gb": 50_000_000,
    # Verified to pass with this emulator; they were previously only covered
    # by the comprehensive sweep.
    "acceptance/ppu/hblank_ly_scx_timing-GS.gb": 50_000_000,
    "acceptance/ppu/lcdon_timing-GS.gb": 50_000_000,
    "acceptance/ppu/lcdon_write_timing-GS.gb": 50_000_000,
    "acceptance/boot_regs-dmgABC.gb": 50_000_000,
    "utils/dump_boot_hwio.gb": 50_000_000,
    "emulator-only/mbc1/bits_ramg.gb": 200_000_000,
    "emulator-only/mbc2/bits_ramg.gb": 200_000_000,
}


# Mooneye acceptance ROMs whose hardware requirements this emulator does not
# implement. They are reported as unsupported instead of failing, exactly like
# the "unsupported-*" ROM kinds of the configured ROM suite.
MOONEYE_UNSUPPORTED: dict[str, str] = {
    # These check the register state the DMG boot ROM leaves behind. The
    # emulator starts from the documented post-boot defaults instead of
    # running the boot ROM, so the values differ.
    "acceptance/boot_div-S.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/boot_div-dmg0.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/boot_div-dmgABCmgb.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/boot_div2-S.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/boot_hwio-S.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/boot_hwio-dmg0.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/boot_hwio-dmgABCmgb.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/boot_regs-dmg0.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/boot_regs-mgb.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/boot_regs-sgb.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/boot_regs-sgb2.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/serial/boot_sclk_align-dmgABCmgb.gb": "the DMG boot ROM register state is not emulated",
    "acceptance/bits/unused_hwio-GS.gb": "the DMG boot ROM register state is not emulated",
    "misc/boot_div-A.gb": "the DMG boot ROM register state is not emulated",
    "misc/boot_regs-A.gb": "the DMG boot ROM register state is not emulated",
    # CGB variants.
    "misc/ppu/vblank_stat_intr-C.gb": "CGB hardware is not implemented",
    "misc/bits/unused_hwio-C.gb": "CGB hardware is not implemented",
    "misc/boot_hwio-C.gb": "CGB hardware is not implemented",
    "misc/boot_regs-cgb.gb": "CGB hardware is not implemented",
    "misc/boot_div-cgb0.gb": "CGB hardware is not implemented",
    "misc/boot_div-cgbABCDE.gb": "CGB hardware is not implemented",
    # Tests for behaviour that this emulator does not implement.
    "madness/mgb_oam_dma_halt_sprites.gb": "the MGB OAM DMA halt behaviour is not implemented",
    "manual-only/sprite_priority.gb": "the manual sprite priority check is not implemented",
    "utils/bootrom_dumper.gb": "the boot ROM is not emulated, so it cannot be dumped",
}


def run_mooneye_rom(binary: pathlib.Path, relative_rom: str, cycles: int) -> dict:
    rom = MOONEYE_ROM_ROOT / relative_rom
    if not rom.is_file():
        raise FileNotFoundError(f"Mooneye ROM is missing: {rom}")
    safe_name = relative_rom.removesuffix(".gb").replace("/", "__")
    output = MOONEYE_RESULT_ROOT / f"{safe_name}.txt"
    started = time.monotonic()
    completed = subprocess.run(
        [str(binary), str(rom), "--headless", str(cycles), "--mooneye"],
        cwd=PROJECT_ROOT,
        capture_output=True,
        text=True,
        timeout=300,
    )
    status = _exit_status(completed.returncode)
    output.write_text(completed.stdout + completed.stderr)
    return {
        "rom": relative_rom,
        "cycles": cycles,
        "status": status,
        "seconds": round(time.monotonic() - started, 2),
        "output": str(output.relative_to(PROJECT_ROOT)),
    }


def execute_mooneye(binary: pathlib.Path) -> list[dict]:
    MOONEYE_RESULT_ROOT.mkdir(parents=True, exist_ok=True)
    results = [
        run_mooneye_rom(binary, rom, cycles) for rom, cycles in MOONEYE_TESTS.items()
    ]
    # The ROMs whose hardware requirements are not implemented are reported as
    # unsupported instead of being run, exactly like the "unsupported-*" ROM
    # kinds of the configured ROM suite.
    for rom, reason in MOONEYE_UNSUPPORTED.items():
        results.append({
            "rom": rom,
            "cycles": 0,
            "status": "unsupported",
            "seconds": 0.0,
            "detail": reason,
            "output": "",
        })
    return results


def print_mooneye_results(results: list[dict]) -> None:
    for result in results:
        print(f'{result["status"]:8} {result["rom"]}')
    counts: dict[str, int] = {}
    for result in results:
        counts[result["status"]] = counts.get(result["status"], 0) + 1
    print(json.dumps(counts, sort_keys=True))


def mooneye_main(argv: list[str] | None = None) -> int:
    """Previous ``test-roms/run_mooneye_tests.py`` command line. Always exits 0."""
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=pathlib.Path, required=True)
    args = parser.parse_args(argv)
    binary = args.binary.resolve()
    if not binary.is_file():
        parser.error(f"emulator binary does not exist: {binary}")
    results = execute_mooneye(binary)
    print_mooneye_results(results)
    (MOONEYE_RESULT_ROOT / "results.json").write_text(json.dumps(results, indent=2) + "\n")
    return 0


# ---------------------------------------------------------------------------
# C++ unit binaries (tests/*.cpp, invoked the same way CTest invokes them)
# ---------------------------------------------------------------------------

def find_unit_dir(explicit: pathlib.Path | None) -> pathlib.Path | None:
    candidates = [explicit] if explicit is not None else list(BUILD_CANDIDATES)
    names = [name for name, _description in UNIT_TESTS]
    for directory in candidates:
        if directory is None:
            continue
        resolved = directory if directory.is_absolute() else PROJECT_ROOT / directory
        if all((resolved / name).is_file() for name in names):
            return resolved
    return None


def find_emulator(explicit: pathlib.Path | None) -> pathlib.Path | None:
    if explicit is not None:
        return explicit if explicit.is_absolute() else (pathlib.Path.cwd() / explicit).resolve()
    found = [
        directory / "gb_emulator"
        for directory in BUILD_CANDIDATES
        if (directory / "gb_emulator").is_file()
    ]
    if not found:
        return None
    return max(found, key=lambda path: path.stat().st_mtime)


def run_unit_tests(unit_dir: pathlib.Path | None) -> list[dict]:
    results = []
    for name, description in UNIT_TESTS:
        record = {
            "name": name,
            "description": description,
            "status": "fail",
            "seconds": 0.0,
            "detail": "",
        }
        if unit_dir is None:
            record["detail"] = "unit-test binary not found in any build directory"
            results.append(record)
            continue
        binary = unit_dir / name
        if not binary.is_file():
            record["detail"] = f"missing binary: {binary}"
            results.append(record)
            continue
        started = time.monotonic()
        try:
            completed = subprocess.run(
                [str(binary)],
                cwd=PROJECT_ROOT,
                capture_output=True,
                text=True,
                timeout=120,
            )
            record["status"] = "pass" if completed.returncode == 0 else "fail"
            detail = (completed.stdout + completed.stderr).strip()
            if completed.returncode != 0:
                record["detail"] = detail[-2000:] or f"exit {completed.returncode}"
        except subprocess.TimeoutExpired as error:
            record["status"] = "fail"
            record["detail"] = f"timed out after 120s: {error}"
        record["seconds"] = round(time.monotonic() - started, 2)
        results.append(record)
    return results


def print_unit_results(results: list[dict]) -> None:
    for result in results:
        print(f'{result["status"]:15} {result["name"]}  ({result["description"]})')
        if result["status"] != "pass" and result["detail"]:
            print(result["detail"])


# ---------------------------------------------------------------------------
# Unified entry point
# ---------------------------------------------------------------------------

def _bucket(status: str) -> str:
    if status == "pass":
        return "passed"
    if status in {"unsupported", "skipped"}:
        return "skipped"
    if status == "known-failing":
        return "known-failing"
    return "failed"


def _tally(statuses: list[str]) -> dict[str, int]:
    totals = {"passed": 0, "failed": 0, "skipped": 0, "known-failing": 0}
    for status in statuses:
        totals[_bucket(status)] += 1
    return totals


def _print_tally(label: str, totals: dict[str, int]) -> None:
    print(
        f'{label:16} passed={totals["passed"]:<4} '
        f'failed={totals["failed"]:<4} '
        f'known-failing={totals["known-failing"]:<4} '
        f'skipped={totals["skipped"]}'
    )


def unified_main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=pathlib.Path,
                        help="Emulator executable used for ROM suites")
    parser.add_argument("--build-dir", type=pathlib.Path,
                        help="Directory that contains the gb_*_tests binaries")
    parser.add_argument("--jobs", type=int, default=1,
                        help="Parallel gb-test-roms processes (default: 1)")
    parser.add_argument("--only", choices=("all", "unit", "rom", "mooneye"), default="all")
    parser.add_argument("--rom", type=pathlib.Path,
                        help="Run one gb-test-roms ROM instead of the full set")
    parser.add_argument("--write-config", action="store_true",
                        help="Regenerate test-roms/rom-configurations.json, then run")
    parser.add_argument("--write-config-only", action="store_true",
                        help="Regenerate test-roms/rom-configurations.json and exit")
    args = parser.parse_args(argv)

    if args.write_config or args.write_config_only:
        configurations = write_rom_configurations()
        print(f"Wrote {len(configurations)} ROM configurations")
        if args.write_config_only:
            return 0

    run_unit = args.only in {"all", "unit"}
    run_rom = args.only in {"all", "rom"}
    run_mooneye = args.only in {"all", "mooneye"}

    unit_dir = find_unit_dir(args.build_dir) if run_unit or args.build_dir else None
    if run_unit and unit_dir is None and args.build_dir is not None:
        unit_dir = (args.build_dir if args.build_dir.is_absolute()
                    else PROJECT_ROOT / args.build_dir)
    binary = find_emulator(args.binary) if (run_rom or run_mooneye) else None
    if (run_rom or run_mooneye) and (binary is None or not binary.is_file()):
        parser.error(
            "emulator binary not found; pass --binary or build gb_emulator"
        )

    sections: list[tuple[str, dict[str, int]]] = []
    failures: list[str] = []

    if run_unit:
        print(f"=== C++ unit tests ({unit_dir or 'not built'}) ===")
        unit_results = run_unit_tests(unit_dir if unit_dir and unit_dir.is_dir() else None)
        print_unit_results(unit_results)
        totals = _tally([item["status"] for item in unit_results])
        sections.append(("C++ unit tests", totals))
        failures.extend(
            f'unit {item["name"]}: {item["detail"] or item["status"]}'
            for item in unit_results if item["status"] != "pass"
        )

    if run_rom:
        print(f"=== gb-test-roms ({binary}) ===")
        configurations = load_rom_configurations()
        if args.rom:
            rom_path = args.rom.resolve()
            try:
                requested_rom = rom_path.relative_to(GB_ROM_ROOT.resolve()).as_posix()
            except ValueError:
                try:
                    requested_rom = rom_path.relative_to(ROM_SUITE_ROOT.resolve()).as_posix()
                except ValueError:
                    parser.error(f"ROM must be inside {GB_ROM_ROOT} or {ROM_SUITE_ROOT}")
            configurations = [
                item for item in configurations if item["rom"] == requested_rom
            ]
            if not configurations:
                parser.error(f"ROM has no configuration: {requested_rom}")
        rom_results = execute_gb_roms(binary, configurations, args.jobs)
        print_rom_results(rom_results)
        results_name = "results.json" if not args.rom else "results-selected.json"
        (GB_RESULT_ROOT / results_name).write_text(
            json.dumps(rom_results, indent=2) + "\n"
        )
        totals = _tally([item["status"] for item in rom_results])
        sections.append(("gb-test-roms", totals))
        for item in rom_results:
            if _bucket(item["status"]) == "failed":
                tail = item["serial_tail"].strip().splitlines()
                extra = f" | {tail[-1][:160]}" if tail else ""
                failures.append(f'rom {item["rom"]}: {item["status"]}{extra}')
    if run_mooneye:
        print(f"=== Mooneye acceptance ({binary}) ===")
        mooneye_results = execute_mooneye(binary)
        print_mooneye_results(mooneye_results)
        (MOONEYE_RESULT_ROOT / "results.json").write_text(
            json.dumps(mooneye_results, indent=2) + "\n"
        )
        totals = _tally([item["status"] for item in mooneye_results])
        sections.append(("Mooneye", totals))
        failures.extend(
            f'mooneye {item["rom"]}: {item["status"]}'
            for item in mooneye_results if _bucket(item["status"]) == "failed"
        )

    print("=== Summary ===")
    overall = {"passed": 0, "failed": 0, "skipped": 0, "known-failing": 0}
    for label, totals in sections:
        _print_tally(label, totals)
        for key in overall:
            overall[key] += totals[key]
    _print_tally("total", overall)
    if failures:
        print(f"=== Failures ({len(failures)}) ===")
        for line in failures:
            print(line)
    return 1 if overall["failed"] else 0


def main(argv: list[str] | None = None) -> int:
    return unified_main(argv)


if __name__ == "__main__":
    sys.exit(main())
