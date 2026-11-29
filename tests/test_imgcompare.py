#!/usr/bin/env python3
"""Self-test for tools/imgcompare.py using synthetic images (no emulator)."""

from __future__ import annotations

import json
import pathlib
import subprocess
import sys
import tempfile

from PIL import Image

TOOL = pathlib.Path(__file__).resolve().parent.parent / "tools" / "imgcompare.py"


def run(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, str(TOOL), *args], capture_output=True, text=True)


def main() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        grey = Image.new("L", (16, 8), 0xAA)
        grey.save(d / "a.png")
        # The same image stored as RGB must match exactly after normalisation.
        grey.convert("RGB").save(d / "a_rgb.png")
        changed = grey.copy()
        changed.putpixel((3, 2), 0x55)
        changed.putpixel((15, 7), 0xFF)
        changed.save(d / "b.png")
        Image.new("L", (8, 8), 0xAA).save(d / "small.png")

        r = run(str(d / "a.png"), str(d / "a_rgb.png"), "--json", str(d / "same.json"))
        assert r.returncode == 0, r.stdout + r.stderr
        same = json.loads((d / "same.json").read_text())
        assert same["passed"] and same["mismatching_pixels"] == 0 and same["total_pixels"] == 128

        r = run(str(d / "a.png"), str(d / "b.png"), "--json", str(d / "diff.json"),
                "--diff", str(d / "diff.png"), "--overlay", str(d / "overlay.png"))
        assert r.returncode == 1, r.stdout
        rep = json.loads((d / "diff.json").read_text())
        assert rep["mismatching_pixels"] == 2 and rep["matching_pixels"] == 126
        assert rep["max_channel_error"] == 0xAA - 0x55 or rep["max_channel_error"] == 0xFF - 0xAA
        coords = {(m["x"], m["y"]) for m in rep["mismatches"]}
        assert coords == {(3, 2), (15, 7)}
        m = next(m for m in rep["mismatches"] if (m["x"], m["y"]) == (3, 2))
        assert m["expected"] == [0xAA, 0xAA, 0xAA, 255] and m["actual"] == [0x55, 0x55, 0x55, 255]
        diff = Image.open(d / "diff.png").convert("RGBA")
        assert diff.getpixel((3, 2)) == (255, 0, 0, 255) and diff.getpixel((0, 0)) != (255, 0, 0, 255)
        assert Image.open(d / "overlay.png").size == (16 * 3 + 8, 8)

        r = run(str(d / "a.png"), str(d / "small.png"), "--json", str(d / "size.json"))
        assert r.returncode == 1
        assert json.loads((d / "size.json").read_text())["result"] == "size_mismatch"

        r = run(str(d / "a.png"), str(d / "missing.png"))
        assert r.returncode == 2

        # RGB (CGB) colours are compared exactly per channel.
        rgb = Image.new("RGB", (4, 4), (0x7B, 0xFF, 0x31))
        rgb.save(d / "rgb.png")
        rgb2 = rgb.copy()
        rgb2.putpixel((1, 1), (0x7B, 0xFF, 0x30))  # one blue step
        rgb2.save(d / "rgb2.png")
        r = run(str(d / "rgb.png"), str(d / "rgb2.png"), "--json", str(d / "rgb.json"))
        assert r.returncode == 1
        rgb_rep = json.loads((d / "rgb.json").read_text())
        assert rgb_rep["mismatching_pixels"] == 1 and rgb_rep["max_channel_error"] == 1

    # Negative controls: cgb-acid2 ships images of its documented failure
    # modes. Each must be reported as a mismatch against the reference.
    acid = TOOL.parent.parent / "test-roms" / "external" / "cgb-acid2" / "img"
    failures = sorted((acid / "failures").glob("*.png")) if acid.is_dir() else []
    for failure in failures:
        r = run(str(acid / "reference.png"), str(failure))
        assert r.returncode == 1, f"{failure.name} not detected as a mismatch"
    if failures:
        print(f"cgb-acid2 negative controls: {len(failures)} failure images detected")
    print("imgcompare self-test passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
