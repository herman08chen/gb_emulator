#!/usr/bin/env bash
# Fetch the external PPU test assets used by tools/ppu_test_suite.py into
# test-roms/external/ (git-ignored). Revisions are pinned so results are
# reproducible. Safe to re-run: existing checkouts are left alone.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$ROOT/test-roms/external"
mkdir -p "$DEST"

clone() { # url dir revision
    local url=$1 dir=$2 rev=$3
    if [ ! -d "$DEST/$dir/.git" ]; then
        git clone --quiet "$url" "$DEST/$dir"
    fi
    git -C "$DEST/$dir" fetch --quiet --depth 1 origin "$rev" 2>/dev/null || true
    git -C "$DEST/$dir" -c advice.detachedHead=false checkout --quiet "$rev"
    # Submodules at the revisions the pinned commit records (Mealybug's
    # sources need mgblib).
    git -C "$DEST/$dir" submodule --quiet update --init --recursive
}

clone https://github.com/mattcurrie/dmg-acid2.git            dmg-acid2               8a98ce731f96dde032ffb22ec36dc985d78fdb18
clone https://github.com/mattcurrie/cgb-acid2.git            cgb-acid2               04c6ca40cf75b6a93513fe596de4ab797efaff97
clone https://github.com/mattcurrie/mealybug-tearoom-tests.git mealybug-tearoom-tests 70e88fb90b59d19dfbb9c3ac36c64105202bb1f4
clone https://github.com/Gekkio/mooneye-test-suite.git        mooneye-test-suite      31510e12eea6286d36eea060a6adde755e1067aa
clone https://github.com/retrio/gb-test-roms.git              gb-test-roms            c240dd7d700e5c0b00a7bbba52b53e4ee67b5f15
clone https://github.com/gbdev/pandocs.git                    pandocs                 bff7a2514dea5aecedf15dffea280d4f0d162a3d

# Prebuilt Mealybug Tearoom ROMs ship as a zip inside the repository.
if [ ! -f "$DEST/mealybug-roms/m3_bgp_change.gb" ]; then
    mkdir -p "$DEST/mealybug-roms"
    python3 -I -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' \
        "$DEST/mealybug-tearoom-tests/mealybug-tearoom-tests.zip" "$DEST/mealybug-roms"
fi

# dmg-acid2 release ROM (v1.0).
if [ ! -f "$DEST/dmg-acid2.gb" ]; then
    curl -sSfL -o "$DEST/dmg-acid2.gb" \
        https://github.com/mattcurrie/dmg-acid2/releases/download/v1.0/dmg-acid2.gb
fi

# cgb-acid2 release ROM (v1.1); the repository only has the source.
if [ ! -f "$DEST/cgb-acid2.gbc" ]; then
    curl -sSfL -o "$DEST/cgb-acid2.gbc" \
        https://github.com/mattcurrie/cgb-acid2/releases/download/v1.1/cgb-acid2.gbc
fi

# Prebuilt Mooneye ROMs (the source repository needs WLA-DX to build).
MTS=mts-20240926-1737-443f6e1
if [ ! -d "$DEST/$MTS" ] && [ ! -d "$ROOT/test-roms/mooneye/mts-20260714-0944-31510e1" ]; then
    curl -sSfL -o "$DEST/$MTS.tar.xz" "https://gekkio.fi/files/mooneye-test-suite/$MTS/$MTS.tar.xz"
    tar -C "$DEST" -xf "$DEST/$MTS.tar.xz"
fi
# Mealybug Tearoom's HDMA and MBC3 RTC tests ship only as source. Build them
# with a pinned RGBDS (0.5.2: the sources use the pre-0.6 "name: MACRO"
# syntax). An RGBDS on PATH is not used, since newer versions reject them.
RGBDS_VERSION=0.5.2
RGBDS_SHA256=d96bfa63d8a71b0eb3518fb0d98e7ac41bd45c2a83c4e677e73d48e3aca5b789
RGBDS="$DEST/rgbds-$RGBDS_VERSION"
BUILT="$DEST/mealybug-built"
if [ ! -f "$BUILT/mbc3_rtc.gb" ]; then
    if [ "$(uname -s)-$(uname -m)" != "Linux-x86_64" ]; then
        echo "note: skipping the Mealybug HDMA/MBC3 RTC ROMs (prebuilt RGBDS $RGBDS_VERSION is Linux x86_64 only);" \
             "build them with RGBDS $RGBDS_VERSION into $BUILT" >&2
    else
        if [ ! -x "$RGBDS/rgbasm" ]; then
            mkdir -p "$RGBDS"
            curl -sSfL -o "$RGBDS/rgbds.tar.xz" \
                "https://github.com/gbdev/rgbds/releases/download/v$RGBDS_VERSION/rgbds-$RGBDS_VERSION-linux-x86_64.tar.xz"
            echo "$RGBDS_SHA256  $RGBDS/rgbds.tar.xz" | sha256sum -c --quiet -
            tar -C "$RGBDS" -xf "$RGBDS/rgbds.tar.xz"
        fi
        mkdir -p "$BUILT"
        for src in dma/hdma_timing-C dma/hdma_during_halt-C mbc/mbc3_rtc; do
            name=$(basename "$src")
            (cd "$DEST/mealybug-tearoom-tests" &&
                "$RGBDS/rgbasm" -i mgblib/ -o "$BUILT/$name.o" "src/$src.asm" &&
                "$RGBDS/rgblink" -o "$BUILT/$name.gb" "$BUILT/$name.o" &&
                "$RGBDS/rgbfix" -v -p 255 "$BUILT/$name.gb")
        done
    fi
fi
echo "test assets ready in $DEST"
