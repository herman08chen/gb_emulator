#!/usr/bin/env python3
"""Run every test of the project and report the results in one place.

    python3 run_tests.py                 # build, then run everything
    python3 run_tests.py --no-build      # use the existing build
    python3 run_tests.py -v              # also list every passing test
    python3 run_tests.py --only rom --filter cgb-   # a subset

Stages
------
1. Build      ``cmake --build <build-dir>`` (skipped with ``--no-build``).
2. Unit       every CTest test (the C++ ``gb_*_tests`` binaries and the
              ``imgcompare`` self-test), read from CTest's JUnit report.
3. Python     the ``unittest`` modules in ``tests/`` that CTest does not run.
4. ROM        every ROM suite of ``tools/ppu_test_suite.py``, on both the DMG
              and the CGB: dmg-acid2 and cgb-acid2, Mealybug Tearoom (PPU,
              HDMA, MBC3 RTC), Mooneye (acceptance, misc, emulator-only MBC,
              manual-only and madness image tests) and Blargg (combined ROMs
              and every single, sound included). The suite's own expectation
              tables are used, so this program and the suite can never
              disagree about what a result means.

Interpretation
--------------
Every result lands in exactly one category:

  PASS      the test ran and its pass criterion was met (exact image match,
            Mooneye pass signature, Blargg "Passed", exit status 0).
  FAIL      the test ran and did not pass, and nothing says it should not.
  EXPECTED  the test did not pass, and real hardware of the emulated model
            does not pass it either (Mooneye's "Verified results" header says
            "fail: <model>"), or it targets another console model or CGB
            revision. Matching the hardware's failure is correct behaviour.
  KNOWN     the test should pass but does not because of a documented
            emulator limitation (e.g. the boot ROM is not emulated, so the
            exact post-boot DIV phase is unknown). The reason is printed.
  NO-REF    there is no hardware reference to compare with (a placeholder
            image, no capture for this model, or a capture of another model
            that real hardware of the emulated model is known not to match;
            matching such a capture is a FAIL).
  XPASS     listed as a known limitation or not applicable, but it passed
            (and no hardware data says it must fail). Not a failure, but the
            expectation tables should be updated.

  MISSING   the ROM or reference is not present, so the test did not run.
            Counted as a failure: run tools/fetch_test_assets.sh.

For Mooneye ROMs (and the Mealybug ROMs that use the same header) the
hardware results in each ROM's source header decide: if real hardware of the
emulated model fails the test, an emulator that *passes* it does not match
the hardware and the result is a FAIL.

The exit status is 0 only when there is no FAIL and no MISSING result.
A machine-readable report is written to test-results/all/report.json.

"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import pathlib
import shutil
import subprocess
import sys
import textwrap
import threading
import time
import xml.etree.ElementTree as ElementTree

ROOT = pathlib.Path(__file__).resolve().parent
REPORT_DIR = ROOT / "test-results" / "all"
BUILD_CANDIDATES = ("cmake-build-release", "build", "cmake-build-debug")
PYTHON_TEST_MODULES = ("tests.test_audit_counts",)

# --------------------------------------------------------------------------
# Presentation
# --------------------------------------------------------------------------
CATEGORIES = ("PASS", "FAIL", "MISSING", "EXPECTED", "KNOWN", "NO-REF", "XPASS")
FAILING = {"FAIL", "MISSING"}


class Style:
    def __init__(self, enabled: bool) -> None:
        self.enabled = enabled

    def _wrap(self, code: str, text: str) -> str:
        return f"\033[{code}m{text}\033[0m" if self.enabled else text

    def bold(self, text: str) -> str:
        return self._wrap("1", text)

    def dim(self, text: str) -> str:
        return self._wrap("2", text)

    def category(self, category: str, text: str | None = None) -> str:
        code = {"PASS": "32", "FAIL": "1;31", "MISSING": "1;31", "EXPECTED": "33",
                "KNOWN": "34", "NO-REF": "36", "XPASS": "1;35"}.get(category, "0")
        return self._wrap(code, text if text is not None else category)


def terminal_width() -> int:
    return max(80, min(shutil.get_terminal_size((100, 24)).columns, 140))


class Printer:
    def __init__(self, style: Style, verbose: bool) -> None:
        self.s = style
        self.verbose = verbose
        self.width = terminal_width()
        self.progress_active = False
        self.lock = threading.Lock()

    def heading(self, title: str) -> None:
        self.clear_progress()
        line = "─" * self.width
        print(f"\n{self.s.bold(line)}\n{self.s.bold(' ' + title)}\n{self.s.bold(line)}")

    def subheading(self, title: str, counts: dict[str, int]) -> None:
        summary = "  ".join(self.s.category(c, f"{c.lower()} {n}") for c, n in counts.items() if n)
        print(f"\n {self.s.bold(title)}  {summary}")

    def row(self, category: str, name: str, detail: str = "") -> None:
        tag = self.s.category(category, f"{category:<8}")
        name_width = min(58, self.width - 30)
        shown_detail = self.s.dim(detail) if category == "PASS" else detail
        if not detail:
            print(f"   {tag} {name}")
        elif len(name) > name_width:
            # Long names are never truncated; the detail goes underneath.
            print(f"   {tag} {name}")
            print(f"{'':12}{shown_detail}")
        else:
            print(f"   {tag} {name:<{name_width}} {shown_detail}")

    def note(self, text: str, indent: int = 12) -> None:
        for line in textwrap.wrap(text, self.width - indent) or [""]:
            print(" " * indent + self.s.dim(line))

    def progress(self, label: str, done: int, total: int) -> None:
        if not sys.stdout.isatty():
            return
        with self.lock:
            bar_width = 30
            filled = int(bar_width * done / max(total, 1))
            bar = "█" * filled + "░" * (bar_width - filled)
            sys.stdout.write(f"\r   {label} [{bar}] {done}/{total}  ")
            sys.stdout.flush()
            self.progress_active = True

    def clear_progress(self) -> None:
        if self.progress_active:
            sys.stdout.write("\r" + " " * (self.width - 1) + "\r")
            sys.stdout.flush()
            self.progress_active = False


# --------------------------------------------------------------------------
# Result model
# --------------------------------------------------------------------------
def result(stage: str, group: str, name: str, category: str, detail: str = "",
           note: str = "", seconds: float | None = None, artifacts: str | None = None) -> dict:
    return {"stage": stage, "group": group, "name": name, "category": category,
            "detail": detail, "note": note, "seconds": seconds, "artifacts": artifacts}


# --------------------------------------------------------------------------
# Stage 1: build
# --------------------------------------------------------------------------
def find_build_dir(explicit: pathlib.Path | None) -> pathlib.Path | None:
    if explicit is not None:
        path = explicit if explicit.is_absolute() else ROOT / explicit
        return path if (path / "CMakeCache.txt").is_file() else None
    for name in BUILD_CANDIDATES:
        if (ROOT / name / "CMakeCache.txt").is_file():
            return ROOT / name
    return None


def run_build(build_dir: pathlib.Path, jobs: int) -> dict:
    started = time.monotonic()
    proc = subprocess.run(["cmake", "--build", str(build_dir), "-j", str(jobs)],
                          cwd=ROOT, capture_output=True, text=True)
    seconds = round(time.monotonic() - started, 1)
    if proc.returncode == 0:
        return result("build", "build", f"cmake --build {build_dir.name}", "PASS",
                      f"{seconds}s", seconds=seconds)
    errors = [line for line in (proc.stdout + proc.stderr).splitlines() if "error" in line.lower()]
    return result("build", "build", f"cmake --build {build_dir.name}", "FAIL",
                  f"exit {proc.returncode}", note="\n".join(errors[-15:]) or proc.stderr[-2000:],
                  seconds=seconds)


# --------------------------------------------------------------------------
# Stage 2: CTest
# --------------------------------------------------------------------------
def run_ctest(build_dir: pathlib.Path, jobs: int) -> list[dict]:
    REPORT_DIR.mkdir(parents=True, exist_ok=True)
    junit = REPORT_DIR / "ctest-junit.xml"
    junit.unlink(missing_ok=True)
    proc = subprocess.run(["ctest", "--test-dir", str(build_dir), "--output-junit", str(junit),
                           "-j", str(jobs), "--timeout", "600"],
                          cwd=ROOT, capture_output=True, text=True)
    if not junit.is_file():
        return [result("unit", "ctest", "ctest", "FAIL", f"ctest exit {proc.returncode}",
                       note=(proc.stdout + proc.stderr)[-2000:])]
    results = []
    for case in ElementTree.parse(junit).getroot().iter("testcase"):
        name = case.get("name", "?")
        status = case.get("status", "run")
        seconds = float(case.get("time", "0") or 0)
        output = (case.findtext("system-out") or "").strip()
        failure = case.find("failure")
        if status == "run" and failure is None:
            results.append(result("unit", "ctest", name, "PASS", f"{seconds:.2f}s", seconds=seconds))
        elif status in ("disabled", "notrun"):
            results.append(result("unit", "ctest", name, "MISSING", status, note=output[-1500:]))
        else:
            message = failure.get("message", "") if failure is not None else status
            results.append(result("unit", "ctest", name, "FAIL", message or "failed",
                                  note=output[-1500:], seconds=seconds))
    return results


# --------------------------------------------------------------------------
# Stage 3: Python unittest modules
# --------------------------------------------------------------------------
# Runs in a subprocess (isolation from this process) and prints one JSON
# record per test.
UNITTEST_DRIVER = r"""
import json, sys, unittest
sys.path.insert(0, sys.argv[1])
records = []
class Collector(unittest.TestResult):
    def addSuccess(self, test): records.append((test.id(), "pass", ""))
    def addFailure(self, test, err): records.append((test.id(), "fail", self._exc_info_to_string(err, test)))
    def addError(self, test, err): records.append((test.id(), "error", self._exc_info_to_string(err, test)))
    def addSkip(self, test, reason): records.append((test.id(), "skip", reason))
    def addExpectedFailure(self, test, err): records.append((test.id(), "xfail", ""))
    def addUnexpectedSuccess(self, test): records.append((test.id(), "xpass", ""))
suite = unittest.defaultTestLoader.loadTestsFromNames(sys.argv[2:])
suite.run(Collector())
print(json.dumps(records))
"""


def run_python_tests() -> list[dict]:
    proc = subprocess.run([sys.executable, "-c", UNITTEST_DRIVER, str(ROOT), *PYTHON_TEST_MODULES],
                          cwd=ROOT, capture_output=True, text=True, timeout=600)
    try:
        records = json.loads(proc.stdout.strip().splitlines()[-1])
    except (IndexError, json.JSONDecodeError):
        return [result("python", "unittest", ", ".join(PYTHON_TEST_MODULES), "FAIL",
                       "could not load the test modules", note=proc.stderr[-2000:])]
    category = {"pass": "PASS", "fail": "FAIL", "error": "FAIL", "skip": "EXPECTED",
                "xfail": "EXPECTED", "xpass": "XPASS"}
    out = []
    for test_id, status, detail in records:
        name = test_id.removeprefix("tests.")
        lines = [line for line in detail.strip().splitlines() if line.strip()]
        # The exception line ("AssertionError: ...") says what went wrong.
        error_line = next((line for line in reversed(lines)
                           if line.split(":", 1)[0].strip().endswith(("Error", "Exception"))), lines[-1] if lines else "")
        if status == "skip":
            # A test that skips itself because its ROM is absent did not run.
            cat = "MISSING" if "not found" in detail.lower() else "EXPECTED"
            out.append(result("python", "unittest", name, cat, f"skipped by the test: {detail}"))
            continue
        out.append(result("python", "unittest", name, category[status],
                          error_line[:110] if status != "pass" else "",
                          note=detail[-1500:] if status in ("fail", "error") else ""))
    return out


# --------------------------------------------------------------------------
# Stage 4: ROM suites (tools/ppu_test_suite.py)
# --------------------------------------------------------------------------
GROUP_TITLES = {
    "acid2": "DMG · dmg-acid2",
    "mealybug": "DMG · Mealybug Tearoom",
    "mooneye-image": "DMG · Mooneye sprite_priority (image)",
    "mooneye-ppu": "DMG · Mooneye PPU / OAM DMA",
    "mooneye-regression": "DMG · Mooneye acceptance (other)",
    "mooneye-misc": "DMG · Mooneye misc (CGB/AGB tests on a DMG)",
    "mooneye-mbc": "DMG · Mooneye emulator-only (MBC)",
    "mealybug-extra": "DMG · Mealybug HDMA / MBC3 RTC",
    "blargg": "DMG · Blargg",
    "blargg-singles": "DMG · Blargg singles",
    "cgb-acid2": "CGB · acid2",
    "cgb-mealybug": "CGB · Mealybug Tearoom (CPU CGB D refs)",
    "cgb-mooneye-image": "CGB · Mooneye image tests (DMG shades)",
    "cgb-mooneye": "CGB · Mooneye CGB-specific",
    "cgb-mooneye-acceptance": "CGB · Mooneye acceptance on CGB",
    "cgb-mooneye-mbc": "CGB · Mooneye emulator-only (MBC)",
    "cgb-mealybug-extra": "CGB · Mealybug HDMA / MBC3 RTC",
    "cgb-blargg": "CGB · Blargg on CGB",
    "cgb-blargg-singles": "CGB · Blargg singles on CGB",
}


MOONEYE_SOURCES = ROOT / "test-roms" / "external" / "mooneye-test-suite"


def _model_token_matches(token: str, model: str) -> bool:
    """Whether a model name from a Mooneye header covers the emulated model:
    an ABC-revision DMG ("DMG", "DMG ABC", not "DMG 0") or a revision-D CGB
    ("CGB", "CGB ABCDE", not "CGB 0")."""
    words = token.strip().upper().split()
    if not words or words[0] != model.upper():
        return False
    if len(words) == 1:
        return True
    revisions = words[1]
    return ("B" in revisions) if model == "dmg" else ("D" in revisions)


def mooneye_hardware_result(rom_name: str, model: str,
                            source: pathlib.Path | None = None) -> tuple[str | None, str]:
    """'pass' / 'fail' as recorded for real hardware of `model` in the ROM's
    source header ("; Verified results: pass: ... fail: ..."), or None.
    `source` overrides the Mooneye source path derived from `rom_name`."""
    if source is None:
        source = MOONEYE_SOURCES / rom_name.replace(".gb", ".s")
    try:
        lines = source.read_text(errors="replace").splitlines()
    except OSError:
        return None, ""
    found: dict[str, list[str]] = {}
    for i, line in enumerate(lines):
        if "Verified results" not in line:
            continue
        for follow in lines[i + 1:i + 4]:
            text = follow.lstrip("; ").strip()
            for key in ("pass", "fail"):
                if text.lower().startswith(key + ":"):
                    found[key] = [t for t in text.split(":", 1)[1].split(",") if t.strip() not in ("", "-")]
        break
    for key in ("pass", "fail"):
        if any(_model_token_matches(t, model) for t in found.get(key, [])):
            return key, f"{key}: {', '.join(t.strip() for t in found[key])}"
    return None, ""


def known_category(reason: str) -> str:
    """KNOWN for emulator limitations, EXPECTED for 'not applicable'."""
    limitation_markers = ("not emulated", "pre-existing")
    return "KNOWN" if any(m in reason for m in limitation_markers) else "EXPECTED"


def interpret_rom(r: dict) -> dict:
    """Maps a ppu_test_suite result onto the categories above."""
    name = r["name"].split(":", 1)[1]
    group = r["group"]
    status = r["status"]
    known = r.get("known_unsupported")
    artifacts = os.path.relpath(r["artifacts"], ROOT) if r.get("artifacts") else None
    seconds = r.get("seconds")

    # Describe what was measured.
    if r["kind"] == "image":
        if r.get("mismatching_pixels") is not None:
            detail = ("identical" if r["mismatching_pixels"] == 0 else
                      f"{r['mismatching_pixels']} px differ ({r['match_percentage']}% match)")
            if r.get("alternate_mismatching_pixels") is not None and r["mismatching_pixels"]:
                detail += f"; vs {r.get('alternate_label', 'alt')} ref: {r['alternate_mismatching_pixels']} px"
        else:
            detail = r.get("detail", status)
        if r.get("reference_label") and r["reference_label"] != "CPU CGB D":
            detail += f" [ref: {r['reference_label']}]"
    elif r["kind"] == "mooneye":
        detail = {"pass": "pass signature", "fail": "fail signature",
                  "timeout": "no LD B,B breakpoint (timeout)"}.get(status, r.get("detail", status))
        if r.get("mismatching_results") is not None and status == "fail":
            detail = r.get("detail") or f"results {r['mismatching_results']} differ from hardware"
    else:
        tail = (r.get("serial") or "").strip().splitlines()
        detail = {"pass": "Passed", "fail": "Failed", "timeout": "no result (timeout)"}.get(status, status)
        if status != "pass" and tail:
            detail += f" — {tail[-1][:60]}"

    if status == "missing":
        return result("rom", group, name, "MISSING", r.get("detail", "ROM not found"),
                      note="run tools/fetch_test_assets.sh")

    # Mooneye: real-hardware results recorded in the ROM's source decide.
    if r["kind"] == "mooneye" and status != "error":
        model = r.get("model", "dmg")
        label = "CGB" if model == "cgb" else "DMG"
        source = pathlib.Path(r["source"]) if r.get("source") else None
        hardware, header = mooneye_hardware_result(name, model, source)
        if hardware == "fail":
            if status == "pass":
                return result("rom", group, name, "FAIL", detail,
                              note=f"real {label} hardware fails this test ({header}); the emulator "
                                   f"passes it, so it does not match the hardware", seconds=seconds)
            return result("rom", group, name, "EXPECTED", detail,
                          note=f"real {label} hardware fails it too ({header})", seconds=seconds)
        if hardware == "pass":
            if status == "pass":
                return result("rom", group, name, "PASS", detail, seconds=seconds)
            if known:
                return result("rom", group, name, known_category(known), detail,
                              note=f"real {label} hardware passes it ({header}); {known}", seconds=seconds)
            return result("rom", group, name, "FAIL", detail,
                          note=f"real {label} hardware passes it ({header})", seconds=seconds)
    if status == "error":
        return result("rom", group, name, "FAIL", r.get("detail", "runner error"), artifacts=artifacts)
    if r.get("hardware_differs"):
        # The only capture is of another model that real hardware of the
        # emulated model is recorded not to match.
        if status == "pass":
            return result("rom", group, name, "FAIL", detail,
                          note=f"matches the reference, but {r['hardware_differs']}", artifacts=artifacts)
        if status == "fail":
            return result("rom", group, name, "NO-REF", detail, note=r["hardware_differs"],
                          artifacts=artifacts)
    if status == "noref":
        return result("rom", group, name, "NO-REF", r.get("detail", "no reference"),
                      note=r.get("no_reference", ""), artifacts=artifacts)
    if known and known.startswith("no CGB hardware reference"):
        return result("rom", group, name, "NO-REF", "no hardware capture to compare with",
                      note=known, artifacts=artifacts)
    if status == "pass":
        if known:
            return result("rom", group, name, "XPASS", detail,
                          note=f"listed as not applicable ({known}) but passed", seconds=seconds,
                          artifacts=artifacts)
        return result("rom", group, name, "PASS", detail, seconds=seconds, artifacts=artifacts)
    if known:
        return result("rom", group, name, known_category(known), detail, note=known, seconds=seconds,
                      artifacts=artifacts)
    note = f"artifacts: {artifacts}" if artifacts and r["kind"] == "image" else ""
    if r["kind"] == "serial" and r.get("serial"):
        note = "ROM output: " + " ".join(r["serial"].split())[-300:]
    return result("rom", group, name, "FAIL", detail, note=note, seconds=seconds, artifacts=artifacts)


def run_rom_suites(build_dir: pathlib.Path | None, jobs: int, name_filter: str | None,
                   printer: Printer) -> tuple[list[dict], str | None]:
    sys.path.insert(0, str(ROOT / "tools"))
    import ppu_test_suite as suite  # noqa: E402  (also imports tools/imgcompare.py)

    runner = None
    if build_dir is not None and (build_dir / "gb_test_runner").is_file():
        runner = build_dir / "gb_test_runner"
    else:
        runner = suite.find_runner(None)
    if runner is None:
        return [result("rom", "setup", "gb_test_runner", "MISSING", "runner binary not built")], None

    tests = suite.build_tests(None)
    if name_filter:
        tests = [t for t in tests if name_filter in t["name"]]
    out_dir = ROOT / "test-results" / "ppu"
    out_dir.mkdir(parents=True, exist_ok=True)
    done = 0
    lock = threading.Lock()

    def run_one(test: dict) -> dict:
        nonlocal done
        raw = suite.run_test(test, runner, out_dir)
        with lock:
            done += 1
            printer.progress("ROM tests", done, len(tests))
        return raw

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        raw_results = list(pool.map(run_one, tests))
    printer.clear_progress()
    (out_dir / "summary.json").write_text(json.dumps({"runner": str(runner), "results": raw_results}, indent=2) + "\n")
    order = list(GROUP_TITLES)
    raw_results.sort(key=lambda r: (order.index(r["group"]) if r["group"] in order else 99))
    return [interpret_rom(r) for r in raw_results], str(runner)


# --------------------------------------------------------------------------
# Reporting
# --------------------------------------------------------------------------
def counts_of(results: list[dict]) -> dict[str, int]:
    counts = {c: 0 for c in CATEGORIES}
    for r in results:
        counts[r["category"]] += 1
    return counts


def print_group(printer: Printer, title: str, results: list[dict]) -> None:
    counts = counts_of(results)
    printer.subheading(f"{title} ({len(results)})", counts)
    shown = [r for r in results if printer.verbose or r["category"] != "PASS"]
    if not shown:
        print("   " + printer.s.category("PASS", "all passed"))
        return
    # Most important first: failures, then the rest.
    rank = {"FAIL": 0, "MISSING": 1, "XPASS": 2, "KNOWN": 3, "EXPECTED": 4, "NO-REF": 5, "PASS": 6}
    for r in sorted(shown, key=lambda r: rank[r["category"]]):
        printer.row(r["category"], r["name"], r["detail"])
        if r["note"] and r["category"] != "PASS":
            if r["category"] in FAILING and "\n" in r["note"]:
                for line in r["note"].strip().splitlines()[-8:]:
                    print(" " * 12 + printer.s.dim(line[: printer.width - 14]))
            else:
                printer.note(r["note"])


def print_summary(printer: Printer, sections: list[tuple[str, list[dict]]], elapsed: float) -> bool:
    s = printer.s
    printer.heading("Summary")
    columns = ("PASS", "FAIL", "MISSING", "EXPECTED", "KNOWN", "NO-REF", "XPASS")
    label_width = max(len(title) for title, _ in sections) + 2
    header = f" {'':<{label_width}}" + "".join(f"{c:>9}" for c in columns) + f"{'total':>8}"
    print(s.bold(header))
    totals = {c: 0 for c in CATEGORIES}
    for title, results in sections:
        counts = counts_of(results)
        for c in CATEGORIES:
            totals[c] += counts[c]
        cells = "".join(s.category(c, f"{counts[c]:>9}") if counts[c] else s.dim(f"{0:>9}")
                        for c in columns)
        marker = s.category("FAIL", "✗") if any(counts[c] for c in FAILING) else s.category("PASS", "✓")
        print(f"{marker}{title:<{label_width}}{cells}{len(results):>8}")
    print(s.dim(" " + "─" * (len(header) - 1)))
    cells = "".join(s.category(c, f"{totals[c]:>9}") if totals[c] else s.dim(f"{0:>9}") for c in columns)
    total = sum(totals.values())
    print(s.bold(f" {'all':<{label_width}}") + cells + s.bold(f"{total:>8}"))

    failing = totals["FAIL"] + totals["MISSING"]
    print()
    if failing == 0:
        print(s.category("PASS", f" ✓ ALL GREEN — {totals['PASS']} passed"), end="")
    else:
        print(s.category("FAIL", f" ✗ {failing} FAILING"), end="")
        print(f" — {totals['PASS']} passed", end="")
    extras = []
    if totals["EXPECTED"]:
        extras.append(f"{totals['EXPECTED']} expected (real hardware fails them too / other model)")
    if totals["KNOWN"]:
        extras.append(f"{totals['KNOWN']} known limitations")
    if totals["NO-REF"]:
        extras.append(f"{totals['NO-REF']} without hardware reference")
    if totals["XPASS"]:
        extras.append(s.category("XPASS", f"{totals['XPASS']} unexpected passes (update expectations)"))
    print((", " + ", ".join(extras)) if extras else "", end="")
    print(s.dim(f"   [{elapsed:.0f}s]"))
    return failing == 0


# --------------------------------------------------------------------------
# Main
# --------------------------------------------------------------------------
def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Run all tests and report the results.",
                                     formatter_class=argparse.RawDescriptionHelpFormatter,
                                     epilog=__doc__.split("Interpretation", 1)[1])
    parser.add_argument("--build-dir", type=pathlib.Path,
                        help=f"CMake build directory (default: first of {', '.join(BUILD_CANDIDATES)})")
    parser.add_argument("--no-build", action="store_true", help="do not rebuild before testing")
    parser.add_argument("--only", action="append", choices=("unit", "python", "rom"),
                        help="run only these stages (repeatable)")
    parser.add_argument("--filter", help="ROM stage: only tests whose name contains TEXT")
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4)
    parser.add_argument("-v", "--verbose", action="store_true", help="list passing tests too")
    parser.add_argument("--no-color", action="store_true")
    args = parser.parse_args(argv)

    color = sys.stdout.isatty() and not args.no_color and "NO_COLOR" not in os.environ
    printer = Printer(Style(color), args.verbose)
    stages = set(args.only) if args.only else {"unit", "python", "rom"}
    started = time.monotonic()
    sections: list[tuple[str, list[dict]]] = []

    build_dir = find_build_dir(args.build_dir)
    printer.heading("Game Boy emulator — full test run")
    print(f" project    {ROOT}")
    print(f" build dir  {build_dir if build_dir else printer.s.category('FAIL', 'not found (configure CMake first)')}")
    print(f" stages     {', '.join(s for s in ('build', 'unit', 'python', 'rom') if s in stages or (s == 'build' and not args.no_build))}")

    if build_dir is not None and not args.no_build and ("unit" in stages or "rom" in stages):
        printer.heading("1 · Build")
        build = run_build(build_dir, args.jobs)
        sections.append(("Build", [build]))
        print_group(printer, "cmake --build", [build])
        if build["category"] == "FAIL":
            print_summary(printer, sections, time.monotonic() - started)
            return 1

    if "unit" in stages:
        printer.heading("2 · C++ unit tests (CTest)")
        unit = run_ctest(build_dir, args.jobs) if build_dir else [
            result("unit", "ctest", "ctest", "MISSING", "no build directory")]
        sections.append(("C++ unit tests (CTest)", unit))
        print_group(printer, "CTest", unit)

    if "python" in stages:
        printer.heading("3 · Python self-tests")
        python = run_python_tests()
        sections.append(("Python self-tests", python))
        print_group(printer, "unittest", python)

    runner = None
    if "rom" in stages:
        printer.heading("4 · ROM test suites (exact framebuffer / signature / serial checks)")
        if sys.stdout.isatty():
            print()
        roms, runner = run_rom_suites(build_dir, args.jobs, args.filter, printer)
        groups: dict[str, list[dict]] = {}
        for r in roms:
            groups.setdefault(r["group"], []).append(r)
        for group, results in groups.items():
            title = GROUP_TITLES.get(group, group)
            print_group(printer, title, results)
            sections.append((title, results))
        print(printer.s.dim("\n   Per-test artifacts (actual/expected/diff/overlay PNGs, compare.json, run.json): "
                            "test-results/ppu/<test>/"))

    ok = print_summary(printer, sections, time.monotonic() - started)
    REPORT_DIR.mkdir(parents=True, exist_ok=True)
    report = {
        "ok": ok,
        "build_dir": str(build_dir) if build_dir else None,
        "rom_runner": runner,
        "seconds": round(time.monotonic() - started, 1),
        "totals": counts_of([r for _, rs in sections for r in rs]),
        "sections": [{"title": t, "counts": counts_of(rs), "results": rs} for t, rs in sections],
    }
    (REPORT_DIR / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(printer.s.dim(f" report: {os.path.relpath(REPORT_DIR / 'report.json', ROOT)}"))
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\ninterrupted", file=sys.stderr)
        sys.exit(130)
