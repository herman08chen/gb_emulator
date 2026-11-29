# Game Boy Color (CGB) support

This document is the research log and implementation reference for the CGB
model: the hardware rules, their sources, the decisions taken where sources
disagree, the test results and the known inaccuracies. The DMG pipeline it
extends is described in [ppu.md](ppu.md).

## Sources

| Source | Revision | Used for |
| --- | --- | --- |
| Pan Docs (`test-roms/external/pandocs`) | `bff7a25` | Registers, palettes, VRAM DMA, power-up state, FIFO notes |
| cgb-acid2 (`test-roms/external/cgb-acid2`) | `04c6ca4` | Rendering acceptance test, reference image, failure images |
| Mealybug Tearoom tests, `expected/CPU CGB C`, `CPU CGB D` | `70e88fb` | Mid-mode-3 register write timing on CGB |
| Mealybug "Comprehensive Game Boy PPU Documentation" | same | CGB TILE_SEL bitplane glitch |
| Mooneye Test Suite (`misc/*-C`, `-cgb`, all-model acceptance) | mts-20260714 | Registers, interrupts, boot state |
| SameBoy (`test-roms/external/SameBoy`) | `ea667ad` | Cross-reference for undocumented behaviour, boot ROM palette tables |

SameBoy was used as a cross-reference, not as ground truth: where a hardware
reference image or test contradicted it, the hardware reference won (see
"Decisions" below).

## Hardware model

`hardware_model { dmg, cgb }` (memory_bus.h) is selected per reset by
`emulator_t::model_preference`: `automatic` (default) picks the CGB for
cartridges with header byte `$0143` bit 7 set, the DMG otherwise; `dmg` and
`cgb` force a model. The CLI tools take `--model auto|dmg|cgb`.

On CGB hardware, `memory_bus_t::cgb_mode()` distinguishes **CGB mode** from
**DMG compatibility mode** via KEY0 (`$FF4C`): compatibility mode when bit 2
or 3 is set (SameBoy: `cgb_mode = !(value & 0xC)`; Pan Docs documents bit 2).
KEY0 is writable only while a boot ROM is mapped and is not readable.

Without a boot ROM image the emulator reproduces the CGB boot ROM's hand-off
state:

* CPU: CGB mode `AF=$1180 BC=$0000 DE=$FF56 HL=$000D`; compatibility mode
  `A=$11 F=$80 B=title checksum (Nintendo licensee, else 0) C=0 DE=$0008
  HL=$007C` (`$991A` for checksums `$43`/`$58`) — Pan Docs power-up tables,
  checked by Mooneye `misc/boot_regs-cgb`.
* KEY0 = header byte (`$80`/`$C0`) or `$04`; OPRI 0 (CGB) / 1 (compat).
* Palette RAM: CGB mode all BG colours `$7FFF`; compatibility mode the
  compatibility palettes (below). BCPS/OCPS read `$C0/$40` (CGB) or
  `$C8/$D0` (compat), as left by the boot ROM's uploads.
* VRAM: logo tiles kept, tile map `$98A0-$99CF` cleared (the boot ROM clears
  it with GDMA), except for games the compatibility table flags for the DMG
  logo map. Bank 1 is zero, so compatibility mode sees attribute 0.
* SC `$7F`, DMA `$00`, OBP0/OBP1 `$00`.

### Compatibility palettes

`implementation/cgb_compat_palettes.h` ports the boot ROM's automatic
colourisation: Nintendo-licensee check (old licensee `$01`, or `$33` with
new licensee `"01"`), 8-bit sum of the 16 title bytes, linear search of the
checksum table (entries from index 65 also require the fourth title letter
to match), palette combination → OBJ0/OBJ1/BG palettes. Tables are taken
from SameBoy's free boot ROM (`BootROMs/cgb_boot.asm`), which Pan Docs cites
for this purpose. The default combination (BG `7FFF 1BEF 6180 0000`, OBJ
`7FFF 421F 1CF2 0000`) is confirmed independently by the Mealybug CGB
reference images, which were captured in compatibility mode. Manual palette
selection by button combination during the boot animation is not emulated.

## Memory bus

| Register | Behaviour |
| --- | --- |
| VBK `$FF4F` | Bit 0 selects the CPU's VRAM bank. Reads `$FE | bank`, also in compat mode (bank locked to 0) — Pan Docs, SameBoy, Mooneye `unused_hwio-C`. |
| SVBK `$FF70` | Bits 0-2; 0 maps bank 1. Reads `$F8 | value` as written. `$D000-$DFFF` and echo `$F000-$FDFF` show the selected bank. Compat mode: `$FF`, bank 1. |
| KEY1 `$FF4D` | Bit 7 current speed, bit 0 armed, bits 1-6 read 1. |
| BCPS/OCPS `$FF68/$FF6A` | Bit 7 auto-increment, bits 0-5 index, bit 6 reads 1. Accessible in compat mode too (SameBoy; Mooneye `unused_hwio-C` checks bit 6). |
| BCPD/OCPD `$FF69/$FF6B` | Data at the index. Blocked while the PPU reads palette RAM (mode 3): reads `$FF`, writes dropped, **auto-increment still happens on a blocked write**; reads never increment (Pan Docs). In compat mode after boot: inaccessible (see Decisions). |
| OPRI `$FF6C` | Bit 0: 0 = OAM-index priority, 1 = X priority. Writable only while the boot ROM is mapped (Pan Docs "to be verified", SameBoy). Reads `$FE | bit`. |
| HDMA1-5 `$FF51-$FF55` | See VRAM DMA. |
| RP `$FF56` | Stored; reads `$3E | (value & $C1)` — no IR signal is ever received. |
| `$FF72-$FF75` | `$FF72/73` R/W on CGB hardware, `$FF74` R/W in CGB mode, `$FF75` bits 4-6. |
| PCM12/PCM34 `$FF76/77` | The 4-bit digital outputs of channels 1/2 and 3/4 (new `apu_t::pcm`). |
| SC `$FF02` | Bit 1 selects the 32x serial clock in CGB mode; reads 1 in compat mode. |
| BANK `$FF50` | Reads `$FE | unmapped` on every model (SameBoy; fixes Mooneye `unused_hwio-GS` on DMG as well). |
| `$FEA0-$FEFF` | CGB-D style RAM (offsets from `$C0` alias `$F0-$FF`), blocked like OAM in modes 2/3. |

Other CGB bus differences: no OAM corruption bug; OAM DMA from `$E000+`
reads `$FF`; OAM writes are blocked from line dot 0 (dot 2 in double speed)
to mode 0, without the DMG's 4-dot gap after the OAM scan; VRAM reads are
blocked from STAT mode 3 (the DMG blocks 4 dots earlier).

### VRAM DMA (GDMA/HDMA)

* Source: HDMA1/2, low nibble ignored; sources `$8000-$9FFF` and `$E000+`
  read open bus (`$FF` here; SameBoy forces `$E000+` to `$F000+`).
* Destination: HDMA3/4, low nibble ignored; VRAM offset = bits 0-12 in the
  bank VBK selects *when each byte is written*. The 16-bit counter keeps bits
  13-15, so the transfer stops early only when it wraps to 0 (SameBoy; Pan
  Docs says an "overflow" stops it without specifying the register state).
* FF55 write bit 7 = 0 starts a general-purpose DMA; bit 7 = 1 an HBlank DMA.
  Writing bit 7 = 0 during an HBlank DMA stops it; FF55 then reads
  `$80 | remaining-1` (Pan Docs). Reads during a transfer return the
  remaining blocks − 1 with bit 7 clear; `$FF` when done.
* Timing: one byte every 2 dots in both speeds (16 bytes in 8 M-cycles at
  normal speed, 16 fast M-cycles in double speed — Pan Docs), plus a set-up
  of 4 dots (2 in double speed). The CPU is stalled for the whole run (the
  emulator does not clock `cpu_t::step` while `memory_bus_t::cpu_stalled()`);
  timer, serial and OAM DMA keep running. A GDMA of n blocks stalls the CPU
  for 4 + 32n dots.
* HBlank DMA: one block when STAT enters mode 0 on lines 0-143; started while
  STAT reads mode 0 (HBlank or LCD off) it copies one block at once. No block
  starts while the CPU is halted; a pending block runs when it wakes (Pan
  Docs, MagenTests).
* VRAM DMA writes ignore the CPU's mode 3 VRAM lock ("blindly attempts to
  copy", Pan Docs).

### Double speed

`STOP` with KEY1 bit 0 set toggles the speed instead of entering STOP mode,
clears KEY1, resets DIV and pauses the CPU for 2050 M-cycles during which DIV
does not count (Pan Docs). The emulator then runs two CPU-domain T-cycles
(CPU, timer, serial, OAM DMA) per dot; the PPU, APU, cartridge clock and VRAM
DMA stay in the dot domain. `run_cycles(n)` counts dots, so a frame is always
70224 dots.

## PPU

The CGB reuses the DMG pixel FIFO pipeline (docs/ppu.md). Additions:

* **Tile attributes**: the fetcher reads the tile index (bank 0) and the
  attribute byte (bank 1, same map address) in the same dot. Bits 0-2 select
  the BG palette, bit 3 the tile-data bank, bit 5 X flip (applied when the
  row enters the FIFO), bit 6 Y flip (row `7 - y`), bit 7 BG-to-OBJ priority;
  bit 4 is unused. Each BG FIFO entry carries colour, palette and priority.
  Outside CGB mode the attributes are not used.
* **Objects**: OAM bit 3 selects the tile bank and bits 0-2 the palette in
  CGB mode (bit 4 in compat mode). Objects are fetched in X order; at the FIFO
  merge an opaque pixel replaces an existing opaque one when OPRI = 0 and its
  OAM index is lower (CGB priority), otherwise the first fetched wins (X
  priority) — Pan Docs "Drawing priority", SameBoy `fifo_overlay_object_row`.
  The CGB fetches objects (and pays the fetch penalty) even with LCDC.1
  clear; LCDC.1 only hides them at the mixer (Pan Docs FIFO notes, SameBoy).
* **Mixing (CGB mode)**: LCDC.0 clear → objects always on top, BG still
  drawn. Otherwise an opaque object loses only against BG colours 1-3 whose
  attribute bit 7 or own OAM bit 7 is set. Colours come from palette RAM.
* **Compat mode**: DMG mixing (LCDC.0 blanks BG/window); BGP/OBP0/OBP1 shades
  index BG palette 0 / OBJ palettes 0-1.
* **Framebuffer**: `ppu_t::color_frame()` (RGB555) on CGB hardware.
  `frame()` keeps DMG shades (compat) or colour indices (CGB mode). Tools
  expand each 5-bit component with `(c << 3) | (c >> 2)` as cgb-acid2
  prescribes. No LCD colour correction is applied.
* **Removed DMG-only effects on CGB**: palette `old | new` access conflict,
  LCDC OBJ-enable abort/pixel-0 conflict, window late activation (WX =
  position + 6) and LCD desync, the colour-0 push when the window is
  disabled, the WX = 166 next-line trigger, the spurious STAT-write
  interrupt. Kept on CGB because the CGB captures show them: reaching WX
  again while the window is drawn inserts a colour-0 pixel
  (`m3_wx_4_change_sprites`; SameBoy limits this to WX = 0), and WX = 0 with
  a fine scroll costs a dot.
  WX = 166 still activates the window on CGB (SameBoy, unverified).
* **Register write latency (CGB)**: LCDC, SCX and SCY writes reach the
  pipeline 2 dots later than on the DMG; palette writes do not; the object
  fetcher sees LCDC.2 (OBJ size) one dot later still (3 dots). Each value is
  the only one that matches the Mealybug CPU CGB D images (SameBoy leaves
  the OBJ size sampling point open).
* **CGB D details**: the fetcher Y is latched at the tile index fetch (SCY
  writes between index and bitplane reads do not mix rows); the BG column is
  computed one pixel earlier outside object fetches (SameBoy); the TILE_SEL
  bitplane glitch (Matt Currie's research): clearing LCDC.4 on a bitplane
  read dot reads with the new tile-select address; setting it on a read dot
  substitutes a latched byte. The latch holds the bitplane-1 data of the
  most recently fetched object, or the byte on the PPU's VRAM data bus when
  TILE_SEL was last cleared (the old tile's bitplane-1 data if the clear
  hits a bitplane-1 read), whichever came last. This reproduces both
  `m3_lcdc_tile_sel_change` captures, including lines whose result depends
  on where the clear landed on the previous line. `ppu_t::cgb_rev` selects revision C
  behaviour instead (Y re-read, tile index as bitplane data).
* **Timing**: LY = LYC on line 153 compares 153 from line dot 1 until 0 is
  compared at dot 9, LY reads 0 from dot 6 and an invalid comparator keeps
  the previous flag (CGB-D/E, SameBoy); line 0 STAT goes from mode 1 straight
  to mode 2.
* **HALT wake-up**: a halted CGB samples IF/IE at the start of the machine
  cycle (right after the previous CPU step) and acts at its end; a halted DMG
  samples two T-cycles into the cycle (SameBoy `GB_cpu_run`). An interrupt
  raised in the first half of a machine cycle therefore wakes a CGB one
  cycle later than a DMG. This alone reproduces the CGB results of Mooneye
  `vblank_stat_intr-C` (mode 2 source seen one cycle before VBlank) and of
  `intr_1_2_timing-GS`, `hblank_ly_scx_timing-GS`, `di_timing-GS` and
  `halt_ime1_timing2-GS` (which real CGBs fail), while the all-model
  `intr_2_*` tests keep passing.
* **Palette RAM lock** follows the VRAM write lock window (mode 3).

## Decisions where sources disagree

| Topic | Sources | Decision |
| --- | --- | --- |
| BCPD/OCPD in compat mode | Pan Docs: "behaves normally, auto-increment disabled"; SameBoy: inaccessible after boot | Inaccessible. The Mealybug ROMs write a grey CGB palette yet the real-CGB captures show the boot ROM's palette. |
| WX = 0 fine-scroll stall | SameBoy: DMG only | Kept on CGB: `m3_window_timing_wx_0` matches the CGB C and D captures only with it. |
| HALT wake sampling | SameBoy: CGB samples at the machine-cycle start | SameBoy's model; all CGB Mooneye results then match hardware. (An earlier "no latch" attempt sampled at the cycle *end* and broke `intr_2_*`.) |
| VBK in compat mode | Pan Docs footnote: `$FF`; Pan Docs register text and SameBoy: `$FE` | `$FE` (Mooneye `unused_hwio-C`). |
| HDMA destination overflow | Pan Docs: stops; SameBoy: 16-bit counter | SameBoy's model. Unverified. |
| HDMA cancel readback | Pan Docs: remaining length; SameBoy: written length | Pan Docs. Unverified. |
| Speed switch pause | Pan Docs: 2050 M-cycles, DIV frozen; SameBoy: HALT-like ~131k CPU cycles, DIV runs, IRQ ends it | Pan Docs. Unverified. |

## Test results

`python3 run_tests.py` runs every stage (build, CTest, Python self-tests, all
ROM suites) and interprets Mooneye results against the hardware results in
each ROM's header. Run on the final tree (`python3 tools/ppu_test_suite.py`, artifacts in
`test-results/ppu/<test>/`: `actual.png`, `expected.png`, `diff.png`,
`overlay.png`, `compare.json`, `run.json`; summary `test-results/ppu/summary.json`).

| Group | Result |
| --- | --- |
| cgb-acid2 | **pass** — 23040/23040 pixels identical |
| cgb-mealybug (CPU CGB D refs) | all 20 ROMs with a real D capture pass (pixel-exact) |
| cgb-mealybug (CPU CGB C only) | 4 of 7 pass; 3 differ because they capture a documented C/D difference (D modelled; with `cgb_rev = c` `m3_scy_change2` matches) |
| cgb-mealybug (no reference) | 4 ROMs ship a placeholder image instead of a capture; run, not judged |
| cgb-mooneye (`misc/`) | pass: `boot_regs-cgb`, `unused_hwio-C`, `vblank_stat_intr-C`; not expected: `boot_div-cgbABCDE`, `boot_hwio-C` (exact boot-ROM DIV/I/O state), `-cgb0`, `-A` (other models) |
| cgb-mooneye-acceptance | matches hardware for all 75: every all-model test passes, and the 22 ROMs that real CGBs fail (per each ROM's "Verified results" header) fail here too |
| cgb-blargg | cpu_instrs, instr_timing, mem_timing, mem_timing-2, halt_bug pass; oam_bug fails as on real CGBs (no OAM bug) |
| DMG regression | unchanged: dmg-acid2, 24/24 Mealybug DMG, 19/19 Mooneye PPU, sprite_priority, 6/6 Blargg; Mooneye acceptance 44/56 (previously 43: `unused_hwio-GS` now passes) |
| Unit tests | 12/12 ctest targets, including the new `gb_cgb_tests` (16 tests) and cgb-acid2's 21 failure images as imgcompare negative controls |

## Known inaccuracies and unverified behaviour


* CGB revision: CGB D is modelled for revision-specific PPU glitches; other
  revisions differ (FEA0-FEFF, TILE_SEL, Y latch, line 153, palette write
  timing on CGB C).
* Double-speed PPU details (SameBoy: different end-of-mode-3 lock timing,
  LCDC two-stage writes, WY check alignment, STAT write quirk with old
  bit 3) are not modelled; no double-speed PPU timing reference was
  available. Speed switch duration/DIV behaviour follows Pan Docs and is
  unverified.
* The CGB's one-cycle STAT write effect (old bit 6) is not modelled.
* `cgb_wx_glitch` (SameBoy: fetch reads skipped when WX matches mid-fetch) is
  not modelled.
* The first line after LCD on uses DMG timing (SameBoy: VRAM stays readable
  until dot 83 at normal speed on CGB).
* Palette RAM lock follows the VRAM lock window; SameBoy locks 3 dots after
  STAT mode 3 and unlocks a few dots after mode 0.
* VRAM DMA: mode 3 PPU/DMA bus conflicts (SameBoy: revision-specific
  corruption, writes to the other bank) are not modelled; the GDMA starts
  immediately after the FF55 write rather than after the next opcode fetch;
  OAM DMA and VRAM DMA do not interact.
* PPU behaviour during STOP (black output, frozen locks) is not modelled.
* Wave RAM post-boot contents and other CGB APU differences are not
  modelled (PCM12/PCM34 are).
* Infrared reception is not emulated.
* Test ROMs that need building (Mealybug `hdma_timing-C`,
  `hdma_during_halt-C`, SameSuite) were not run: no RGBDS assembler was
  available in this environment, so the HDMA rules above are covered only by
  the unit tests.
