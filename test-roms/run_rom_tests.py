#!/usr/bin/env python3
"""Run every downloaded ROM with a reproducible per-ROM configuration."""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import pathlib
import subprocess
import time

ROOT = pathlib.Path(__file__).resolve().parent
ROM_ROOT = ROOT / "gb-test-roms"
RESULT_ROOT = ROOT / "results"

PRESETS = {
    "cpu_instrs": {"cycles": 50_000_000, "timeout": 60, "kind": "dmg-cpu"},
    "mem_timing": {"cycles": 20_000_000, "timeout": 20, "kind": "timing"},
    "mem_timing-2": {"cycles": 20_000_000, "timeout": 20, "kind": "timing"},
    "instr_timing": {"cycles": 20_000_000, "timeout": 20, "kind": "timing"},
    "interrupt_time": {"cycles": 0, "timeout": 0, "kind": "unsupported-cgb-speed"},
    "halt_bug": {"cycles": 20_000_000, "timeout": 20, "kind": "timing"},
    "dmg_sound": {"cycles": 20_000_000, "timeout": 20, "kind": "dmg-apu"},
    "cgb_sound": {"cycles": 20_000_000, "timeout": 20, "kind": "unsupported-cgb-apu"},
    "oam_bug": {"cycles": 20_000_000, "timeout": 20, "kind": "unsupported-oam-bug"},
}


def category(path: pathlib.Path) -> str:
    parts = [part for part in path.relative_to(ROM_ROOT).parts[:-1]
             if part not in {"rom_singles", "individual"}]
    return parts[0] if parts else path.stem


def discover() -> list[pathlib.Path]:
    return sorted(ROM_ROOT.rglob("*.gb"))


def make_configurations(roms: list[pathlib.Path]) -> list[dict]:
    configurations = []
    for rom in roms:
        group = category(rom)
        preset = PRESETS.get(group, {"cycles": 50_000_000, "timeout": 60, "kind": "dmg"})
        if group == "cpu_instrs" and "individual" not in rom.parts:
            preset = {"cycles": 500_000_000, "timeout": 180, "kind": "dmg-cpu"}
        elif group == "cpu_instrs" and rom.name in {"10-bit ops.gb", "11-op a,(hl).gb"}:
            preset = {"cycles": 500_000_000, "timeout": 180, "kind": "dmg-cpu"}
        configurations.append({"rom": rom.relative_to(ROM_ROOT).as_posix(), **preset})
    return configurations


def load_configurations() -> list[dict]:
    config_path = ROOT / "rom-configurations.json"
    configurations = json.loads(config_path.read_text())
    configured_roms = [item["rom"] for item in configurations]
    if len(configured_roms) != len(set(configured_roms)):
        raise ValueError(f"duplicate ROM entries in {config_path.name}")
    discovered_roms = {path.relative_to(ROM_ROOT).as_posix() for path in discover()}
    missing = discovered_roms - set(configured_roms)
    extra = set(configured_roms) - discovered_roms
    if missing or extra:
        raise ValueError(
            f"{config_path.name} must have exactly one entry per ROM; "
            f"missing={sorted(missing)}, extra={sorted(extra)}. "
            "Regenerate it with --write-config."
        )
    return configurations


def run(binary: pathlib.Path, rom: pathlib.Path, config: dict, output: pathlib.Path) -> dict:
    if config["kind"].startswith("unsupported-"):
        output.write_text(f"Not run: unsupported hardware requirement ({config['kind']}).\n")
        return {
            "rom": str(rom.relative_to(ROM_ROOT)),
            "category": category(rom),
            "kind": config["kind"],
            "status": "unsupported",
            "seconds": 0.0,
            "output": str(output.relative_to(ROOT.parent)),
            "serial_tail": "",
        }
    command = [
        str(binary), str(rom), "--headless", str(config["cycles"]),
        "--pass", "Passed", "--fail", "Failed",
    ]
    started = time.monotonic()
    try:
        completed = subprocess.run(
            command, cwd=ROOT.parent, capture_output=True, text=True,
            timeout=config["timeout"],
        )
        status = {0: "pass", 1: "fail", 3: "timeout"}.get(
            completed.returncode, f"exit-{completed.returncode}"
        )
    except subprocess.TimeoutExpired as error:
        completed = error
        status = "process-timeout"
    elapsed = time.monotonic() - started
    stdout = getattr(completed, "stdout", "") or ""
    stderr = getattr(completed, "stderr", "") or ""
    output.write_text(stdout + ("\n[stderr]\n" + stderr if stderr else ""))
    return {
        "rom": str(rom.relative_to(ROM_ROOT)),
        "category": category(rom),
        "kind": config["kind"],
        "status": status,
        "seconds": round(elapsed, 2),
        "output": str(output.relative_to(ROOT.parent)),
        "serial_tail": stdout[-500:],
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=pathlib.Path)
    parser.add_argument("--rom", type=pathlib.Path)
    parser.add_argument("--write-config", action="store_true")
    parser.add_argument("--write-config-only", action="store_true")
    parser.add_argument("--jobs", type=int, default=1)
    args = parser.parse_args()
    RESULT_ROOT.mkdir(exist_ok=True)
    if args.write_config or args.write_config_only:
        configurations = make_configurations(discover())
        (ROOT / "rom-configurations.json").write_text(
            json.dumps(configurations, indent=2) + "\n"
        )
    if args.write_config_only:
        print(f"Wrote {len(configurations)} ROM configurations")
        return 0
    if args.binary is None:
        parser.error("--binary is required when running ROM tests")
    configurations = load_configurations()
    if args.rom:
        rom_path = args.rom.resolve()
        try:
            requested_rom = rom_path.relative_to(ROM_ROOT.resolve()).as_posix()
        except ValueError as error:
            parser.error(f"ROM must be inside {ROM_ROOT}")
        configurations = [item for item in configurations if item["rom"] == requested_rom]
        if not configurations:
            parser.error(f"ROM has no configuration: {requested_rom}")
    def run_item(item: dict) -> dict:
        rom = ROM_ROOT / item["rom"]
        safe = item["rom"].replace("/", "__").replace(" ", "_").removesuffix(".gb")
        return run(args.binary.resolve(), rom, item, RESULT_ROOT / f"{safe}.txt")

    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        results = list(pool.map(run_item, configurations))
    for result in results:
        print(f'{result["status"]:15} {result["rom"]}')
    (RESULT_ROOT / "results.json").write_text(json.dumps(results, indent=2) + "\n")
    summary = {}
    for result in results:
        status = result["status"]
        if status in {"timeout", "fail"} and result["kind"].startswith("unsupported-"):
            status = "unsupported"
        summary[status] = summary.get(status, 0) + 1
    print(json.dumps(summary, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
