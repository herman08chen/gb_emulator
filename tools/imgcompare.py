#!/usr/bin/env python3
"""imgcompare — exact, objective pixel comparison of two image files.

This tool is deliberately independent of the emulator: it only reads image
files. It can compare any two PNG (or other Pillow-readable) images.

    imgcompare.py EXPECTED ACTUAL [--diff diff.png] [--overlay overlay.png]
                  [--json report.json] [--max-list N] [--tolerance T]

Normalisation (explicit and identical for both inputs)
------------------------------------------------------
Both images are converted to 8-bit RGBA with Pillow's standard conversions:

* ``L`` (8-bit grey) -> R = G = B = grey, A = 255.  This is lossless.
* ``LA``/``RGB``/``P``/``I;16`` etc. use Pillow's ``convert("RGBA")``.

No resizing is ever performed. If the dimensions differ the comparison fails
immediately (``size_mismatch``) — scaling would invent pixels.

Comparison
----------
Every pixel is compared channel by channel. The default tolerance is 0, i.e.
exact equality; a pixel matches only if all four channels are identical.
``--tolerance`` exists for comparing lossy sources (e.g. photos) and is
recorded in the report; it must never be used for reference tests.

Outputs
-------
* stdout: human-readable summary.
* ``--json``: machine-readable report (counts, percentage, max/mean channel
  error, list of mismatches with coordinates and expected/actual RGBA).
* ``--diff``: image where matching pixels are a dimmed grey copy of the
  expected image and mismatching pixels are bright red.
* ``--overlay``: expected | actual | diff side by side (3x width), so the
  images can be inspected together.

Exit status: 0 = images match, 1 = mismatch (or size mismatch),
2 = usage/IO error.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

try:
    from PIL import Image
except ImportError:  # pragma: no cover - environment check
    print("imgcompare: Pillow is required (pip install Pillow)", file=sys.stderr)
    sys.exit(2)


def load_rgba(path: pathlib.Path) -> tuple[Image.Image, str]:
    image = Image.open(path)
    image.load()
    return image.convert("RGBA"), image.mode


def compare(expected_path: pathlib.Path, actual_path: pathlib.Path, tolerance: int = 0,
            max_list: int = 1000) -> tuple[dict, Image.Image, Image.Image, Image.Image]:
    expected, expected_mode = load_rgba(expected_path)
    actual, actual_mode = load_rgba(actual_path)
    report: dict = {
        "expected": str(expected_path),
        "actual": str(actual_path),
        "expected_mode": expected_mode,
        "actual_mode": actual_mode,
        "expected_size": list(expected.size),
        "actual_size": list(actual.size),
        "normalisation": "both converted to 8-bit RGBA (L -> R=G=B, A=255); no resizing",
        "tolerance": tolerance,
    }
    if expected.size != actual.size:
        report.update({"result": "size_mismatch", "passed": False})
        return report, expected, actual, None

    width, height = expected.size
    exp_px = list(expected.getdata())
    act_px = list(actual.getdata())
    total = width * height
    mismatches = []
    mismatch_count = 0
    max_error = 0
    error_sum = 0
    diff = Image.new("RGBA", expected.size)
    diff_px = []
    for index, (e, a) in enumerate(zip(exp_px, act_px)):
        errors = [abs(e[c] - a[c]) for c in range(4)]
        error_sum += sum(errors)
        pixel_max = max(errors)
        max_error = max(max_error, pixel_max)
        if pixel_max > tolerance:
            mismatch_count += 1
            if len(mismatches) < max_list:
                mismatches.append({"x": index % width, "y": index // width,
                                   "expected": list(e), "actual": list(a)})
            diff_px.append((255, 0, 0, 255))
        else:
            grey = 64 + (e[0] * 299 + e[1] * 587 + e[2] * 114) // 1000 // 2
            diff_px.append((grey, grey, grey, 255))
    diff.putdata(diff_px)

    rows = sorted({m["y"] for m in mismatches})
    report.update({
        "total_pixels": total,
        "matching_pixels": total - mismatch_count,
        "mismatching_pixels": mismatch_count,
        "match_percentage": round(100.0 * (total - mismatch_count) / total, 4) if total else 100.0,
        "max_channel_error": max_error,
        "mean_channel_error": round(error_sum / (total * 4), 6) if total else 0.0,
        "mismatch_rows": rows,
        "mismatches_listed": len(mismatches),
        "mismatches": mismatches,
        "passed": mismatch_count == 0,
        "result": "match" if mismatch_count == 0 else "mismatch",
    })
    return report, expected, actual, diff


def make_overlay(expected: Image.Image, actual: Image.Image, diff: Image.Image | None) -> Image.Image:
    width = expected.width + actual.width + (diff.width if diff else 0) + 8
    height = max(expected.height, actual.height)
    overlay = Image.new("RGBA", (width, height), (255, 0, 255, 255))
    overlay.paste(expected, (0, 0))
    overlay.paste(actual, (expected.width + 4, 0))
    if diff:
        overlay.paste(diff, (expected.width + actual.width + 8, 0))
    return overlay


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("expected", type=pathlib.Path)
    parser.add_argument("actual", type=pathlib.Path)
    parser.add_argument("--diff", type=pathlib.Path)
    parser.add_argument("--overlay", type=pathlib.Path)
    parser.add_argument("--json", type=pathlib.Path)
    parser.add_argument("--max-list", type=int, default=1000,
                        help="maximum number of mismatches listed in the report")
    parser.add_argument("--tolerance", type=int, default=0,
                        help="per-channel tolerance (default 0 = exact; never use for references)")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args(argv)

    try:
        report, expected, actual, diff = compare(args.expected, args.actual, args.tolerance,
                                                 args.max_list)
    except (OSError, ValueError) as error:
        print(f"imgcompare: {error}", file=sys.stderr)
        return 2

    for path, image in ((args.diff, diff),
                        (args.overlay, make_overlay(expected, actual, diff) if args.overlay else None)):
        if path and image is not None:
            path.parent.mkdir(parents=True, exist_ok=True)
            image.save(path)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=2) + "\n")

    if not args.quiet:
        if report["result"] == "size_mismatch":
            print(f"SIZE MISMATCH expected {report['expected_size']} actual {report['actual_size']}")
        else:
            print(f"{'MATCH' if report['passed'] else 'MISMATCH'}: "
                  f"{report['matching_pixels']}/{report['total_pixels']} pixels match "
                  f"({report['match_percentage']}%), {report['mismatching_pixels']} differ, "
                  f"max channel error {report['max_channel_error']}, "
                  f"mean channel error {report['mean_channel_error']}")
            for m in report["mismatches"][:10]:
                print(f"  ({m['x']},{m['y']}) expected {tuple(m['expected'])} actual {tuple(m['actual'])}")
            if report["mismatching_pixels"] > 10:
                print(f"  ... {report['mismatching_pixels'] - 10} more")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
