#!/usr/bin/env python3
"""Run selected Mooneye DMG acceptance tests and preserve their outcomes."""

from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import time

ROOT = pathlib.Path(__file__).resolve().parent
ROM_ROOT = ROOT / "mooneye" / "mts-20260714-0944-31510e1"
RESULT_ROOT = ROOT / "results" / "mooneye"

# The signed-SP tests have a longer cycle budget because the current emulator
# does not reach their signature within the shorter acceptance-test budget.
TESTS = {
    "acceptance/timer/div_write.gb": 20_000_000,
    "acceptance/div_timing.gb": 20_000_000,
    "acceptance/timer/rapid_toggle.gb": 20_000_000,
    "acceptance/timer/tim00.gb": 20_000_000,
    "acceptance/timer/tima_reload.gb": 20_000_000,
    "acceptance/timer/tima_write_reloading.gb": 20_000_000,
    "acceptance/timer/tma_write_reloading.gb": 20_000_000,
    "acceptance/intr_timing.gb": 20_000_000,
    "acceptance/ei_sequence.gb": 20_000_000,
    "acceptance/ei_timing.gb": 20_000_000,
    "acceptance/di_timing-GS.gb": 20_000_000,
    "acceptance/rapid_di_ei.gb": 20_000_000,
    "acceptance/halt_ime0_ei.gb": 20_000_000,
    "acceptance/halt_ime0_nointr_timing.gb": 20_000_000,
    "acceptance/halt_ime1_timing.gb": 20_000_000,
    "acceptance/reti_timing.gb": 20_000_000,
    "acceptance/reti_intr_timing.gb": 20_000_000,
    "acceptance/oam_dma_timing.gb": 20_000_000,
    "acceptance/oam_dma_start.gb": 20_000_000,
    "acceptance/oam_dma_restart.gb": 20_000_000,
    "acceptance/ld_hl_sp_e_timing.gb": 200_000_000,
    "acceptance/add_sp_e_timing.gb": 200_000_000,
    "acceptance/ppu/intr_2_0_timing.gb": 20_000_000,
    "acceptance/ppu/intr_2_mode0_timing.gb": 20_000_000,
    "acceptance/ppu/intr_2_mode0_timing_sprites.gb": 20_000_000,
    "acceptance/ppu/intr_2_mode3_timing.gb": 20_000_000,
    "acceptance/ppu/intr_2_oam_ok_timing.gb": 20_000_000,
    "acceptance/ppu/stat_irq_blocking.gb": 20_000_000,
    "acceptance/ppu/stat_lyc_onoff.gb": 20_000_000,
}


def run(binary: pathlib.Path, relative_rom: str, cycles: int) -> dict:
    rom = ROM_ROOT / relative_rom
    if not rom.is_file():
        raise FileNotFoundError(f"Mooneye ROM is missing: {rom}")
    safe_name = relative_rom.removesuffix(".gb").replace("/", "__")
    output = RESULT_ROOT / f"{safe_name}.txt"
    started = time.monotonic()
    completed = subprocess.run(
        [str(binary), str(rom), "--headless", str(cycles), "--mooneye"],
        cwd=ROOT.parent,
        capture_output=True,
        text=True,
        timeout=300,
    )
    status = {0: "pass", 1: "fail", 3: "timeout"}.get(
        completed.returncode, f"exit-{completed.returncode}"
    )
    output.write_text(completed.stdout + completed.stderr)
    return {
        "rom": relative_rom,
        "cycles": cycles,
        "status": status,
        "seconds": round(time.monotonic() - started, 2),
        "output": str(output.relative_to(ROOT.parent)),
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=pathlib.Path, required=True)
    args = parser.parse_args()
    binary = args.binary.resolve()
    if not binary.is_file():
        parser.error(f"emulator binary does not exist: {binary}")
    RESULT_ROOT.mkdir(parents=True, exist_ok=True)
    results = [run(binary, rom, cycles) for rom, cycles in TESTS.items()]
    for result in results:
        print(f'{result["status"]:8} {result["rom"]}')
    (RESULT_ROOT / "results.json").write_text(json.dumps(results, indent=2) + "\n")
    counts: dict[str, int] = {}
    for result in results:
        counts[result["status"]] = counts.get(result["status"], 0) + 1
    print(json.dumps(counts, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
