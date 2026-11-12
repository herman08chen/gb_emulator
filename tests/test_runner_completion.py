import io
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

PROJECT_ROOT = pathlib.Path(__file__).resolve().parents[1]
if str(PROJECT_ROOT) not in sys.path:
    sys.path.insert(0, str(PROJECT_ROOT))

import run_all_roms_comprehensive as comprehensive
import run_all_tests as runner


class CompletionValidationTests(unittest.TestCase):
    def config(self):
        return {
            "rom": "halt_bug.gb",
            "cycles": 100000000,
            "timeout": 60,
            "kind": "timing",
            "completion": {
                "type": "memory_contains_ascii",
                "dump": "0xA000:256",
                "expected": (
                    "IE IF IF DE\n"
                    "01 10 F1 0C04 \n"
                    "01 00 E1 0C04 \n"
                    "01 01 E1 0411 \n"
                    "11 00 E1 0C04 \n"
                    "11 10 F1 0411 \n"
                    "11 11 F1 0411 \n"
                    "E1 00 E1 0C04 \n"
                    "E1 E0 E1 0C04 \n"
                    "E1 E1 E1 0411 \n"
                    "\n"
                    "Passed\n"
                ),
            },
        }

    def make_dump(self, payload: bytes) -> str:
        data = bytearray(256)
        data[: len(payload)] = payload[:256]
        hexlines = []
        for i in range(0, 256, 16):
            hexlines.append("".join(f"{b:02X}" for b in data[i : i + 16]))
        return "GB_MEMORY_DUMP A000 0100\n" + "\n".join(hexlines) + "\nGB_MEMORY_DUMP_END\n"

    def test_successful_completion(self):
        cfg = self.config()
        stdout = self.make_dump(cfg["completion"]["expected"].encode("ascii"))
        self.assertTrue(runner._completion_passes(cfg, stdout, "timeout"))

    def test_missing_terminator(self):
        cfg = self.config()
        expected = cfg["completion"]["expected"].replace("\nPassed\n", "\n")
        stdout = self.make_dump(expected.encode("ascii"))
        self.assertFalse(runner._completion_passes(cfg, stdout, "timeout"))

    def test_incomplete_rows(self):
        cfg = self.config()
        expected = cfg["completion"]["expected"].replace("E1 E1 E1 0411 \n", "")
        stdout = self.make_dump(expected.encode("ascii"))
        self.assertFalse(runner._completion_passes(cfg, stdout, "timeout"))

    def test_incorrect_data(self):
        cfg = self.config()
        expected = cfg["completion"]["expected"].replace("01 01 E1 0411 \n", "01 01 E1 0C04 \n")
        stdout = self.make_dump(expected.encode("ascii"))
        self.assertFalse(runner._completion_passes(cfg, stdout, "timeout"))

    def test_fail_status_not_overridden(self):
        cfg = self.config()
        stdout = self.make_dump(cfg["completion"]["expected"].encode("ascii"))
        self.assertFalse(runner._completion_passes(cfg, stdout, "fail"))

    def test_no_dump(self):
        cfg = self.config()
        self.assertFalse(runner._completion_passes(cfg, "no dump here", "timeout"))

    def test_process_timeout_status_not_promoted(self):
        # _completion_passes only accepts status=="timeout" (emulator cycle-limit), not process-timeout.
        cfg = self.config()
        stdout = self.make_dump(cfg["completion"]["expected"].encode("ascii"))
        self.assertFalse(runner._completion_passes(cfg, stdout, "process-timeout"))


class ByteCompletionValidationTests(unittest.TestCase):
    """The ``memory_byte_equals`` completion check of the Blargg-style ROMs.

    Those ROMs write their exit code to $A000 followed by the "DE B0 61"
    signature at $A001, so the check compares the whole four byte header.
    """

    def config(self):
        return {
            "rom": "oam_bug/rom_singles/2-causes.gb",
            "cycles": 20000000,
            "timeout": 60,
            "kind": "timing",
            "completion": {
                "type": "memory_byte_equals",
                "dump": "0xA000:4",
                "expected": "00DEB061",
            },
        }

    def make_dump(self, payload: bytes) -> str:
        data = bytearray(4)
        data[: len(payload)] = payload
        return (
            "GB_MEMORY_DUMP A000 0004\n"
            + "".join(f"{value:02X}\n" for value in data)
            + "GB_MEMORY_DUMP_END\n"
        )

    def test_matching_header_passes(self):
        cfg = self.config()
        stdout = self.make_dump(bytes.fromhex(cfg["completion"]["expected"]))
        self.assertTrue(runner._completion_passes(cfg, stdout, "timeout"))

    def test_failing_result_byte_does_not_pass(self):
        cfg = self.config()
        stdout = self.make_dump(bytes.fromhex("02DEB061"))
        self.assertFalse(runner._completion_passes(cfg, stdout, "timeout"))

    def test_missing_signature_does_not_pass(self):
        cfg = self.config()
        stdout = self.make_dump(bytes.fromhex("00000000"))
        self.assertFalse(runner._completion_passes(cfg, stdout, "timeout"))

    def test_unknown_completion_type_does_not_pass(self):
        cfg = self.config()
        cfg["completion"]["type"] = "memory_contains_ascii"
        stdout = self.make_dump(bytes.fromhex(cfg["completion"]["expected"]))
        self.assertFalse(runner._completion_passes(cfg, stdout, "timeout"))

    def test_invalid_expected_hex_does_not_pass(self):
        cfg = self.config()
        cfg["completion"]["expected"] = "not hex"
        stdout = self.make_dump(bytes.fromhex("00DEB061"))
        self.assertFalse(runner._completion_passes(cfg, stdout, "timeout"))


class SkippedRomTests(unittest.TestCase):
    """A ROM can be excluded from the routine suites with a documented reason."""

    def test_excluded_rom_is_not_executed(self):
        config = {
            "rom": "oam_bug/rom_singles/7-timing_effect.gb",
            "cycles": 8000000000,
            "timeout": 1800,
            "kind": "timing",
            "run": False,
            "reason": "too slow for the routine suite",
        }
        output = runner.GB_RESULT_ROOT / "_tmp_skipped_rom.txt"
        runner.GB_RESULT_ROOT.mkdir(exist_ok=True)

        def fail_if_run(*args, **kwargs):
            raise AssertionError("an excluded ROM was executed")

        with mock.patch.object(runner.subprocess, "run", fail_if_run):
            result = runner.run_gb_rom(
                pathlib.Path("/bin/true"),
                PROJECT_ROOT / "test-roms/gb-test-roms/oam_bug/rom_singles/7-timing_effect.gb",
                config,
                output,
            )
        self.assertEqual(result["status"], "skipped")
        self.assertIn("too slow for the routine suite", output.read_text())
        output.unlink(missing_ok=True)

    def test_excluded_rom_is_counted_as_skipped(self):
        self.assertEqual(runner._bucket("skipped"), "skipped")
        self.assertEqual(runner._bucket("unsupported"), "skipped")
        self.assertEqual(runner._bucket("known-failing"), "known-failing")
        self.assertEqual(runner._bucket("fail"), "failed")
        self.assertEqual(runner._bucket("pass"), "passed")


class RunGbRomCompletionTests(unittest.TestCase):
    def config(self):
        return {
            "rom": "halt_bug.gb",
            "cycles": 100000000,
            "timeout": 60,
            "kind": "timing",
            "completion": CompletionValidationTests().config()["completion"],
        }

    def _out(self, name):
        runner.GB_RESULT_ROOT.mkdir(exist_ok=True)
        path = runner.GB_RESULT_ROOT / name
        if path.exists():
            path.unlink()
        self.addCleanup(lambda: path.unlink(missing_ok=True))
        return path

    def test_genuine_timeout_without_completion_remains_timeout(self):
        output = self._out("_tmp_runner_timeout.txt")
        fake = mock.Mock(returncode=3, stdout="", stderr="")
        with mock.patch.object(runner.subprocess, "run", return_value=fake):
            result = runner.run_gb_rom(pathlib.Path("/bin/true"), PROJECT_ROOT / "test-roms/gb-test-roms/halt_bug.gb", self.config(), output)
        self.assertEqual(result["status"], "timeout")

    def test_emulator_fail_not_promoted_by_matching_dump(self):
        output = self._out("_tmp_runner_fail.txt")
        dump = CompletionValidationTests().make_dump(self.config()["completion"]["expected"].encode("ascii"))
        fake = mock.Mock(returncode=1, stdout=dump, stderr="")
        with mock.patch.object(runner.subprocess, "run", return_value=fake):
            result = runner.run_gb_rom(pathlib.Path("/bin/true"), PROJECT_ROOT / "test-roms/gb-test-roms/halt_bug.gb", self.config(), output)
        self.assertEqual(result["status"], "fail")

    def test_cycle_limit_timeout_promoted_when_completion_matches(self):
        output = self._out("_tmp_runner_pass.txt")
        dump = CompletionValidationTests().make_dump(self.config()["completion"]["expected"].encode("ascii"))
        fake = mock.Mock(returncode=3, stdout=dump, stderr="")
        with mock.patch.object(runner.subprocess, "run", return_value=fake):
            result = runner.run_gb_rom(pathlib.Path("/bin/true"), PROJECT_ROOT / "test-roms/gb-test-roms/halt_bug.gb", self.config(), output)
        self.assertEqual(result["status"], "pass")

    def test_process_timeout_exception_not_promoted(self):
        output = self._out("_tmp_runner_ptimeout.txt")
        with mock.patch.object(runner.subprocess, "run", side_effect=subprocess.TimeoutExpired(cmd="x", timeout=1)):
            result = runner.run_gb_rom(pathlib.Path("/bin/true"), PROJECT_ROOT / "test-roms/gb-test-roms/halt_bug.gb", self.config(), output)
        self.assertEqual(result["status"], "process-timeout")


class ComprehensiveSweepPolicyTests(unittest.TestCase):
    """The comprehensive sweep must use the project's ROM policy.

    The sweep runs every ROM under test-roms, so it has to classify the ROMs
    the emulator cannot support instead of reporting them as failures, use the
    configured cycle budgets and completion checks, and treat a rendering ROM
    that reaches the cycle limit as a pass.
    """

    @classmethod
    def setUpClass(cls):
        cls.policy = comprehensive.build_policy()
        cls.roms = comprehensive.discover_roms()

    def test_every_discovered_rom_has_a_policy_entry(self):
        missing = [
            rom.relative_to(comprehensive.ROM_ROOT).as_posix()
            for rom in self.roms
            if rom.relative_to(comprehensive.ROM_ROOT).as_posix() not in self.policy
        ]
        self.assertEqual([], missing)

    def test_configured_rom_budget_comes_from_the_project_configuration(self):
        for item in runner.load_rom_configurations():
            for candidate in (
                runner.GB_ROM_ROOT / item["rom"],
                runner.ROM_SUITE_ROOT / item["rom"],
            ):
                if not candidate.is_file():
                    continue
                key = candidate.relative_to(comprehensive.ROM_ROOT).as_posix()
                entry = self.policy[key]
                self.assertEqual(item["cycles"], entry["cycles"])
                self.assertEqual(item["timeout"], entry["timeout"])
                self.assertEqual(item.get("completion"), entry.get("completion"))
                break

    def test_mooneye_budget_comes_from_the_mooneye_test_list(self):
        for rom, cycles in runner.MOONEYE_TESTS.items():
            key = (runner.MOONEYE_ROM_ROOT / rom).relative_to(comprehensive.ROM_ROOT).as_posix()
            self.assertEqual(cycles, self.policy[key]["cycles"])

    def test_unsupported_roms_are_classified_not_failed(self):
        for rom, reason in runner.MOONEYE_UNSUPPORTED.items():
            key = (runner.MOONEYE_ROM_ROOT / rom).relative_to(comprehensive.ROM_ROOT).as_posix()
            self.assertEqual("unsupported", self.policy[key]["kind"])
            self.assertEqual(reason, self.policy[key]["unsupported"])
        # The ROM kinds of the configured suite are unsupported as well.
        for item in runner.load_rom_configurations():
            if not item["kind"].startswith("unsupported-"):
                continue
            for candidate in (
                runner.GB_ROM_ROOT / item["rom"],
                runner.ROM_SUITE_ROOT / item["rom"],
            ):
                if not candidate.is_file():
                    continue
                key = candidate.relative_to(comprehensive.ROM_ROOT).as_posix()
                self.assertTrue(self.policy[key]["kind"].startswith("unsupported-"))
                break

    def test_unsupported_mooneye_roms_are_reported_as_skipped_by_the_runner(self):
        # The unsupported ROMs must not be executed at all.
        executed: list[str] = []

        def record(binary, rom, cycles):
            if rom in runner.MOONEYE_UNSUPPORTED:
                raise AssertionError(f"unsupported ROM was executed: {rom}")
            executed.append(rom)
            return {"rom": rom, "cycles": cycles, "status": "pass", "seconds": 0.0, "output": ""}

        with mock.patch.object(runner, "run_mooneye_rom", record):
            results = runner.execute_mooneye(pathlib.Path("gb_emulator"))
        self.assertEqual(set(runner.MOONEYE_TESTS), set(executed))
        skipped = {r["rom"] for r in results if r["status"] == "unsupported"}
        self.assertEqual(set(runner.MOONEYE_UNSUPPORTED), skipped)
        # Every ROM that is executed is one the project selected.
        executed = {r["rom"] for r in results if r["status"] != "unsupported"}
        self.assertEqual(set(runner.MOONEYE_TESTS), executed)


class IntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.binary = runner.find_emulator(None)
        cls.halt_bug = PROJECT_ROOT / "test-roms/gb-test-roms/halt_bug.gb"

    def _out(self, name):
        runner.GB_RESULT_ROOT.mkdir(exist_ok=True)
        path = runner.GB_RESULT_ROOT / name
        if path.exists():
            path.unlink()
        self.addCleanup(lambda: path.unlink(missing_ok=True))
        return path

    def test_halt_bug_completion_success_real(self):
        if self.binary is None or not self.binary.is_file():
            self.skipTest("gb_emulator binary not found")
        if not self.halt_bug.is_file():
            self.skipTest("halt_bug.gb not found")
        cfg = None
        for item in runner.load_rom_configurations():
            if item["rom"] == "halt_bug.gb":
                cfg = item
                break
        self.assertIsNotNone(cfg)
        result = runner.run_gb_rom(self.binary, self.halt_bug, cfg, self._out("_tmp_real_halt_bug.txt"))
        self.assertEqual(result["status"], "pass")

    def test_existing_serial_marker_rom_completion(self):
        if self.binary is None or not self.binary.is_file():
            self.skipTest("gb_emulator binary not found")
        rom = PROJECT_ROOT / "test-roms/gb-test-roms/instr_timing/instr_timing.gb"
        if not rom.is_file():
            self.skipTest("instr_timing.gb not found")
        cfg = None
        for item in runner.load_rom_configurations():
            if item["rom"] == "instr_timing/instr_timing.gb":
                cfg = item
                break
        self.assertIsNotNone(cfg)
        result = runner.run_gb_rom(self.binary, rom, cfg, self._out("_tmp_real_instr_timing.txt"))
        self.assertEqual(result["status"], "pass")


if __name__ == "__main__":
    unittest.main()
