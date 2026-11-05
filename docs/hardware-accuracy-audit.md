# Hardware accuracy and timing audit

## Baseline (before any source edits in this phase)

Build command: `cmake --build cmake-build-sdl -j4` — passed.
Unit tests: `ctest --test-dir cmake-build-sdl --output-on-failure` — 7/7 passed.
Target ROM command: `python3 test-roms/run_rom_tests.py --binary cmake-build-sdl/gb_emulator --rom test-roms/gb-test-roms/instr_timing/instr_timing.gb` — failed.
Recorded ROM output: `test-roms/results/instr_timing__instr_timing.txt`:

```
86:3-2 8E:3-2 C6:3-2 CE:3-2
Failed
```

The ROM README says it checks all instructions except HALT, STOP, and illegal
opcodes, using TIMA/TAC and reporting M-cycle counts. The first failures are
`ADD A,(HL)`, `ADC A,(HL)`, `ADD A,d8`, and `ADC A,d8`: each is measured at 3
M-cycles instead of 2. RGBDS's GBZ80 instruction reference lists the `(HL)` ADC
form as 2 cycles; the immediate ADD/ADC forms are also 2 cycles. (The reference
is linked in the final report.)

### Confirmed root cause, before source changes

All four opcodes dispatch to the shared `cpu_t::ADD<R>()` or `cpu_t::ADC<R>()`
handlers in `implementation/cpu.h`. Their immediate/`(HL)` compile-time branches
add `3` to `cycles_until_next_op`; register forms add `1`. The CPU scheduler
decrements this counter on the same M-cycle in which it dispatches the opcode
(`cpu_t::step()`, lines 68-107), then skips execution while it is nonzero. Thus
an added value of 3 places the next dispatch three M-cycles later, while the
documented duration is 2 M-cycles. Other 8-bit ALU handlers use `2` for these
operand forms, matching this scheduler convention. The mismatch is localized
timing metadata in the shared ADD/ADC handlers, not a global CPU clock or timer
frequency error.

The scheduler advances the bus and PPU once per T-cycle, then calls `cpu_t::step`
at each fourth T-cycle (`emulator_t::run_cycles`, lines 33-40). The timer is
advanced by `memory_bus_t::tick()` in that same per-T-cycle loop, so Blargg's
TIMA measurement sees the additional CPU machine cycle as the reported 3 vs 2.
This establishes the specific defect sufficiently to make a focused correction;
it does not establish that all memory accesses are placed on hardware bus phases.

## Hardware status

| Subsystem | Current evidence | Known failures / uncertainty |
|---|---|---|
| CPU semantics | CTest CPU tests pass. Full `cpu_instrs/cpu_instrs.gb` and individual cases 01–09 pass at the configured run; individual cases 10 and 11 pass when given 500M T-cycles. | No external single-step opcode oracle run. Default 50M budget was insufficient for cases 10 and 11; their first runner status was a cycle-limit, not an opcode failure. |
| CPU instruction duration | `instr_timing.gb` passes after fixing ADD/ADC operand cycle metadata; direct unit regressions cover the four failing opcodes. | Pass establishes instruction duration for the tested ROM, not bus-phase accuracy or complete CPU timing correctness. |
| CPU bus access timing | Cycle-visible stages are implemented for the listed memory, immediate, control-flow, stack, and interrupt operations. All four checked-in Blargg `mem_timing` ROMs passed after the change. | This is not yet a universal per-T-state microcode engine; remaining opcode families and exact interrupt acknowledge phases need broader validation. PPU mode restrictions are still approximate. |
| Timer | Unit tests cover divider increments, overflow/reload phase, DIV/TAC writes; Mooneye `timer/div_write.gb` passes. | Other timer edge races are not exhaustively ROM-validated. |
| Interrupts/HALT | Unit priority, EI delay and HALT bug tests pass; Blargg CPU instruction group 02-interrupts passes. | `interrupt_time` and `halt_bug` did not emit a completion marker within 500M T-cycles. Their outcome is inconclusive, not a pass. |
| OAM DMA | Unit tests cover delayed start, transfer length/restrictions, and restart. Mooneye `oam_dma_timing`, `oam_dma_start`, and `oam_dma_restart` pass. | CPU/PPU arbitration details and OAM corruption remain unverified; the Blargg OAM corruption group is unsupported. |
| PPU | Unit frame/mode smoke test passes. | Dot/FIFO accuracy, STAT edge cases, variable mode 3, raster effects not verified; renderer remains scanline-based. |
| Cartridge/MBC | Synthetic mapper edge tests pass. | Full mapper hardware ROM set not yet run. |
| APU | Unit/build coverage only. | Blargg sound ROMs not yet run here; behavior is approximate. |
| CGB | Cartridge flag parsing exists. | CGB hardware is unsupported; CGB ROM test results are not evidence of compatibility. |

## ROM inventory and execution

The checkout contains 58 Blargg ROM files: CPU instruction aggregate and 11
individual cases, `instr_timing`, interrupt timing, `halt_bug`, `mem_timing`
(aggregate and three individuals), `mem_timing-2` (aggregate and three singles),
DMG sound (aggregate and 12 singles), CGB sound (aggregate and 12 singles), and
OAM bug (aggregate and eight singles). The runner configuration contains one
entry for each Blargg ROM. At the initial inventory, Mooneye, Mealybug, and SameBoy were absent; an official Mooneye build was subsequently added as documented below. Mealybug and SameBoy remain unavailable.

After the ADD/ADC correction, the full configured suite was executed with:
`python3 test-roms/run_rom_tests.py --binary cmake-build-sdl/gb_emulator --jobs 4`.
Per-ROM statuses and serial tails are recorded in
`test-roms/results/results.json`; captured output is in `test-roms/results/`.
Summary from the runner: 11 pass, 4 fail, 21 cycle-limit timeouts, and 22
classified unsupported. The raw JSON records all of the latter 43 as executable
timeouts; the runner relabels the 13 CGB sound and 9 OAM bug results as
unsupported based on their configured `kind`. The 21 remaining cycle-limit
results must not be interpreted as passes; some are additional-budget cases,
some did not reach a serial result, and DMG sound/interrupt/HALT completion is
inconclusive.

Passes: all 10 CPU instruction ROMs that completed under the configured full
aggregate/individual run (aggregate plus individual 01–09), and
`instr_timing/instr_timing.gb`. The two CPU individuals 10 and 11 initially
reached their 50M-cycle limit. They were rerun directly with a 500M-cycle
budget and both passed. `cpu_instrs/cpu_instrs.gb` itself passed and reports all
11 groups as `ok`.

Failures with serial diagnostics:

| ROM | Exact reported discrepancy | Interpretation |
|---|---|---|
| `mem_timing/individual/01-read_timing.gb` | `F0:2-3 FA:2-4 CB 46:2-3 CB 4E:2-3 CB 56:2-3 CB 5E:2-3 CB 66:2-3 CB 6E:2-3 CB 76:2-3 CB 7E:2-3` | Read occurs earlier than documented for LDH/absolute/CB BIT memory forms. |
| `mem_timing/individual/02-write_timing.gb` | `36:2-3 E0:2-3 EA:2-4` | Writes occur earlier than documented for immediate-to-HL, LDH, and absolute stores. |
| `mem_timing/individual/03-modify_timing.gb` | `DEC/INC (HL): 0/0-2/3`; CB read-modify-write forms report `0/0-3/4` | The test could not determine either memory access phase for these operations (its documented `0` result means another timing problem prevented measurement). It does not isolate a specific timer bug. |
| `mem_timing/mem_timing.gb` | `01:01 02:01 03:01` | The three read/write/modify groups fail. |

This describes the original diagnosis before the cycle-visible CPU changes
recorded above. It explains why duration-only changes were insufficient; the
implementation now schedules the affected bus operations on later M-cycle
steps, and the target ROMs have passed. Other opcode families remain on legacy
instruction handlers and must not be inferred accurate from these results.

### Timer overflow reload boundary

Pan Docs' timer overflow diagram describes the reload and IF request one
M-cycle (four T-clocks) after the overflow; during the intervening phase TIMA
reads as zero. In `memory_bus_t::timer_tick()`, a falling edge calls
`timer_increment()`, which sets `timer_reload_delay_` to four, and the same
`timer_tick()` call then decremented that newly set delay. A new regression
`test_timer_overflow_reload_phase()` demonstrated that after three further
T-cycles TIMA had already reloaded, one T-cycle earlier than the documented
four-T-cycle interval. The timer now ages an already-pending reload before
processing the current divider edge, so the newly created delay survives four
complete subsequent T-cycles. The regression checks TIMA remains zero and IF
remains clear for the first three, then verifies TMA and IF on the fourth.
Reference:
[Pan Docs timer overflow behavior](https://gbdev.gg8.se/wiki/articles/Timer_Obscure_Behaviour).

After the timer fix, supplemental direct runs using
`/tmp/gb-release/gb_emulator <rom> --headless 500000000 --pass Passed --fail Failed`
passed
`cpu_instrs/individual/10-bit ops.gb` and
`cpu_instrs/individual/11-op a,(hl).gb`. The same budget ended with no completion
marker for `interrupt_time`, `halt_bug`, the four `mem_timing-2` ROMs, and the
DMG sound aggregate. These remain inconclusive. CGB sound and OAM bug are known
unsupported by the current hardware model and were not treated as passing.

## Work log

### Cycle-visible CPU bus transactions (current implementation milestone)

The confirmed `mem_timing` root cause was the instruction-at-once CPU path:
handlers performed immediate operand and data accesses during opcode dispatch,
then represented the remaining duration only as a delay counter. `cpu_t::step()`
now routes bus-active instruction families through machine-cycle stages. The
opcode fetch remains the dispatch-cycle read; subsequent immediate-byte reads,
data reads/writes, stack accesses, and control-flow stack writes execute on
later CPU M-cycle boundaries while the existing emulator loop continues to
advance the bus/timer and PPU at each T-cycle.

The staged families currently include `(HL)` loads/stores and ALU operations,
immediate loads and ALU operands, CB-prefixed operations, BC/DE/HL+/HL- loads,
high-memory and absolute accesses, `LD (a16),SP`, 16-bit immediate loads,
relative/absolute branches, calls/returns, stack operations, RST, STOP's second
byte, signed-SP arithmetic, and interrupt stack writes. All CPU-originated
instruction operand/data bus accesses found in `cpu.h` now use M-cycle stages;
register-only operations retain the compact instruction-handler path and their
internal cycles remain represented as waits. This remains an M-cycle-visible
model rather than a T-state CPU core: individual T-state phases are not modeled,
and interrupt acknowledge phases still need ROM-level timing validation.

Focused CTest regressions now inspect state after each CPU machine-cycle step:
immediate fetches, memory reads/writes, CB BIT flags, CB read-modify-write, and
high-byte-first stack writes. `tests/cpu_tests.cpp` exercises these directly.
After this change the following ROMs were executed and passed:

- `mem_timing/individual/01-read_timing.gb`
- `mem_timing/individual/02-write_timing.gb`
- `mem_timing/individual/03-modify_timing.gb`
- `mem_timing/mem_timing.gb`
- `instr_timing/instr_timing.gb`
- `cpu_instrs/individual/07-jr,jp,call,ret,rst.gb`
- `cpu_instrs/individual/11-op a,(hl).gb` (direct run with 500,000,000 T-cycles)

The first full Blargg run during development exposed `SUB (HL)` and `SBC (HL)`
leaving A unchanged in the new staged ALU path (`96` and `9E`). The implementation
was corrected to store their computed result, and the 11th CPU group then passed
at the larger budget. The same run exposed a repeated F8 phase; this was corrected
so `LD HL,SP+e8` fetches the offset on M2 and applies it on M3. The final full ROM
inventory was rerun after the CPU changes; the earlier intermediate full run is
not used as final validation.

References used for duration and instruction semantics:
[RGBDS GBZ80 instruction reference](https://rgbds.gbdev.io/docs/gbz80.7.html)
and [Pan Docs CPU instruction set](https://gbdev.io/pandocs/CPU_Instruction_Set.html).
The included Blargg `mem_timing` ROMs provide the actual bus-phase regression
evidence for the reported cases. Passing those ROMs validates those tested
instruction/access patterns only, not every bus transaction or all DMG hardware.

### Fix applied

`cpu_t::ADD<R>()` and `cpu_t::ADC<R>()` now assign two total M-cycles for
immediate and `(HL)` forms, matching the existing dispatch-cycle decrement
convention. Added `test_add_adc_operand_timing()` in `tests/cpu_tests.cpp`, which
asserts the duration of opcodes `86`, `8E`, `C6`, and `CE`. After the change,
the normal build passed, CTest passed 7/7, and `instr_timing.gb` passed.

`memory_bus_t::timer_tick()` now applies an existing overflow countdown before
detecting a new divider edge. Added a T-cycle regression that failed before
this source change and passes afterward. This verifies that the zero/reload
window lasts four full T-cycles for the tested DMG timer setup; it does not
cover writes to TIMA/TMA during the reload window or all divider/TAC phases.

### References and limits

- [EmuDev system resources](https://emudev.org/system_resources) is a directory
  of system references, not a detailed CPU specification.
- [RGBDS GBZ80 instruction reference](https://rgbds.gbdev.io/docs/gbz80.7.html)
  gives the ADD/ADC M-cycle tables (the `(HL)` and immediate forms are two
  cycles) and the expected BIT `[HL]` three-cycle behavior.
- The included Blargg ROM READMEs/source define the observed test methodology:
  `instr_timing` checks instruction duration using timer registers, while
  `mem_timing` measures bus read/write cycle positions using TIMA. This is
  project-local test evidence, not proof of untested hardware behavior.
- No DMG/CGB claim is made for unavailable suites. The checked-in suite includes
  DMG sound tests, but they did not reach completion here; CGB sound, OAM bug,
  and CGB hardware behavior remain unverified/unsupported.

## Final validation after the CPU and timer timing fixes

| Configuration/check | Command | Result |
|---|---|---|
| Release build with strict warnings | `cmake --build /tmp/gb-release -j4` | Passed; `GB_ENABLE_STRICT_WARNINGS=ON` (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow`). |
| Debug build with strict warnings | `cmake --build cmake-build-debug -j4` | Passed. |
| Debug CTest | `ctest --test-dir cmake-build-debug --output-on-failure` | 7/7 passed. |
| Release CTest | `ctest --test-dir /tmp/gb-release --output-on-failure` | 7/7 passed. |
| ASan/UBSan build | `cmake --build cmake-build-asan -j4` | Passed; `GB_ENABLE_SANITIZERS=ON`. |
| ASan/UBSan plus leak detection CTest | `ASAN_OPTIONS=detect_leaks=1 ctest --test-dir cmake-build-asan --output-on-failure` | 7/7 passed. |
| Changed-file formatting | `/tmp/llvm-tools/usr/lib/llvm-18/bin/clang-format --dry-run --Werror implementation/cpu.h implementation/memory_bus.cpp tests/cpu_tests.cpp tests/phase3_tests.cpp` | Passed. |
| Focused clang-tidy | `/tmp/llvm-tools/usr/lib/llvm-18/bin/clang-tidy -p cmake-build-debug --extra-arg-before=-isystem --extra-arg-before=/usr/lib/gcc/x86_64-linux-gnu/15/include implementation/cpu.cpp implementation/memory_bus.cpp tests/cpu_tests.cpp tests/phase3_tests.cpp` | Completed; no project diagnostics printed. |
| Full Blargg inventory | `python3 test-roms/run_rom_tests.py --binary cmake-build-debug/gb_emulator --jobs 4` | 11 pass, 4 fail, 21 cycle-limit timeouts, 22 configured unsupported; details in `test-roms/results/results.json`. |
| Targeted timing ROM | `python3 test-roms/run_rom_tests.py --binary cmake-build-debug/gb_emulator --rom test-roms/gb-test-roms/instr_timing/instr_timing.gb` | Passed in the post-fix full ROM run. |

The first focused clang-tidy invocation omitted GCC 15's internal include
directory and failed to find `stddef.h`; the command in the table adds that
compiler resource include directory and completed. It emitted a large count of
suppressed diagnostics from non-project headers and no project diagnostic. This
is a focused check of the modified CPU translation unit and CPU test, not a
claim that a fresh all-project clang-tidy run was performed in this phase.

## Validation after cycle-visible CPU changes (2026-11-05)

The full checked-in Blargg inventory was executed against the updated Debug
binary using:
`python3 test-roms/run_rom_tests.py --binary cmake-build-debug/gb_emulator --jobs 4`.
The runner reported **15 pass, 21 timeout, 22 unsupported**, with no ROM marked
failed. Raw `results.json` stores timeout for all 43 that did not emit a pass or
fail marker; the runner classifies 13 CGB sound and 9 OAM-bug ROMs as unsupported
from their configured `kind` rather than calling those tests passed.

The 15 passing ROMs are:

- `cpu_instrs/cpu_instrs.gb` (all 11 groups reported `ok`)
- `cpu_instrs/individual/01-special.gb`
- `cpu_instrs/individual/02-interrupts.gb`
- `cpu_instrs/individual/03-op sp,hl.gb`
- `cpu_instrs/individual/04-op r,imm.gb`
- `cpu_instrs/individual/05-op rp.gb`
- `cpu_instrs/individual/06-ld r,r.gb`
- `cpu_instrs/individual/07-jr,jp,call,ret,rst.gb`
- `cpu_instrs/individual/08-misc instrs.gb`
- `cpu_instrs/individual/09-op r,r.gb`
- `instr_timing/instr_timing.gb`
- `mem_timing/individual/01-read_timing.gb`
- `mem_timing/individual/02-write_timing.gb`
- `mem_timing/individual/03-modify_timing.gb`
- `mem_timing/mem_timing.gb`

The two CPU individual ROMs for groups 10 and 11 hit their configured 50M-T
cycle limit, but the aggregate CPU ROM completed all 11 groups and passed.
Group 11 was additionally run directly with a 500M-T budget and passed. The
following remain incomplete: `interrupt_time`, `halt_bug`, the four
`mem_timing-2` ROMs, all 13 DMG sound ROMs, CPU individual groups 10/11 at their
default per-ROM budget, 13 CGB sound ROMs, and 9 OAM-bug ROMs. No Mooneye,
Mealybug, or SameBoy ROMs are present in this checkout. The checked-in tests
therefore support improvements to the specified CPU and `mem_timing` cases but
do not establish full DMG timing, PPU correctness, APU conformance, or CGB
compatibility.

Fresh builds and tests after the last source edit:

| Check | Command | Result |
|---|---|---|
| Clean Debug strict-warning build | `cmake --build cmake-build-debug --clean-first -j4` | Passed; C++ project targets use `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow`. |
| Debug CTest | `ctest --test-dir cmake-build-debug --output-on-failure` | 7/7 passed. |
| Clean Release strict-warning build | `cmake --build /tmp/gb-release --clean-first -j4` | Passed; no compiler warnings/errors in `/tmp/gb-release-final.log`. |
| Release CTest | `ctest --test-dir /tmp/gb-release --output-on-failure` | 7/7 passed. |
| Clean ASan/UBSan build | `cmake --build cmake-build-asan --clean-first -j4` | Passed; no compiler warnings/errors in `/tmp/gb-asan-final.log`. |
| ASan/UBSan and leak check | `ASAN_OPTIONS=detect_leaks=1 ctest --test-dir cmake-build-asan --output-on-failure` | 7/7 passed. |
| Project C++ formatting | `/tmp/llvm-tools/usr/lib/llvm-18/bin/clang-format --dry-run --Werror $(rg --files -g '*.cpp' -g '*.h' -g '!cmake-build-*' -g '!build*' | sort)` | Passed for all listed project C++ files. |
| Configured clang-tidy | LLVM 18.1.3; `clang-tidy -p cmake-build-debug --extra-arg-before=-isystem --extra-arg-before=/usr/lib/gcc/x86_64-linux-gnu/15/include` followed by all 15 C++ translation units | Completed with no project diagnostics under `.clang-tidy`; 436,329 diagnostics were suppressed as non-user code and 42 by configured check filters. |

The project remains DMG-oriented. The current cycle-visible execution models
bus events at M-cycle boundaries; exact T-cycle phases, variable PPU pixel
fetching, OAM corruption, a fully validated APU, CGB VRAM/WRAM banking and CGB
PPU behavior remain unsupported or unverified.

## Remaining work, ordered by impact

1. Run `interrupt_time`, `halt_bug`, `mem_timing-2`, and DMG sound tests to
   completion with diagnostics that explain their missing serial markers.
2. Use a longer/adjusted headless protocol for tests that hit cycle limits; run
   interrupt timing, HALT bug, `mem_timing-2`, and DMG sound to completion where
   possible, and inspect serial output/ROM completion behavior before labeling
   them unsupported.
3. Add or obtain legally usable Mooneye and PPU timing/rendering suites, then
   validate DMG PPU/STAT/window behavior. No dedicated such suites are included
   in this checkout.
4. CGB CPU/PPU/APU banking and OAM corruption remain unsupported; separately
   scope and implement these only after DMG cycle/bus timing is reliable.

The final evidence supports corrected M-cycle placement for the tested CPU bus
operations, all checked-in `mem_timing` ROMs, the Blargg CPU aggregate, and
`instr_timing`. It does not establish per-T-state CPU accuracy, full DMG
accuracy, CGB accuracy, or APU conformance. The duplicated remaining-work items
above should be consolidated in a later documentation cleanup; their priority
is unchanged.

## Follow-up: cycle-staged CPU and OAM DMA revalidation

The current working tree uses M-cycle staging for CPU bus transactions (see the
work log above) and now delays an OAM DMA request by two M-cycles before the
first copy. Writes to FF46 remain accepted during an active transfer so a DMA
restart can be scheduled. `tests/phase3_tests.cpp` exercises delayed start,
transfer duration, restart, CPU access restrictions, and compile-time exception
contracts. After these changes, Debug CTest passed 7/7.

A Mooneye suite build with its included MIT license is present at
`test-roms/mooneye/mts-20260714-0944-31510e1`. In addition to the serial-based
Blargg runner, the CLI's opt-in `--mooneye` mode recognizes the Mooneye register
signature. Direct executions at the current build returned:

| ROM | Budget | Result |
|---|---:|---|
| `acceptance/timer/div_write.gb` | 20,000,000 T-cycles | pass |
| `acceptance/intr_timing.gb` | 20,000,000 T-cycles | pass |
| `acceptance/oam_dma_timing.gb` | 20,000,000 T-cycles | pass |
| `acceptance/oam_dma_start.gb` | 20,000,000 T-cycles | pass |
| `acceptance/oam_dma_restart.gb` | 20,000,000 T-cycles | pass |
| `acceptance/ld_hl_sp_e_timing.gb` | 200,000,000 T-cycles | timeout; no signature |
| `acceptance/add_sp_e_timing.gb` | 200,000,000 T-cycles | timeout; no signature |

The two timeouts do not establish a failure or a pass. They remain unresolved
and require instruction-level tracing or a known-good comparison. The five
passes above are direct executable results, not inferred from suite contents.
The final clean Debug/Release/sanitizer/static-analysis validation and complete Blargg rerun are recorded below.


## Final validation snapshot (2026-11-05)

The final source change in this phase was the PPU `noexcept` contract and its
compile-time assertion. After that change, clean-first Debug, Release, and
ASan/UBSan builds all completed with project strict warning flags; all three
CTest runs passed 7/7. A captured clean Debug build emitted no project-owned
C++ warning or error. It did emit two warnings in fetched SDL X11 C sources
(`SDL_x11toolkit.c` unused label `NOXRANDR`; `SDL_x11window.c` unused
`use_resize_sync` variable). These dependency warnings were left visible and not
suppressed. Leak detection was enabled for the sanitizer CTest
run. clang-format 18.1.3 verification passed across project C++ source/header
files. clang-tidy 18.1.3 completed across all 16 project-owned C++ translation
units using the GCC 15 include-path workaround; no actionable project warning
or error was printed. Its summary reported 436,298 generated warnings, all
suppressed from non-user code/check filters (436,256 non-user and 42 filtered).

The final complete Blargg run used
`python3 test-roms/run_rom_tests.py --binary cmake-build-debug/gb_emulator --jobs 4`
and executed all 58 configured ROMs: 15 passed, 21 timed out, and 22 were
classified unsupported by the runner. The 22 unsupported results are 13 CGB
sound cases and 9 OAM-bug cases. The 15 passes were `cpu_instrs/cpu_instrs.gb`,
CPU individuals 01–09, `instr_timing/instr_timing.gb`, `mem_timing/mem_timing.gb`,
and `mem_timing` individual 01-read, 02-write, and 03-modify. CPU individuals
10 and 11 timed out at the configured 50M-T-cycle budget but each passed when
rerun directly with 500M T-cycles. Timeouts are not passes. The remaining
non-unsupported timeouts are `interrupt_time`, `halt_bug`, four `mem_timing-2`
ROMs, and 13 DMG sound ROMs. Exact per-ROM output and serial tails are in
`test-roms/results/results.json` and corresponding `.txt` files.

A final selected Mooneye run using `--mooneye --headless 20000000` passed
`acceptance/timer/div_write.gb`, `acceptance/intr_timing.gb`,
`acceptance/oam_dma_timing.gb`, `acceptance/oam_dma_start.gb`, and
`acceptance/oam_dma_restart.gb`. `acceptance/ld_hl_sp_e_timing.gb` and
`acceptance/add_sp_e_timing.gb` each reached a 200M-T-cycle budget without a
Mooneye pass/fail signature; they remain inconclusive. No full Mooneye suite run was performed. The selected test run and outcomes are retained in `test-roms/results/mooneye/results.json` with per-ROM output files. Mealybug and SameBoy suites were not acquired or run.

### Validation commands

- `cmake --build cmake-build-debug --clean-first -j4 && ctest --test-dir cmake-build-debug --output-on-failure` — passed, 7/7.
- `cmake --build /tmp/gb-release --clean-first -j4 && ctest --test-dir /tmp/gb-release --output-on-failure` — passed, 7/7.
- `cmake --build cmake-build-asan --clean-first -j4 && ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 ctest --test-dir cmake-build-asan --output-on-failure` — passed, 7/7.
- `python3 test-roms/run_rom_tests.py --binary cmake-build-debug/gb_emulator --jobs 4` — 15 pass, 21 timeout, 22 unsupported.
- CPU individuals 10 and 11 were directly run with `--headless 500000000 --pass Passed --fail Failed` — both passed.
- `python3 test-roms/run_mooneye_tests.py --binary cmake-build-debug/gb_emulator` — selected Mooneye runner; writes `test-roms/results/mooneye/results.json` and per-ROM text logs. Signed-SP timing cases use 200M and may time out without a signature.
- `/tmp/llvm-tools/usr/lib/llvm-18/bin/clang-tidy -p cmake-build-debug --extra-arg-before=-isystem --extra-arg-before=/usr/lib/gcc/x86_64-linux-gnu/15/include implementation/apu.cpp implementation/cartridge.cpp implementation/cpu.cpp implementation/debugger.cpp implementation/emulator.cpp implementation/memory_bus.cpp implementation/ppu.cpp frontend_sdl.cpp main.cpp tests/cartridge_edge_tests.cpp tests/cpu_tests.cpp tests/emulator_tests.cpp tests/memory_edge_tests.cpp tests/memory_tests.cpp tests/phase3_tests.cpp tests/ppu_tests.cpp` — exit 0, no project diagnostics.
- `files=$(rg --files -g '*.cpp' -g '*.h' -g '!cmake-build-*' -g '!build*' | sort); /tmp/llvm-tools/usr/lib/llvm-18/bin/clang-format --dry-run --Werror $files` — passed.

### Remaining accuracy limits

The staged CPU is machine-cycle visible, not a complete T-state microcode core.
The signed-SP Mooneye cases have no result, `mem_timing-2`, interrupt/HALT
timing, and DMG sound tests time out. PPU rendering remains scanline-based with
approximate mode timing; CGB hardware is not implemented; APU behavior is
approximate; OAM corruption behavior is absent. These limitations preclude a
claim of general DMG compatibility or any CGB compatibility claim.
