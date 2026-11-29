# DMG PPU — design, timing model, research notes

> CGB hardware (tile attributes, VRAM banks, palette RAM, CGB priority and
> timing differences) extends this pipeline; see [cgb.md](cgb.md).

Implementation: `implementation/ppu.h`, `implementation/ppu.cpp`.
Target: original monochrome DMG (DMG-CPU, "blob" revision by default; see
[Revision-dependent behaviour](#revision-dependent-behaviour)). No CGB behaviour
is implemented.

## 1. What was replaced and why

The previous PPU rendered a whole scanline at the end of mode 3 and computed
the mode 3 length analytically when mode 2 ended (object penalties from a
closed-form formula, rounded down to a multiple of 4 dots to make
`intr_2_mode0_timing_sprites` pass). Its problems:

* register writes during mode 3 (palettes, SCX/SCY, LCDC, WX) had no effect on
  the line being drawn; every Mealybug Tearoom test failed;
* rendering errors visible in dmg-acid2 (1176 wrong pixels) and Mooneye
  `sprite_priority` (148 wrong pixels);
* no FIFO/fetcher, so window and object timing could not interact;
* no DMG access-conflict behaviour, no LY=153 behaviour, no post-boot VRAM.

Its CPU-observable STAT/LY/interrupt timing had been calibrated against the
Mooneye PPU tests; those measurements were kept as constraints (see §4).

## 2. Architecture

```
memory_bus_t ── register writes (queue) ──► ppu_t::receive_register_writes
     ▲   set_ppu_state / set_ppu_write_blocking (CPU access windows, OAM-bug row)
     │
ppu_t::tick()  (one dot)
  ├─ line/frame sequencing: LY, line 153, VBlank, LCD on/off, start-up line
  ├─ visible lines: OAM scan (1 entry / 2 dots, 10 objects, X-sorted)
  │                 mode 3 pixel pipeline (transfer_state)
  │                    window_check → object fetch → render_pixel → fetcher_dot
  └─ update_status(): STAT bits, LY=LYC, interrupt line (edge-triggered),
                      VRAM/OAM CPU access windows
```

* The PPU keeps its own copies of LCDC, SCX, SCY, BGP, OBP0/1, WY, WX. The
  bus stores CPU writes for CPU reads immediately and queues them; the PPU
  applies them with a per-register latency (§4.4).
* All mutable mode 3 state is one copyable `transfer_state`, so the pipeline
  can be run ahead on a copy (§4.3).
* Framebuffer: shades 0–3 after palette lookup, double-buffered; the front
  buffer is published at the start of VBlank. It is blank while the LCD is off
  and for the first frame after the LCD is switched on.

## 3. Pixel pipeline

Per mode 3 dot, in hardware order (SameBoy's DMG model, cross-checked with
Pan Docs "Pixel FIFO"):

1. **Window activation** (`window_check`): if the WY condition is latched and
   LCDC.5 set, the window starts when `WX == position + 7` (8-bit compare);
   DMG also activates when `WX == position + 6` and WX did not change this dot.
   WX = 0 activates during the junk phase (stall of 1 dot if SCX%8 ≠ 0).
   Activation clears the BG FIFO, resets the fetcher, increments the window
   line counter. Re-reaching WX later inserts one colour-0 pixel (DMG).
2. **Objects**: objects whose X has passed are dropped; the next object is
   fetched when `X == position + 8` (`0` during the junk phase). The fetch
   waits until the BG fetcher is in the second dot of its "data high" step
   with a non-empty FIFO, then 6 dots: attributes (OAM), low, high bitplane,
   merge into the object FIFO (existing opaque pixels win → lower X / lower
   OAM index wins). LCDC.2 is sampled at each bitplane read. Clearing LCDC.1
   during a fetch aborts it.
3. **Pixel output** (`render_pixel`): pops one BG and one object pixel. The FIFO
   starts with 8 junk pixels and position −16; the junk/fine-scroll phase ends
   when `position & 7 == SCX & 7` (SCX compared live), then positions −8..−1
   are discarded and 0..159 drawn. Mixing (DMG): LCDC.0 clear → BG colour 0;
   object pixel wins if opaque, LCDC.1 set and not (behind-BG and BG ≠ 0).
   Nothing is shifted out while an object at X = 0 is pending.
4. **BG/window fetcher** (`fetcher_dot`): tile number, data low, data high, 2
   dots each (address on the first dot, read on the second); push into an
   empty FIFO on the high read's dot or later. BG column =
   `((SCX + position + 8) / 8) & 31` (SCX at the moment of the fetch), row =
   `LY + SCY` sampled at each step. Window uses its own tile counter and line
   counter. DMG: with the window disabled, a push at the position where it
   would have started inserts a single colour-0 pixel.

Resulting mode 3 durations match Pan Docs: 172 + SCX%8 dots, +6 per window
start, +6..11 per object (exact Pan Docs "OBJ penalty algorithm"; only the
first X=0 object costs 11 — Mooneye `intr_2_mode0_timing_sprites` requires
2 objects at X=0 to cost 4 M-cycles). Unit test
`test_object_penalties_follow_pan_docs` checks 25 layouts × 3 SCX values.

## 4. Timing model

### 4.1 Clock and CPU access phase

Every T-cycle the emulator ticks the bus, then the PPU (one dot); after every
fourth T-cycle the CPU performs its whole machine cycle, including its single
bus access. Consequences:

* the CPU reads and writes the PPU only at **line dots 0, 4, 8, …** (the LCD is
  switched on by a CPU write, and line lengths are multiples of 4);
* a CPU read sees the state after that dot; a CPU write is visible to the PPU
  from the next dot (plus the register latency, §4.4).

On hardware, reads, writes and interrupt checks happen at different points
within the machine cycle, and a halted CPU samples interrupts at a different
point than a running one. Because this CPU core uses one instant, the PPU
places events at the dots that make every observation land in the correct
machine cycle. The model below is the result; every number in it is pinned by
at least one test ROM (changing it by one dot breaks a test).

### 4.2 Scanline schedule (line dot = dots since LY changed)

| Event | Dot | Notes |
|---|---|---|
| LY changes, mode 2 STAT interrupt (lines 1–143) | 0 | |
| mode 2 interrupt, line 0 | 1 | one dot later (SameBoy, Mealybug line-0 fix) |
| LY=LYC comparator invalid | 0 | lines 1–152 |
| STAT reads mode 2 | 4 | reads mode 0 at dot 0 |
| OAM scan, entry *i* | 3 + 2*i* | CPU OAM access blocked from dot 0 (row = dot/4 for the OAM bug) |
| VRAM reads blocked | 80 | OAM writes allowed 80–83, VRAM writes until 84 |
| STAT reads mode 3 | 84 | |
| pixel pipeline starts | 88 | "pipeline frame", see 4.3 |
| pixel *x* emitted | 96 + *x* + SCX%8 + stalls | |
| STAT reads mode 0 | last pixel − 2 (253 + SCX%8) | |
| mode 0 STAT interrupt | STAT mode 0 + 1 (254 + SCX%8) | |
| line ends | 456 | |

Line 144: VBlank interrupt and mode 1 source at dot 2, STAT reads mode 1 from
dot 4; the "mode 2 at VBlank" STAT edge at dot 455 of line 143 and at dot 2.
Line 153: LY reads 0 from dot 4; the comparator sees 153 on dots 3–4 and 0
from dot 9. Start-up line after LCD on: 452 dots, STAT mode 0 until mode 3 at
dot 80, mode 0 at 252, no OAM scan; the comparator lags 4 dots during the
start-up frame.

### 4.3 Pipeline lag and lookahead

The pixel pipeline runs 2 dots behind the schedule seen by CPU reads and
interrupts. Mode 0 must be visible to STAT reads 2 dots before the pipeline
emits its last pixel, so each dot near the end of the line the pipeline is
run ahead on a copy of `transfer_state` (≤ 2 dots, no side effects). The
prediction is exact unless a register write lands inside those 2 dots *and*
changes the remaining mode 3 duration (documented limitation).

### 4.4 Register writes (DMG access conflicts)

| Register | Visible to pipeline | Conflict behaviour |
|---|---|---|
| BGP, OBP0, OBP1 | next dot | first dot reads `old \| new` |
| LCDC | next dot (fetchers) | mixer/window/object-match see old value one more dot; WIN_EN reads `old & new` for activation; at pixel 0 BG_EN and a cleared OBJ_EN apply at once; clearing OBJ_EN during an object fetch applies at once and aborts it |
| SCX, SCY | next dot | — |
| WX, WY | 3rd dot | WX raises a 1-dot "just changed" flag |
| STAT | — | DMG quirk: acts as if 0xFF was written for one dot (spurious interrupt) |

### 4.5 CPU-side changes made for synchronisation

* `cpu_t::latch_halt_wakeup()`: a halted CPU samples IE&IF two T-cycles into
  the machine cycle (SameBoy's SM83 model). Required jointly by Mooneye
  (HALT-based) and Mealybug (NOP-slide) tests.
* Timer interrupt request moved two T-cycles before the TMA reload (invisible to
  a running CPU; keeps the timer/HALT Mooneye tests passing with the above).
* Post-boot VRAM: without a boot ROM, the bus now reproduces the logo tiles,
  ® glyph and tile map the DMG boot ROM leaves in VRAM (Mealybug tests use the
  ® tile as an object).

## 5. Memory access and DMA

CPU VRAM/OAM access windows as in §4.2 (published to the bus every dot). OAM
DMA owns OAM: the PPU reads 0xFF from OAM while DMA runs (Pan Docs), so the OAM
scan finds no objects. The OAM corruption bug uses the scanned row reported by
the PPU (Blargg `oam_bug` passes).

## 6. Revision-dependent behaviour

`ppu_t::revision` (default `dmg_revision::blob`) selects between the two DMG
references of the Mealybug tests:

* blob: BG_EN keeps the old value for the conflict dot; a window activated at
  `WX == position + 6` is drawn one column late.
* cpu_b: BG_EN reads `old | new`; the late window is drawn in place and the LCD
  desynchronises by one column (SameBoy's "LCD-PPU horizontal desync").

## 7. Verification

`python3 tools/ppu_test_suite.py` (after `tools/fetch_test_assets.sh`), or
`cmake --build <dir> --target ppu_test_suite`. Results in
`test-results/ppu/` (per test: `actual.png`, `expected.png`, `diff.png`,
`overlay.png`, `compare.json`, `run.json`; `summary.json`). Image comparison
is `tools/imgcompare.py`: exact equality, no tolerance, both images
normalised to 8-bit RGBA (greyscale replicated), no resizing.

## 8. Unverified behaviour and open questions

Not distinguished by any test ROM used here (implemented after SameBoy / Pan
Docs, may be wrong):

* LY=LYC comparator schedule (invalid at dot 0, line 153 timings).
* WY condition checked at dots 0 and 1 and on WY/LCDC writes (SameBoy checks
  on a 4-dot grid after writes).
* WX = 166 behaviour (window triggered for the next line), WX = 0 stall.
* OAM scan during DMA (reads 0xFF; SameBoy keeps stale bus values).
* Object/window fetch behaviour when LCDC.2/LCDC.5 change between scan and
  fetch beyond what the Mealybug tests cover.
* The start-up line performs no OAM scan (SameBoy); its pipeline timing is
  only constrained by Mooneye `lcdon_timing`.
* Pixel-0 rule for BG_EN is inferred from 4 pixels of
  `m3_lcdc_bg_en_change` (DMG-blob reference) only.
* The lookahead (§4.3) ignores register writes inside the final 2 dots.
* Serial interrupt phase was not adjusted like the timer (no test).
* The CPU-side phase compensations (§4.1, §4.5) are an approximation of
  sub-M-cycle CPU behaviour inside an emulator whose CPU accesses the bus once
  per machine cycle.

## 9. References consulted

* Pan Docs (gbdev/pandocs @ bff7a25): Rendering, Pixel FIFO, STAT, LCDC,
  Window, Accessing VRAM and OAM, OAM, OAM DMA, halt, Interrupts.
* dmg-acid2 (mattcurrie @ 8a98ce7): README, source, reference image.
* Mealybug Tearoom tests (mattcurrie @ 70e88fb): sources, DMG-blob / DMG-CPU B
  expected images, "comprehensive PPU documentation".
* Mooneye test suite (Gekkio @ 31510e1): PPU/OAM DMA/interrupt test sources.
* Blargg gb-test-roms (retrio @ c240dd7).
* SameBoy (LIJI32 @ ea667ad): `Core/display.c`, `Core/sm83_cpu.c`,
  `Core/memory.c` — used as a cross-reference for intra-PPU ordering, access
  conflicts and HALT sampling; not copied.
