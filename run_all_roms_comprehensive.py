#!/usr/bin/env python3
"""Run every ROM under test-roms/ with the project's ROM policy.

This sweep is wider than the configured suites: it runs every ``*.gb`` file
that is present, including the Mooneye acceptance ROMs that the configured
suite does not select. To keep the results comparable with
``run_all_tests.py`` it reuses that script's policy:

* the per-ROM cycle budget, timeout and completion check come from
  ``test-roms/rom-configurations.json`` and from the Mooneye test list,
* rendering ROMs that reach the cycle limit count as a pass (exit code 3),
* ROMs whose hardware requirements are not implemented are reported as
  ``unsupported`` instead of ``fail``.

Without that policy the sweep reported false failures: ROMs with unimplemented
hardware, rendering ROMs that run continuously by design, ROMs whose result is
only visible in external RAM and ROMs that need a larger cycle budget than the
flat default were all counted as failures or timeouts.
"""
import concurrent.futures
import json
import pathlib
import subprocess
import sys
import time

PROJECT_ROOT = pathlib.Path(__file__).resolve().parent
if str(PROJECT_ROOT) not in sys.path:
    sys.path.insert(0, str(PROJECT_ROOT))

import run_all_tests as project

BINARY = PROJECT_ROOT / "cmake-build-debug" / "gb_emulator"
ROM_ROOT = PROJECT_ROOT / "test-roms"
RESULTS_DIR = PROJECT_ROOT / "test-roms" / "comprehensive_results"

DEFAULT_CYCLES = 20_000_000
DEFAULT_TIMEOUT = 300


def discover_roms():
    return sorted(ROM_ROOT.rglob("*.gb"))


def build_policy():
    """The project's ROM policy, keyed by the ROM path relative to ``test-roms``."""
    policy: dict[str, dict] = {}
    for item in project.load_rom_configurations():
        for candidate in (project.GB_ROM_ROOT / item["rom"], project.ROM_SUITE_ROOT / item["rom"]):
            if candidate.is_file():
                key = candidate.relative_to(ROM_ROOT).as_posix()
                policy[key] = {
                    "kind": item["kind"],
                    "cycles": item["cycles"],
                    "timeout": item["timeout"],
                    "completion": item.get("completion"),
                    "run": item.get("run", True),
                    "reason": item.get("reason", ""),
                }
                break
    for rom, cycles in project.MOONEYE_TESTS.items():
        key = (project.MOONEYE_ROM_ROOT / rom).relative_to(ROM_ROOT).as_posix()
        policy.setdefault(
            key, {"kind": "mooneye", "cycles": cycles, "timeout": DEFAULT_TIMEOUT, "completion": None}
        )
    for rom, reason in project.MOONEYE_UNSUPPORTED.items():
        key = (project.MOONEYE_ROM_ROOT / rom).relative_to(ROM_ROOT).as_posix()
        policy.setdefault(
            key,
            {
                "kind": "unsupported",
                "unsupported": reason,
                "cycles": 0,
                "timeout": 0,
                "completion": None,
            },
        )
    return policy


def run_rom(rom_path, binary=None, policy=None):
    rom_path = pathlib.Path(rom_path)
    binary = pathlib.Path(binary) if binary is not None else BINARY
    rel_path = rom_path.relative_to(ROM_ROOT).as_posix()
    entry = (policy if policy is not None else build_policy()).get(rel_path, {})
    kind = entry.get("kind", "generic")
    is_mooneye = "mooneye" in rel_path.lower()

    if kind.startswith("unsupported-") or "unsupported" in entry:
        reason = entry.get("unsupported", f"unsupported hardware requirement ({kind})")
        return {
            "rom": rel_path,
            "status": "unsupported",
            "duration": 0.0,
            "stdout": "",
            "stderr": reason,
        }

    if entry.get("run") is False:
        # The ROM is supported but deliberately not part of the sweep (for
        # example because its runtime would dominate the sweep).
        return {
            "rom": rel_path,
            "status": "skipped",
            "duration": 0.0,
            "stdout": "",
            "stderr": entry.get("reason", "excluded by configuration"),
        }

    cycles = entry.get("cycles") or DEFAULT_CYCLES
    timeout = entry.get("timeout") or DEFAULT_TIMEOUT
    cmd = [str(binary), str(rom_path), "--headless", str(cycles)]
    completion = entry.get("completion")
    if completion and completion.get("type") in ("memory_contains_ascii", "memory_byte_equals") \
            and "dump" in completion:
        cmd.extend(["--dump-memory", completion["dump"]])
    if kind != "rendering" and not is_mooneye:
        cmd.extend(["--pass", "Passed", "--fail", "Failed"])
    if is_mooneye:
        cmd.append("--mooneye")

    start = time.time()
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        elapsed = time.time() - start
        status = project._exit_status(proc.returncode)
        # Rendering ROMs run continuously: reaching the cycle limit (exit 3)
        # means they ran for the full budget without crashing, which is a pass.
        if kind == "rendering" and proc.returncode == 3:
            status = "pass"
        stdout = proc.stdout
    except subprocess.TimeoutExpired:
        elapsed = time.time() - start
        status = "process-timeout"
        stdout = ""
    if project._completion_passes(entry, stdout, status):
        status = "pass"
    # A "known-failing" ROM tests hardware that the emulator implements only
    # partially: the ROM is executed, but a failure is reported as a known
    # failure of that incomplete feature instead of a regression.
    if kind.startswith("known-failing-") and status != "pass":
        status = "known-failing"
    return {
        "rom": rel_path,
        "status": status,
        "duration": round(elapsed, 2),
        "stdout": stdout,
        "stderr": proc.stderr if status != "process-timeout" else "Subprocess timed out",
    }


def main():
    binary = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else BINARY
    RESULTS_DIR.mkdir(exist_ok=True)
    roms = discover_roms()
    policy = build_policy()
    print(f"Found {len(roms)} ROMs. Starting execution...")

    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as executor:
        future_to_rom = {
            executor.submit(run_rom, rom, binary, policy): rom for rom in roms
        }
        for future in concurrent.futures.as_completed(future_to_rom):
            res = future.result()
            results.append(res)
            print(f"{res['status']:10} {res['rom']}")

    with open(RESULTS_DIR / "comprehensive_results.json", "w") as f:
        json.dump(results, f, indent=2)

    summary: dict[str, int] = {}
    for res in results:
        status = res["status"]
        summary[status] = summary.get(status, 0) + 1

    print("\nSummary:")
    for status, count in summary.items():
        print(f"{status:15}: {count}")


if __name__ == "__main__":
    main()
