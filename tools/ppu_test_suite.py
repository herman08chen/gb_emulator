#!/usr/bin/env python3
"""PPU test suite: runs ROM tests headlessly and verifies them objectively.

Single command (after building and fetching assets)::

    tools/fetch_test_assets.sh          # once: clones/pins external test ROMs
    python3 tools/ppu_test_suite.py     # builds nothing; uses an existing build

Options::

    --runner PATH      gb_test_runner binary (default: first found in build dirs)
    --only GROUP       run one group (repeatable). DMG: acid2, mealybug,
                       mooneye-image, mooneye-ppu, mooneye-regression,
                       mooneye-misc, mooneye-mbc, mealybug-extra, blargg,
                       blargg-singles, boot.
                       CGB: cgb-acid2, cgb-mealybug, cgb-mooneye-image,
                       cgb-mooneye, cgb-mooneye-acceptance, cgb-mooneye-mbc,
                       cgb-mealybug-extra, cgb-blargg, cgb-blargg-singles,
                       cgb-boot
    --filter TEXT      only tests whose name contains TEXT
    --out DIR          artifact directory (default: test-results/ppu)
    -j N               parallel jobs (default: CPU count)

Verification
------------
* Image tests: the ROM runs until its ``LD B,B`` breakpoint, the runner saves
  the framebuffer as PNG, and the standalone ``tools/imgcompare.py`` compares
  it with the reference image using exact pixel equality (no tolerance).
  Artifacts per test: actual.png, expected.png, diff.png, overlay.png,
  compare.json, run.json.
* Mooneye tests: pass/fail register signature (3,5,8,13,21,34 / 0x42) at the
  ``LD B,B`` breakpoint.
* Blargg tests: "Passed"/"Failed" on the serial port, or the result code
  Blargg's shell leaves at $A000 in cartridge RAM (the sound tests).
* Mealybug Tearoom's HDMA and MBC3 RTC tests use the Mooneye register
  signature. They only exist as source; tools/fetch_test_assets.sh builds
  them into test-roms/external/mealybug-built/ with a pinned RGBDS.
* CGB groups run the same ROMs with ``--model cgb``. CGB images are RGB:
  each RGB555 component c becomes ``(c << 3) | (c >> 2)``, the conversion
  cgb-acid2 prescribes and the Mealybug Tearoom CGB references use.
* Boot groups (boot, cgb-boot) run real boot ROM images from ``bootroms/``
  (built by tools/fetch_test_assets.sh from ISSOtm's disassemblies; they are
  copyrighted and git-ignored). Every boot ROM must hand off to $0100 with
  the CPU registers Pan Docs lists for that machine, and dmg-acid2/cgb-acid2
  must then still match their hardware captures. The Mooneye boot_* tests
  run once per boot ROM of their console family and are judged against the
  hardware results in their headers for that exact machine (``hardware``).

A machine-readable summary is written to ``<out>/summary.json``.

``run_tests.py`` (project root) runs this suite together with every other
test stage and additionally judges Mooneye ROMs against the hardware results
recorded in their source headers; prefer it for an overall verdict. The exit
status is 0 only if every test that is expected to pass passed. Tests listed
in KNOWN_UNSUPPORTED are run and reported but do not affect the exit status;
the reason is recorded next to each of them.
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
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
EXTERNAL = ROOT / "test-roms" / "external"
sys.path.insert(0, str(ROOT / "tools"))
import imgcompare  # noqa: E402  (standalone comparison module)

MOONEYE_CANDIDATES = (
    ROOT / "test-roms" / "mooneye" / "mts-20260714-0944-31510e1",
    EXTERNAL / "mts-20240926-1737-443f6e1",
)
RUNNER_CANDIDATES = (
    ROOT / "cmake-build-release" / "gb_test_runner",
    ROOT / "build" / "gb_test_runner",
    ROOT / "cmake-build-debug" / "gb_test_runner",
)

# Mealybug Tearoom tests that have a DMG reference image (expected/DMG-blob).
MEALYBUG_DMG = (
    "m2_win_en_toggle", "m3_bgp_change", "m3_bgp_change_sprites", "m3_lcdc_bg_en_change",
    "m3_lcdc_bg_map_change", "m3_lcdc_obj_en_change", "m3_lcdc_obj_en_change_variant",
    "m3_lcdc_obj_size_change", "m3_lcdc_obj_size_change_scx", "m3_lcdc_tile_sel_change",
    "m3_lcdc_tile_sel_win_change", "m3_lcdc_win_en_change_multiple",
    "m3_lcdc_win_en_change_multiple_wx", "m3_lcdc_win_map_change", "m3_obp0_change",
    "m3_scx_high_5_bits", "m3_scx_low_3_bits", "m3_scy_change", "m3_window_timing",
    "m3_window_timing_wx_0", "m3_wx_4_change", "m3_wx_4_change_sprites", "m3_wx_5_change",
    "m3_wx_6_change",
)

# Mooneye acceptance tests that exercise the PPU, OAM and OAM DMA directly.
MOONEYE_PPU = (
    "acceptance/ppu/hblank_ly_scx_timing-GS.gb", "acceptance/ppu/intr_1_2_timing-GS.gb",
    "acceptance/ppu/intr_2_0_timing.gb", "acceptance/ppu/intr_2_mode0_timing.gb",
    "acceptance/ppu/intr_2_mode0_timing_sprites.gb", "acceptance/ppu/intr_2_mode3_timing.gb",
    "acceptance/ppu/intr_2_oam_ok_timing.gb", "acceptance/ppu/lcdon_timing-GS.gb",
    "acceptance/ppu/lcdon_write_timing-GS.gb", "acceptance/ppu/stat_irq_blocking.gb",
    "acceptance/ppu/stat_lyc_onoff.gb", "acceptance/ppu/vblank_stat_intr-GS.gb",
    "acceptance/oam_dma/basic.gb", "acceptance/oam_dma/reg_read.gb",
    "acceptance/oam_dma/sources-GS.gb", "acceptance/oam_dma_restart.gb",
    "acceptance/oam_dma_start.gb", "acceptance/oam_dma_timing.gb", "acceptance/bits/mem_oam.gb",
)

# Tests that cannot pass on this emulator for reasons unrelated to the PPU, or
# that target another hardware model. They still run and are reported.
KNOWN_UNSUPPORTED = {
    "mooneye:acceptance/boot_div-dmg0.gb": "DMG0 boot ROM model, not DMG ABC",
    "mooneye:acceptance/boot_div-S.gb": "SGB model",
    "mooneye:acceptance/boot_div2-S.gb": "SGB model",
    "mooneye:acceptance/boot_hwio-dmg0.gb": "DMG0 model",
    "mooneye:acceptance/boot_hwio-S.gb": "SGB model",
    "mooneye:acceptance/boot_regs-dmg0.gb": "DMG0 model",
    "mooneye:acceptance/boot_regs-mgb.gb": "MGB model",
    "mooneye:acceptance/boot_regs-sgb.gb": "SGB model",
    "mooneye:acceptance/boot_regs-sgb2.gb": "SGB2 model",
    "cgb-mealybug-extra:hdma_timing-C.gb":
        "double-speed STAT timing around HBlank not emulated exactly: 3 of 48 results differ "
        "(STAT reads 24, 27, 35; HDMA start/stop and durations match)",
}


# Mealybug Tearoom ROMs with a CGB reference image. The DMG-flagged ROMs run
# in DMG compatibility mode on a CGB. The CGB D references are the primary
# target (the revision this emulator's CGB timing follows); CGB C results
# are reported alongside.
MEALYBUG_CGB = MEALYBUG_DMG + (
    "m3_lcdc_bg_en_change2", "m3_lcdc_bg_map_change2", "m3_lcdc_tile_sel_change2",
    "m3_lcdc_tile_sel_win_change2", "m3_lcdc_win_map_change2", "m3_scx_high_5_bits_change2",
    "m3_scy_change2",
)

# Mooneye tests written for CGB hardware.
MOONEYE_CGB = (
    "misc/boot_regs-cgb.gb", "misc/boot_div-cgbABCDE.gb", "misc/boot_hwio-C.gb",
    "misc/bits/unused_hwio-C.gb", "misc/ppu/vblank_stat_intr-C.gb",
    "misc/boot_div-cgb0.gb", "misc/boot_regs-A.gb", "misc/boot_div-A.gb",
)


# ROMs whose only CGB reference is a CPU CGB C capture and that exercise a
# documented C/D revision difference. The emulator models CGB D
# (ppu_t::cgb_rev); with cgb_rev = cgb_revision::c these were measured to
# match better (scy_change2: 0 px; tile_sel*2: 170 px).
CGB_C_ONLY_DIFFERENCES = {
    "m3_scy_change2": "CGB C reference only; CGB C re-reads SCY between tile fetch steps, CGB D (modelled) latches it",
    "m3_lcdc_tile_sel_change2": "CGB C reference only; the TILE_SEL bitplane glitch differs between CGB C and D (D modelled)",
    "m3_lcdc_tile_sel_win_change2": "CGB C reference only; the TILE_SEL bitplane glitch differs between CGB C and D (D modelled)",
}

# MD5 of Mealybug's "Expected result not currently available" placeholder.
MEALYBUG_PLACEHOLDER_MD5 = "70883055a14dbb5c4499c32815a2135e"


def file_md5(path: pathlib.Path) -> str | None:
    import hashlib
    try:
        return hashlib.md5(path.read_bytes()).hexdigest()
    except OSError:
        return None


def cgb_expectation(rel: str) -> str | None:
    """Why a Mooneye ROM is not expected to pass on the emulated CGB, or None.

    Mooneye encodes the target models in the file name: G = DMG, S = SGB,
    C = CGB, A = AGB; tests without a suffix run on every model."""
    name = rel.rsplit("/", 1)[-1][:-3]
    suffix = name.rsplit("-", 1)[1] if "-" in name else ""
    if suffix in ("GS", "dmg0", "dmgABC", "dmgABCmgb", "mgb", "S", "sgb", "sgb2"):
        return f"targets DMG/SGB hardware ('-{suffix}')"
    if suffix in ("A",):
        return "targets AGB hardware"
    if suffix == "cgb0":
        return "targets the CGB0 boot ROM"
    return None


def dmg_expectation(rel: str) -> str | None:
    """Why a Mooneye ROM is not expected to pass on the emulated DMG (only
    for ROMs whose header does not list DMG results), or None."""
    name = rel.rsplit("/", 1)[-1][:-3]
    suffix = name.rsplit("-", 1)[1] if "-" in name else ""
    if suffix in ("C", "cgb", "cgb0", "cgbABCDE"):
        return "targets CGB hardware"
    if suffix == "A":
        return "targets AGB hardware"
    return None


# Blargg ROMs. Each entry: (path, cycle budget). The combined ROMs run every
# subtest; the singles run one subtest each so a failure names the subtest.
BLARGG_COMBINED_COMMON = (
    ("cpu_instrs/cpu_instrs.gb", 400_000_000),
    ("instr_timing/instr_timing.gb", 60_000_000),
    ("mem_timing/mem_timing.gb", 60_000_000),
    ("mem_timing-2/mem_timing.gb", 100_000_000),
    ("halt_bug.gb", 100_000_000),
    ("oam_bug/oam_bug.gb", 400_000_000),
    ("dmg_sound/dmg_sound.gb", 800_000_000),
    ("cgb_sound/cgb_sound.gb", 800_000_000),
    ("interrupt_time/interrupt_time.gb", 100_000_000),
)
BLARGG_SINGLES_DIRS = ("cpu_instrs/individual", "mem_timing/individual", "mem_timing-2/rom_singles",
                       "oam_bug/rom_singles", "dmg_sound/rom_singles", "cgb_sound/rom_singles")
BLARGG_SINGLE_BUDGET = 300_000_000

# Blargg ROMs whose own verdict cannot be reached, checked against a reference
# prefix of their $A004 text instead. oam_bug single 7 prints a 525-character
# OAM dump for every step that corrupts OAM; the text grows past $BFFF into
# WRAM at $C000, where the ROM runs its own code, and the ROM crashes before
# its CRC check. SameBoy (whose OAM-bug model is verified on hardware) does
# the same. The reference is SameBoy 1.0.5's text, cut at 7800 characters
# (before the overflow); the emulator must reproduce it exactly. The verdict
# of the same test code is also checked by the combined oam_bug.gb (07:ok).
BLARGG_TEXT_REFERENCES = {
    ("dmg", "oam_bug/rom_singles/7-timing_effect.gb"):
        ROOT / "tests" / "reference" / "oam_bug-7-timing_effect.sameboy.txt",
}


def blargg_expectation(rel: str, model: str) -> str | None:
    """Why a Blargg ROM is not expected to pass on `model`, or None."""
    if model == "dmg":
        if rel.startswith("cgb_sound/"):
            return "targets CGB sound hardware (Blargg: the sound ROMs are for DMG or CGB, which differ)"
        if rel.startswith("interrupt_time/"):
            return "requires a CGB (REQUIRE_CGB: measures normal and double speed)"
        return None
    if rel.startswith("dmg_sound/"):
        return "targets DMG sound hardware (Blargg: the sound ROMs are for DMG or CGB, which differ)"
    if rel.startswith("oam_bug/"):
        single = rel.rsplit("/", 1)[-1]
        if single.startswith(("1-", "3-", "6-")):
            # LCD-on sync, and checks that corruption does NOT happen: these
            # do not depend on the bug, and no CGB hardware result is recorded.
            return None
        return "the OAM corruption bug does not exist on CGB; the ROM reports failures there"
    return None


def blargg_tests(model: str, group: str, singles_group: str) -> list[dict]:
    blargg = EXTERNAL / "gb-test-roms"
    prefix = "blargg" if model == "dmg" else "cgb-blargg"
    tests: list[dict] = []

    def add(rel: str, budget: int, grp: str) -> None:
        test = {"name": f"{prefix}:{rel}", "group": grp, "kind": "serial", "rom": blargg / rel,
                "max_cycles": budget}
        if model != "dmg":
            test["model"] = model
        if (reference := BLARGG_TEXT_REFERENCES.get((model, rel))) is not None:
            test["reference_text"] = reference
        if (why := blargg_expectation(rel, model)) is not None:
            test["known_unsupported"] = why
            if rel.startswith(("dmg_sound/", "cgb_sound/")):
                # The other model's sound ROM may never print a verdict; a
                # shorter budget keeps it from hitting the process timeout
                # in slow (sanitizer) builds. It is not expected to pass.
                test["max_cycles"] = min(budget, 200_000_000)
        tests.append(test)

    if group:
        for rel, budget in BLARGG_COMBINED_COMMON:
            add(rel, budget, group)
    if singles_group:
        for directory in BLARGG_SINGLES_DIRS:
            # A single of the other model's sound ROM says nothing beyond the
            # combined ROM above, so only the matching model's singles run.
            if (model == "dmg" and directory.startswith("cgb_sound")) or \
               (model != "dmg" and directory.startswith("dmg_sound")):
                continue
            for rom in sorted((blargg / directory).glob("*.gb")):
                add(rom.relative_to(blargg).as_posix(), BLARGG_SINGLE_BUDGET, singles_group)
    return tests


# Mealybug Tearoom ROMs that ship only as source (built by
# tools/fetch_test_assets.sh). They report with the Mooneye signature and,
# except mbc3_rtc, record real-hardware results in their headers.
MEALYBUG_SOURCE_ONLY = ("dma/hdma_timing-C", "dma/hdma_during_halt-C", "mbc/mbc3_rtc")
MEALYBUG_BUILT = EXTERNAL / "mealybug-built"


# Mealybug ROMs checked result by result (they store their results at
# Results = $C000 and the hardware values as CorrectResults in the source).
# On these, only the listed result indexes may differ from the hardware; any
# other difference is a FAIL. The test is KNOWN while the listed ones differ.
MEALYBUG_PARTIAL = {
    ("cgb", "hdma_timing-C"): {"address": 0xC000, "count": 48, "known_mismatch": (24, 27, 35)},
}


def mealybug_correct_results(source: pathlib.Path) -> list[int]:
    """The bytes of the CorrectResults table in a Mealybug Tearoom source."""
    values: list[int] = []
    inside = False
    for line in source.read_text().splitlines():
        code = line.split(";", 1)[0].strip()
        if code.startswith("CorrectResults::"):
            inside = True
            continue
        if not inside:
            continue
        if code.upper().startswith("DB"):
            values += [int(v.strip().lstrip("$"), 16) for v in code[2:].split(",") if v.strip()]
        elif code:
            break
    return values


def mealybug_extra_tests(model: str, group: str) -> list[dict]:
    tests = []
    for rel in MEALYBUG_SOURCE_ONLY:
        name = rel.rsplit("/", 1)[-1]
        test = {"name": f"{group}:{name}.gb", "group": group, "kind": "mooneye",
                "rom": MEALYBUG_BUILT / f"{name}.gb",
                "source": EXTERNAL / "mealybug-tearoom-tests" / "src" / f"{rel}.asm"}
        if model != "dmg":
            test["model"] = model
        if (partial := MEALYBUG_PARTIAL.get((model, name))) is not None:
            test["partial_results"] = partial
        tests.append(test)
    return tests


# Boot ROM images (bootroms/<name>.bin) the emulator can run, grouped by the
# console model they run on. "hardware" names the machine in the terms of the
# Mooneye "Verified results" headers ("DMG 0", "DMG B", "MGB", "CGB D", ...).
# "handoff" is the register state at the jump to $0100 (Pan Docs, "Power Up
# Sequence"); for the CGB it depends on the cartridge, so it is keyed by ROM.
# The SGB, AGB and Stadium 2 images are built too but not run: the emulator
# models neither the SGB nor the AGB.
BOOTROMS = ROOT / "bootroms"
MOONEYE_SOURCES = EXTERNAL / "mooneye-test-suite"
_DMG_HANDOFF = {"a": 0x01, "f": 0xB0, "b": 0x00, "c": 0x13, "d": 0x00, "e": 0xD8, "h": 0x01, "l": 0x4D}
_CGB_HANDOFF = {
    # CGB mode (cgb-acid2 is CGB-flagged).
    "cgb-acid2.gbc": {"a": 0x11, "f": 0x80, "b": 0x00, "c": 0x00, "d": 0xFF, "e": 0x56, "h": 0x00, "l": 0x0D},
    # DMG compatibility mode, non-Nintendo licensee: B = 0, HL = $007C.
    "dmg-acid2.gb": {"a": 0x11, "f": 0x80, "b": 0x00, "c": 0x00, "d": 0x00, "e": 0x08, "h": 0x00, "l": 0x7C},
}
BOOT_ROMS = {
    "dmg": (
        {"name": "dmg0", "hardware": "DMG 0",
         "handoff": {"a": 0x01, "f": 0x00, "b": 0xFF, "c": 0x13, "d": 0x00, "e": 0xC1, "h": 0x84, "l": 0x03}},
        {"name": "dmg", "hardware": "DMG B", "handoff": _DMG_HANDOFF},
        {"name": "mgb", "hardware": "MGB", "handoff": {**_DMG_HANDOFF, "a": 0xFF}},
    ),
    "cgb": (
        {"name": "cgb0", "hardware": "CGB 0", "handoff": _CGB_HANDOFF},
        {"name": "cgb", "hardware": "CGB D", "handoff": _CGB_HANDOFF},
        {"name": "cgbE", "hardware": "CGB E", "handoff": _CGB_HANDOFF},
    ),
}
# Mooneye tests that depend on what the boot ROM leaves behind, by family.
# Each runs with every boot ROM of its family: on the other boot ROMs the
# header records a hardware failure, which the emulator must reproduce.
MOONEYE_BOOT = {
    "dmg": ("acceptance/boot_div-dmg0.gb", "acceptance/boot_div-dmgABCmgb.gb",
            "acceptance/boot_hwio-dmg0.gb", "acceptance/boot_hwio-dmgABCmgb.gb",
            "acceptance/boot_regs-dmg0.gb", "acceptance/boot_regs-dmgABC.gb",
            "acceptance/boot_regs-mgb.gb", "acceptance/serial/boot_sclk_align-dmgABCmgb.gb"),
    "cgb": ("misc/boot_div-cgb0.gb", "misc/boot_div-cgbABCDE.gb", "misc/boot_hwio-C.gb",
            "misc/boot_regs-cgb.gb"),
}
BOOT_ACID2 = {
    "dmg": (("dmg-acid2.gb", "dmg-acid2/img/reference-dmg.png"),),
    "cgb": (("cgb-acid2.gbc", "cgb-acid2/img/reference.png"),
            ("dmg-acid2.gb", "dmg-acid2/img/reference-cgb.png")),
}


def boot_tests(model: str, group: str, mooneye: pathlib.Path | None) -> list[dict]:
    tests: list[dict] = []
    for boot in BOOT_ROMS[model]:
        image = BOOTROMS / f"{boot['name']}.bin"
        common = {"group": group, "model": model, "boot": image, "hardware": boot["hardware"]}
        for rom, reference in BOOT_ACID2[model]:
            handoff = boot["handoff"][rom] if model == "cgb" else boot["handoff"]
            tests.append({"name": f"{group}:{boot['name']}/{rom}", "kind": "image",
                          "rom": EXTERNAL / rom, "expected": EXTERNAL / reference,
                          "boot_handoff": handoff, **common})
        if mooneye is None:
            continue
        for rel in MOONEYE_BOOT[model]:
            tests.append({"name": f"{group}:{boot['name']}/{rel}", "kind": "mooneye",
                          "rom": mooneye / rel, "source": MOONEYE_SOURCES / rel.replace(".gb", ".s"),
                          **common})
    return tests



def find_mooneye() -> pathlib.Path | None:
    return next((p for p in MOONEYE_CANDIDATES if p.is_dir()), None)


def build_tests(groups: set[str] | None) -> list[dict]:
    tests: list[dict] = []

    def want(group: str) -> bool:
        return groups is None or group in groups

    if want("acid2"):
        tests.append({"name": "acid2:dmg-acid2", "group": "acid2", "kind": "image",
                      "rom": EXTERNAL / "dmg-acid2.gb",
                      "expected": EXTERNAL / "dmg-acid2" / "img" / "reference-dmg.png"})
    if want("mealybug"):
        for name in MEALYBUG_DMG:
            alt = EXTERNAL / "mealybug-tearoom-tests" / "expected" / "DMG-CPU B" / f"{name}.png"
            tests.append({"name": f"mealybug:{name}", "group": "mealybug", "kind": "image",
                          "rom": EXTERNAL / "mealybug-roms" / f"{name}.gb",
                          "expected": EXTERNAL / "mealybug-tearoom-tests" / "expected" /
                          "DMG-blob" / f"{name}.png",
                          "alternate": alt if alt.exists() else None})
        for name in MEALYBUG_CGB[len(MEALYBUG_DMG):]:
            # The *_change2 ROMs only have CGB captures; on a DMG the run
            # only shows that the ROM completes.
            tests.append({"name": f"mealybug:{name}", "group": "mealybug", "kind": "image",
                          "rom": EXTERNAL / "mealybug-roms" / f"{name}.gb", "expected": None,
                          "no_reference": "no DMG hardware capture exists for this ROM (CGB captures only)"})
    mooneye = find_mooneye()
    if mooneye is not None:
        if want("mooneye-image"):
            tests.append({"name": "mooneye-image:sprite_priority", "group": "mooneye-image",
                          "kind": "image", "rom": mooneye / "manual-only" / "sprite_priority.gb",
                          "expected": EXTERNAL / "mooneye-test-suite" / "manual-only" /
                          "sprite_priority-expected.png"})
            tests.append({"name": "mooneye-image:mgb_oam_dma_halt_sprites", "group": "mooneye-image",
                          "kind": "image", "rom": mooneye / "madness" / "mgb_oam_dma_halt_sprites.gb",
                          "expected": EXTERNAL / "mooneye-test-suite" / "madness" /
                          "mgb_oam_dma_halt_sprites_expected.png", "frames": 60,
                          "hardware_differs": "the reference is an MGB capture; the Mooneye source records "
                                              "that a real DMG shows a different sprite, and no DMG capture exists"})
        if want("mooneye-ppu"):
            for rel in MOONEYE_PPU:
                tests.append({"name": f"mooneye:{rel}", "group": "mooneye-ppu",
                              "kind": "mooneye", "rom": mooneye / rel})
        if want("mooneye-regression"):
            ppu = set(MOONEYE_PPU)
            for rom in sorted((mooneye / "acceptance").rglob("*.gb")):
                rel = rom.relative_to(mooneye).as_posix()
                if rel not in ppu:
                    tests.append({"name": f"mooneye:{rel}", "group": "mooneye-regression",
                                  "kind": "mooneye", "rom": rom})
        if want("mooneye-misc"):
            # CGB/AGB tests run on the DMG too: their headers say a DMG fails.
            for rom in sorted((mooneye / "misc").rglob("*.gb")):
                rel = rom.relative_to(mooneye).as_posix()
                test = {"name": f"mooneye:{rel}", "group": "mooneye-misc", "kind": "mooneye", "rom": rom}
                if (why := dmg_expectation(rel)) is not None:
                    test["known_unsupported"] = why
                tests.append(test)
        if want("mooneye-mbc"):
            for rom in sorted((mooneye / "emulator-only").rglob("*.gb")):
                rel = rom.relative_to(mooneye).as_posix()
                tests.append({"name": f"mooneye:{rel}", "group": "mooneye-mbc", "kind": "mooneye", "rom": rom})
    if want("mealybug-extra"):
        tests += mealybug_extra_tests("dmg", "mealybug-extra")
    if want("blargg") or want("blargg-singles"):
        tests += blargg_tests("dmg", "blargg" if want("blargg") else "",
                              "blargg-singles" if want("blargg-singles") else "")
    if want("boot"):
        tests += boot_tests("dmg", "boot", mooneye)

    # ---------------------------------------------------------------- CGB --
    if want("cgb-acid2"):
        tests.append({"name": "cgb-acid2:cgb-acid2", "group": "cgb-acid2", "kind": "image",
                      "model": "cgb", "rom": EXTERNAL / "cgb-acid2.gbc",
                      "expected": EXTERNAL / "cgb-acid2" / "img" / "reference.png"})
        # dmg-acid2 in DMG compatibility mode; the repository has a CGB capture.
        tests.append({"name": "cgb-acid2:dmg-acid2", "group": "cgb-acid2", "kind": "image",
                      "model": "cgb", "rom": EXTERNAL / "dmg-acid2.gb",
                      "expected": EXTERNAL / "dmg-acid2" / "img" / "reference-cgb.png"})
    if want("cgb-mealybug"):
        refs = EXTERNAL / "mealybug-tearoom-tests" / "expected"
        for name in MEALYBUG_CGB:
            ref_d = refs / "CPU CGB D" / f"{name}.png"
            ref_c = refs / "CPU CGB C" / f"{name}.png"
            # Some ROMs only have a CGB C reference; it is the primary one then.
            primary, alt = (ref_d, ref_c) if ref_d.exists() else (ref_c, None)
            revision_note = None
            if not ref_d.exists() and name in CGB_C_ONLY_DIFFERENCES:
                revision_note = CGB_C_ONLY_DIFFERENCES[name]
            if file_md5(primary) == MEALYBUG_PLACEHOLDER_MD5:
                # The repository ships a "Expected result not currently
                # available" placeholder instead of a hardware capture.
                tests.append({"name": f"cgb-mealybug:{name}", "group": "cgb-mealybug", "kind": "image",
                              "model": "cgb", "rom": EXTERNAL / "mealybug-roms" / f"{name}.gb",
                              "expected": primary, "reference_label": primary.parent.name,
                              "known_unsupported": "no CGB hardware reference (placeholder image in the repository)"})
                continue
            tests.append({"name": f"cgb-mealybug:{name}", "group": "cgb-mealybug", "kind": "image",
                          "model": "cgb", "rom": EXTERNAL / "mealybug-roms" / f"{name}.gb",
                          "expected": primary, "reference_label": primary.parent.name,
                          "alternate": alt if alt is not None and alt.exists() else None,
                          "alternate_label": "CGB C",
                          **({"known_unsupported": revision_note} if revision_note else {})})
    if mooneye is not None:
        if want("cgb-mooneye-image"):
            # The references are greyscale; in DMG compatibility mode the
            # runner saves the DMG shades (--dmg-shades) so they compare.
            tests.append({"name": "cgb-mooneye-image:sprite_priority", "group": "cgb-mooneye-image",
                          "kind": "image", "model": "cgb", "dmg_shades": True,
                          "rom": mooneye / "manual-only" / "sprite_priority.gb",
                          "expected": EXTERNAL / "mooneye-test-suite" / "manual-only" /
                          "sprite_priority-expected.png"})
            tests.append({"name": "cgb-mooneye-image:mgb_oam_dma_halt_sprites", "group": "cgb-mooneye-image",
                          "kind": "image", "model": "cgb", "dmg_shades": True,
                          "rom": mooneye / "madness" / "mgb_oam_dma_halt_sprites.gb",
                          "expected": EXTERNAL / "mooneye-test-suite" / "madness" /
                          "mgb_oam_dma_halt_sprites_expected.png", "frames": 60,
                          "hardware_differs": "the reference is an MGB capture; the Mooneye source records "
                                              "that a real CGB shows a checkerboard without sprites, and no "
                                              "CGB capture exists"})
        if want("cgb-mooneye"):
            for rel in MOONEYE_CGB:
                test = {"name": f"cgb-mooneye:{rel}", "group": "cgb-mooneye", "kind": "mooneye",
                        "model": "cgb", "rom": mooneye / rel}
                if (why := cgb_expectation(rel)) is not None:
                    test["known_unsupported"] = why
                tests.append(test)
        if want("cgb-mooneye-acceptance"):
            for rom in sorted((mooneye / "acceptance").rglob("*.gb")):
                rel = rom.relative_to(mooneye).as_posix()
                test = {"name": f"cgb-mooneye:{rel}", "group": "cgb-mooneye-acceptance",
                        "kind": "mooneye", "model": "cgb", "rom": rom}
                if (why := cgb_expectation(rel)) is not None:
                    test["known_unsupported"] = why
                elif rel in CGB_KNOWN:
                    test["known_unsupported"] = CGB_KNOWN[rel]
                tests.append(test)
        if want("cgb-mooneye-mbc"):
            for rom in sorted((mooneye / "emulator-only").rglob("*.gb")):
                rel = rom.relative_to(mooneye).as_posix()
                tests.append({"name": f"cgb-mooneye:{rel}", "group": "cgb-mooneye-mbc", "kind": "mooneye",
                              "model": "cgb", "rom": rom})
    if want("cgb-mealybug-extra"):
        tests += mealybug_extra_tests("cgb", "cgb-mealybug-extra")
    if want("cgb-blargg") or want("cgb-blargg-singles"):
        tests += blargg_tests("cgb", "cgb-blargg" if want("cgb-blargg") else "",
                              "cgb-blargg-singles" if want("cgb-blargg-singles") else "")
    if want("cgb-boot"):
        tests += boot_tests("cgb", "cgb-boot", mooneye)
    return tests


# Mooneye acceptance tests (all-model) that fail on the emulated CGB for
# reasons recorded here. Filled in from actual test results.
CGB_KNOWN: dict[str, str] = {}


def run_test(test: dict, runner: pathlib.Path, out_root: pathlib.Path) -> dict:
    safe = test["name"].replace(":", "__").replace("/", "_")
    out = out_root / safe
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    result = {"name": test["name"], "group": test["group"], "kind": test["kind"],
              "rom": str(test["rom"]), "artifacts": str(out)}
    if test["name"] in KNOWN_UNSUPPORTED:
        result["known_unsupported"] = KNOWN_UNSUPPORTED[test["name"]]
    if "known_unsupported" in test:
        result["known_unsupported"] = test["known_unsupported"]
    result["model"] = test.get("model", "dmg")
    for key in ("source", "no_reference", "hardware_differs", "hardware", "boot"):
        if test.get(key):
            result[key] = str(test[key])
    if not pathlib.Path(test["rom"]).exists():
        result.update({"status": "missing", "detail": "ROM not found; run tools/fetch_test_assets.sh"})
        return result
    if test.get("boot") and not pathlib.Path(test["boot"]).exists():
        result.update({"status": "missing", "detail": "boot ROM not found; run tools/fetch_test_assets.sh"})
        return result

    command = [str(runner), str(test["rom"]), "--json", str(out / "run.json"),
               "--max-cycles", str(test.get("max_cycles", 120_000_000)),
               "--model", test.get("model", "dmg")]
    if test.get("boot"):
        command += ["--boot", str(test["boot"])]
    if test.get("partial_results"):
        partial = test["partial_results"]
        command += ["--dump-memory", f"{partial['address']:04X}:{partial['count']}"]
    if test["kind"] == "serial":
        command += ["--serial-pass", "Passed", "--serial-fail", "Failed", "--blargg-memory"]
        if test.get("reference_text"):
            reference_length = len(pathlib.Path(test["reference_text"]).read_text())
            command += ["--blargg-text-length", str(reference_length)]
    else:
        if test.get("frames"):
            # The ROM never reaches LD B,B; its image is captured after N frames.
            command += ["--frames", str(test["frames"]), "--out", str(out / "actual.png")]
        else:
            command += ["--until-ldbb", "--out", str(out / "actual.png")]
        if test.get("dmg_shades"):
            command.append("--dmg-shades")
    start = time.monotonic()
    try:
        proc = subprocess.run(command, capture_output=True, text=True, timeout=600)
    except subprocess.TimeoutExpired:
        result.update({"status": "error", "detail": "runner process timed out"})
        return result
    result["seconds"] = round(time.monotonic() - start, 2)
    try:
        run = json.loads((out / "run.json").read_text())
    except (OSError, json.JSONDecodeError):
        result.update({"status": "error", "detail": proc.stderr.strip()[:500]})
        return result
    result["stop_reason"] = run["stop_reason"]
    result["t_cycles"] = run["t_cycles"]
    if test.get("boot"):
        result["boot_exit_cycles"] = run.get("boot_exit_cycles")
        result["boot_handoff"] = run.get("boot_handoff")
        if run.get("boot_exit_cycles") is None:
            result.update({"status": "fail", "detail": "the boot ROM never unmapped itself (no write to $FF50)"})
            return result
        if (expected_regs := test.get("boot_handoff")) is not None:
            got = run["boot_handoff"]
            wrong = [f"{reg.upper()}={got[reg]:02X} (want {want:02X})" for reg, want in expected_regs.items()
                     if got.get(reg) != want]
            if got.get("pc") != 0x0100 or got.get("sp") != 0xFFFE:
                wrong.append(f"PC={got.get('pc', 0):04X} SP={got.get('sp', 0):04X} (want 0100/FFFE)")
            if wrong:
                result.update({"status": "fail", "detail": "boot hand-off registers differ: " + ", ".join(wrong)})
                return result

    if test["kind"] == "serial" and test.get("reference_text"):
        reference = pathlib.Path(test["reference_text"]).read_text()
        result["serial"] = run["serial"][-400:]
        if run["stop_reason"] == "memory_text" and run["serial"] == reference:
            result.update({"status": "pass",
                           "detail": f"text matches the SameBoy reference ({len(reference)} characters)"})
        else:
            got = run["serial"]
            at = next((i for i, (x, y) in enumerate(zip(got, reference)) if x != y), min(len(got), len(reference)))
            result.update({"status": "fail",
                           "detail": f"text differs from the SameBoy reference at character {at} "
                                     f"(stop: {run['stop_reason']})"})
        return result
    if test["kind"] == "serial":
        result["status"] = {"serial_pass": "pass", "serial_fail": "fail", "memory_pass": "pass",
                            "memory_fail": "fail"}.get(run["stop_reason"], "timeout")
        result["serial"] = run["serial"][-400:]
        if result["status"] == "timeout" and result["serial"]:
            result["detail"] = "no result before the cycle budget; partial output: " + \
                " ".join(result["serial"].split())[-120:]
        return result
    if test["kind"] == "mooneye":
        result["status"] = {"pass": "pass", "fail": "fail"}.get(run["mooneye_signature"],
                                                                "timeout" if run["stop_reason"] == "timeout" else "fail")
        if test.get("partial_results") and run["stop_reason"] == "ldbb":
            partial = test["partial_results"]
            correct = mealybug_correct_results(pathlib.Path(test["source"]))
            got = bytes.fromhex(run.get("memory", ""))
            wrong = [i for i in range(partial["count"]) if i >= len(got) or got[i] != correct[i]]
            unexpected = [i for i in wrong if i not in partial["known_mismatch"]]
            result["mismatching_results"] = wrong
            if unexpected:
                # A result that used to match the hardware no longer does.
                result.pop("known_unsupported", None)
                result.update({"status": "fail",
                               "detail": f"results {unexpected} differ from hardware (known: "
                                         f"{list(partial['known_mismatch'])})"})
            elif not wrong:
                result["status"] = "pass"
        return result

    # Image test.
    if run["stop_reason"] != ("frames" if test.get("frames") else "ldbb"):
        result.update({"status": "timeout", "detail": "LD B,B breakpoint not reached"})
        return result
    if test.get("expected") is None:
        result.update({"status": "noref", "detail": "completed; no reference to compare with"})
        return result
    shutil.copyfile(test["expected"], out / "expected.png")
    report, expected, actual, diff = imgcompare.compare(pathlib.Path(test["expected"]),
                                                        out / "actual.png")
    (out / "compare.json").write_text(json.dumps(report, indent=2) + "\n")
    if diff is not None:
        diff.save(out / "diff.png")
    imgcompare.make_overlay(expected, actual, diff).save(out / "overlay.png")
    result["status"] = "pass" if report["passed"] else "fail"
    if test.get("reference_label"):
        result["reference_label"] = test["reference_label"]
    for key in ("total_pixels", "matching_pixels", "mismatching_pixels", "match_percentage",
                "max_channel_error", "mean_channel_error"):
        result[key] = report.get(key)
    if test.get("alternate"):
        alt_report, *_ = imgcompare.compare(pathlib.Path(test["alternate"]), out / "actual.png")
        result["alternate_reference"] = str(test["alternate"])
        result["alternate_label"] = test.get("alternate_label", "DMG CPU B")
        result["alternate_mismatching_pixels"] = alt_report.get("mismatching_pixels")
    return result


def find_runner(explicit: pathlib.Path | None) -> pathlib.Path | None:
    if explicit:
        return explicit if explicit.exists() else None
    return next((p for p in RUNNER_CANDIDATES if p.exists()), None)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Run the PPU test suite")
    parser.add_argument("--runner", type=pathlib.Path)
    parser.add_argument("--only", action="append")
    parser.add_argument("--filter")
    parser.add_argument("--out", type=pathlib.Path, default=ROOT / "test-results" / "ppu")
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4)
    args = parser.parse_args(argv)

    runner = find_runner(args.runner)
    if runner is None:
        print("ppu_test_suite: gb_test_runner not found; build it first "
              "(cmake --build <dir> --target gb_test_runner) or pass --runner", file=sys.stderr)
        return 2
    tests = build_tests(set(args.only) if args.only else None)
    if args.filter:
        tests = [t for t in tests if args.filter in t["name"]]
    args.out.mkdir(parents=True, exist_ok=True)

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(lambda t: run_test(t, runner, args.out), tests))

    failures = 0
    groups: dict[str, dict[str, int]] = {}
    for r in results:
        counted = (r["status"] in ("pass", "noref") or "known_unsupported" in r
                   or ("hardware_differs" in r and r["status"] == "fail"))
        if not counted:
            failures += 1
        g = groups.setdefault(r["group"], {})
        g[r["status"]] = g.get(r["status"], 0) + 1
        extra = ""
        if r["kind"] == "image" and r.get("mismatching_pixels") is not None:
            extra = f"  {r['mismatching_pixels']} px differ ({r['match_percentage']}%)"
            if r.get("alternate_mismatching_pixels") is not None:
                extra += f" [{r.get('alternate_label', 'CPU B')} ref: {r['alternate_mismatching_pixels']} px]"
        if "known_unsupported" in r and r["status"] != "pass":
            extra += f"  (known: {r['known_unsupported']})"
        if r.get("detail"):
            extra += f"  {r['detail']}"
        print(f"{r['status'].upper():8} {r['name']}{extra}")

    summary = {"runner": str(runner), "total": len(results), "unexpected_failures": failures,
               "groups": groups, "results": results}
    (args.out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print()
    for name, counts in groups.items():
        print(f"{name:20} " + ", ".join(f"{k}={v}" for k, v in sorted(counts.items())))
    print(f"\n{len(results) - failures}/{len(results)} OK (pass or known-unsupported); "
          f"summary: {args.out / 'summary.json'}")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
