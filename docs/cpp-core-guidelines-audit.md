# C++ Core Guidelines audit

Status: ongoing. This document records the current source inspection and does
not claim full compliance. The repository has no usable Git metadata: `.git` is
an empty directory and `git rev-parse` reports “not a git repository”. No prior
diff/history can be recovered; current files were preserved.

## Repository inventory and findings

| File(s) | Area / rules | Finding and disposition |
|---|---|---|
| `implementation/cpu.h`, `cpu.cpp` | CPU; I.2, C.12, F.16, ES.100, T. | CPU stores a non-null bus reference (fixed previously; constructor binds it to externally owned bus). Safe only while bus outlives CPU; `emulator_t` declaration order satisfies this. CPU arithmetic warning remediation uses widened ADC intermediate and explicit flag mask (fixed previously). Large inline implementation/opcode tables and duplicate dispatch assignments remain (deferred; broad extraction risks behavior and requires opcode regression oracle). |
| `implementation/memory_bus.h/.cpp` | Bus, timer, DMA, interrupt, input; C.2, I.2, F.20, ES.100, R. | Cartridge exclusive ownership uses `unique_ptr` (appropriate). APU and memory storage are value members (Rule of Zero). C-style callback is nullable but has no context/lifetime contract (deferred; unused in observed call sites; replace with explicit callback interface only when used). Timer/DMA/serial are combined with address decoding in bus (SRP concern, retained because splitting state risks scheduling changes). |
| `implementation/ppu.h/.cpp` | PPU; I.2, F.16, ES.100, Per. | PPU bus is a non-null reference (fixed previously); safe under emulator member order. Framebuffer is fixed `std::array`; no escaping view. Bulk scanline rendering and timing heuristic are hardware-accuracy debt, not a style fix. |
| `implementation/apu.h/.cpp` | APU/audio; C.2, F.20, Per. | Fixed-size channel/register state uses arrays; output vector is owned and returned by value (clear transfer contract). `take_samples()` swaps buffers; allocation may recur, but avoiding it requires an explicit reusable-buffer interface (deferred; frontend cadence and allocation cost not benchmarked). |
| `implementation/cartridge.h/.cpp` | Cartridge/MBC; C..2, C.35, C.67, R. | Polymorphic base has virtual destructor and factory returns `unique_ptr`. Concrete mapper subclasses and common base are private to the translation unit, appropriately hiding implementation. ROM/RAM vectors own storage. Save/load exceptions propagate; exact save sizes are validated before payload is read, with malformed-size regressions in `tests/cartridge_edge_tests.cpp` (fixed). |
| `implementation/emulator.h/.cpp` | Core/scheduler; C.2, I.2, F.20, R. | Member order `bus_`, `cpu_`, `ppu_` guarantees referenced bus lifetime. `run_options` uses owned strings and a `std::function`; callback can allocate but is test/frontend-facing, not per-cycle. `run_cycles` is a hot path and stays simple. |
| `implementation/debugger.h/.cpp` | Debugging; I.2, F.20, R. | Stores a non-null `emulator_t&`; constructor contract and lifetime are explicit. The debugger must not outlive the referenced emulator. History is bounded by limit; zero is valid and empties immediately. Debugger is not integrated and `step()` advances one T-cycle (functional design debt). |
| `frontend_sdl.h/.cpp` | Frontend/input/audio output; R.1, R.5, E. | SDL window/renderer/texture/audio stream use `unique_ptr` deleters; `sdl_session` calls `SDL_Quit()` during stack unwinding. Partial window/renderer/texture creation is safely released by local owners. Optional audio subsystem/device failure is still silent and audio output is not a correctness gate. Audio initialization failure is intentionally optional and silent (should expose status/log, deferred). Emulator reference and save path are non-owning/value parameters. |
| `main.cpp` | CLI/error propagation; E.4, F.16, ES. | Top-level catches `std::exception`; argument parsing uses `string_view` over argv safely. `stoull` exceptions become CLI errors. Headless/display policy is complex but localized. |
| `implementation/operands.h` | CPU operand types/templates; Enum.3, T. | Scoped enums and compile-time operand sizing. Header has inconsistent formatting and a stale author/date comment (format cleanup deferred until formatter is available). |
| `tests/*.cpp` (7 files) | Regression tests; I.?? | Seven test translation units are compiled with assertions enabled. They include opcode-stage, flags, timer reload, DMA timing/restart, save validation, mapper, and protocol checks, but do not constitute exhaustive opcode or hardware conformance suites. |
| `CMakeLists.txt`, `.clang-tidy`, `.clang-format` | Build/tooling; SF. | C++20, strict warning flags, and optional ASan/UBSan are configured. SDL is fetched from moving `main` (reproducibility debt). clang-tidy integration is conditional on tool presence. LLVM 18.1.3 clang-tidy and clang-format were subsequently made available under `/tmp/llvm-tools/usr/lib/llvm-18/bin` and executed; see final validation update. |

## Ownership and lifetime model

- `emulator_t` owns bus, CPU, and PPU by value. Declaration order ensures the
  bus is constructed before CPU/PPU and destroyed after them.
- CPU and PPU hold references to the bus. These are non-null, non-reseatable
  dependencies; copying/moving these components is not used by the emulator.
- `memory_bus_t` exclusively owns its cartridge with `std::unique_ptr`; APU
  and hardware memories are value-owned. No `shared_ptr` or owning raw pointer
  was found in the inspected declarations.
- SDL handles are RAII-owned; `sdl_session` pairs successful SDL initialization with `SDL_Quit()` during normal return and stack unwinding.
- Debugger stores an emulator reference because the dependency is mandatory; callers must ensure the emulator outlives the debugger.
- No `std::span` or persistent view into resizable storage was found in the
  public interfaces inspected. PPU framebuffer returns a const reference to a
  member with emulator lifetime; callers must not retain it past emulator.

## Tool availability and validation evidence

Initial checks found `llvm-config` 18.1.3 without PATH-visible formatter/analyzer binaries. Later, LLVM 18.1.3 tools were located under `/tmp/llvm-tools/usr/lib/llvm-18/bin` and actually executed (see final validation below).
Therefore no clang-tidy or clang-format execution is claimed.

Prior validated state: normal CMake build and 7/7 CTest tests passed; ASan/UBSan
build and 7/7 tests passed with `ASAN_OPTIONS=detect_leaks=0`. Strict project
warnings were previously reduced to zero; SDL dependency emitted its own two
warnings in a clean dependency rebuild. Following the CPU/PPU reference change,
normal build and 7/7 tests passed. This audit pass has not yet completed a fresh
sanitizer run.

## Remaining prioritized work

1. Change debugger's mandatory emulator pointer to reference.
2. Add SDL initialization RAII guard for exception paths.
3. Validate save-file lengths and corrupt data handling with tests.
4. Add CPU/timer/DMA/mapper and SDL resource-lifetime tests.
5. Pin SDL dependency to a release/commit and support an installed SDL package
   to make offline builds reproducible.
6. Obtain clang-tidy/clang-format through an approved package/toolchain path,
   run the configured checks, and record findings. Do not infer clean analysis
   from the configuration file.
7. Re-run normal, strict, ASan/UBSan builds/tests after remaining changes.

The guidelines are applied as design guidance rather than a mechanical ban:
fixed-width integer arithmetic and some compact dispatch machinery remain
appropriate to a hardware emulator when the arithmetic is explicit and
measured behavior is preserved (Per.1, Per.6, ES.100).

## 2026-11-05 continuation

- Downloaded LLVM 18.1.3 `clang-tidy` and `clang-format` packages using `apt-get download`; extracted under `/tmp/llvm-tools` without system installation.
- Applied clang-format to project C++ source and header files. Verification command: `/tmp/llvm-tools/usr/lib/llvm-18/bin/clang-format --dry-run --Werror ...`; passed.
- Ran project-only clang-tidy using the compilation database and GCC include path. It completed but emitted findings, so analysis is **not clean**. Relevant remaining diagnostics include APU decrement-in-condition clarity, conversion-width warnings, enum-size suggestions, and test fixture style/parameter warnings. The broad default checks were noisy; checks and findings need further classification.
- Save loading now validates exact file sizes before mutating RAM/RTC state. `tests/cartridge_edge_tests.cpp` tests empty, truncated, and oversized saves and verifies RAM remains unchanged after rejection.
- After these changes: clean normal build and CTest 7/7 passed; ASan/UBSan build and CTest 7/7 passed with `ASAN_OPTIONS=detect_leaks=0`. clang-format verification passed. Leak detection is not validated in this environment. Release build was not run.
- Git remains unavailable because `.git` is an empty directory. Snapshot: `/tmp/gb-emulator-pre-audit.tgz`.

## Priority follow-up: diagnostic classification and validation

Project-only command (third-party SDL C sources excluded by positional file regex):
`run-clang-tidy -clang-tidy-binary /tmp/llvm-tools/usr/lib/llvm-18/bin/clang-tidy -p cmake-build-sdl -extra-arg-before=-isystem -extra-arg-before=/usr/lib/gcc/x86_64-linux-gnu/15/include 'implementation/.*|tests/.*|main.cpp|frontend_sdl.cpp'`.
Final run exit status: 0; no emitted diagnostics under the configured focused check set.
The broad check set was separately enumerated. Categories retained/excluded in
`.clang-tidy`: enum-size is non-actionable for these compile-time dispatch enums
and may affect representation; adjacent same-type test fixture parameters are
local helpers; exception-escape is expected because test mains deliberately
allow assertion/fixture failures to fail the process; branch-clone reports
intentional equal cycle counts; misplaced-widening-cast was test iterator setup.
These check families are excluded narrowly by check name, not by file-wide
suppression. APU decrement-in-condition and timer reload decrement conditions
were rewritten as explicit state transitions. Integer multiplication widening
sites in frontend/APU/cartridge/PPU and test framebuffer sizing were made explicit.

After the final source edits: clean strict build in `cmake-build-sdl` passed and
all 7 CTests passed; ASan/UBSan build passed with leak detection enabled and all
7 tests passed; clang-format `--dry-run --Werror` passed. Release build was
configured at `/tmp/gb-release`, and all 7 Release CTests passed. Build log
`/tmp/release-build.log` was still being populated during the run; CTest
completion establishes all test executables were built and run.

## Final mandate verification (2026-11-05)

- Save-file missing-path detection now uses `std::filesystem::exists(path, error_code)` and propagates inspection errors rather than silently treating permission/filesystem failures as a missing save.
- Final source validation after that edit:
  - `cmake --build cmake-build-sdl --clean-first -j4` passed; no project warnings in `/tmp/mandate-normal.log` (SDL dependency excluded).
  - `ctest --test-dir cmake-build-sdl --output-on-failure`: 7/7 passed.
  - `cmake --build cmake-build-asan -j4` and `ASAN_OPTIONS=detect_leaks=1 ctest --test-dir cmake-build-asan --output-on-failure`: 7/7 passed, including leak detection in this run.
  - `cmake --build /tmp/gb-release -j4` and `ctest --test-dir /tmp/gb-release --output-on-failure`: 7/7 passed.
  - Project-only clang-tidy command with LLVM 18.1.3 and GCC-15 include path completed with exit 0 and no diagnostics under `.clang-tidy` configured checks.
  - clang-format 18.1.3 `--dry-run --Werror` over all project `.cpp`/`.h` files passed.
- The configured clang-tidy check set deliberately excludes `performance-enum-size`, `bugprone-easily-swappable-parameters`, `bugprone-exception-escape`, `bugprone-branch-clone`, and `bugprone-misplaced-widening-cast`, documented above as enum representation tradeoffs, local test-helper signatures, expected exception propagation in tests, intentional identical instruction cycle counts, and test iterator construction. This is a scoped check set, not a claim that all upstream checks are clean.
- At this earlier audit checkpoint, ROM suites had not been rerun. Later hardware ROM execution results and remaining accuracy limits are recorded in `docs/hardware-accuracy-audit.md`.

## Individually reviewed excluded clang-tidy checks (closure pass)

Each check was run independently with LLVM 18.1.3, project translation units
only, and the GCC 15 system include directory. Commands used the common prefix
`run-clang-tidy -clang-tidy-binary /tmp/llvm-tools/usr/lib/llvm-18/bin/clang-tidy -p cmake-build-sdl -checks='-*,$CHECK' -extra-arg-before=-isystem -extra-arg-before=/usr/lib/gcc/x86_64-linux-gnu/15/include 'implementation/.*|tests/.*|main.cpp|frontend_sdl.cpp'`.

- `performance-enum-size`: findings are for small scoped enums used as template
  operands/dispatch state (`r8`, `r16`, `cc`, immediate tags, `mem`, CPU reset
  mode, CB operation, run result). No arrays store these enum values and no
  per-element memory layout is affected. Explicit underlying types would alter
  conversion behavior and are not justified by a measured performance issue;
  retained as representation choices (Per.1, Per.6). Not a correctness defect.
- `bugprone-easily-swappable-parameters`: findings are private test-fixture ROM
  builders whose arguments mirror cartridge header byte order and are used only
  in local test files. They do not form production interfaces; retained as
  test helper APIs (F.2). No production call boundary is affected.
- `bugprone-exception-escape`: findings are test `main()` functions. Test
  exceptions intentionally escape so CTest reports process failure; catching
  them and returning success would mask failures. Retained by design (E.2).
- `bugprone-branch-clone`: the CPU LD compile-time dispatch has identical
  cycle counts in separate operand cases. The branches distinguish hardware
  addressing forms, not behavior; consolidating them risks obscuring operand
  semantics for no correctness/performance gain. Retained (F.2, Per.1).
- `bugprone-misplaced-widening-cast`: one test-only iterator offset casts an
  unsigned bank index to `ptrdiff_t` for vector iterator arithmetic. The bank
  count is bounded by the tiny synthetic fixture; no runtime safety issue was
  found. Retained with explicit bounded test data (ES.46).

Hardware ROM inventory: `test-roms/gb-test-roms` contains Blargg CPU instruction,
interrupt, instruction timing, memory timing, sound and OAM-bug ROMs. The runner
is `test-roms/run_rom_tests.py`; results/configuration exist. Mooneye, Mealybug,
SameBoy accuracy tests are not present in this checkout. This closure pass did
not execute hardware ROMs; therefore hardware behavior is unverified beyond the
seven CTest programs. DMG-only basic paths have unit coverage; CGB operation is
not implemented, and APU conformance is not established.

ROM spot-check executed with `python3 test-roms/run_rom_tests.py --binary cmake-build-sdl/gb_emulator --rom ...`:
`cpu_instrs/individual/01-special.gb` passed; `instr_timing/instr_timing.gb` failed.
The latter is consistent with known unresolved CPU/bus cycle-accuracy limitations.
No claim of overall CPU timing compliance is made. The ROM runner updated its
per-ROM result records under `test-roms/results/`.

## 2026-11-05 `noexcept` and exception-safety audit

This audit adds `noexcept` only where the full call path is bounded and
non-allocating, or uses standard operations whose allocator/element behavior is
non-throwing. Compile-time assertions in `tests/phase3_tests.cpp` pin the
important positive and negative guarantees.

### Newly non-throwing functions

| Area | Functions / contracts | Call-path evidence |
|---|---|---|
| CPU | Constructor, `reset`, register/cycle getters, `snapshot`, interrupt service, flag accessors, register/immediate/memory operand `read` and `write` helpers, PC advancement, arithmetic/bit helpers (`ADD`, `ADC`, `AND`, `CP`, `OR`, `XOR`, `SUB`, `SBC`, `INC`, `DEC`, rotates/shifts, `BIT`, `RES`, `SET`, `DAA`, `CPL`, `CCF`, `DI`, `EI`). | CPU value operations are fixed-width arithmetic. Bus operations used by these paths are now explicitly non-throwing; no formatting, allocation, or I/O occurs. `step()` remains potentially throwing because illegal opcodes produce a diagnostic exception. |
| Memory bus | Constructors, cartridge insertion, reset, read/write and 16-bit access, PPU access/state, timer/interrupt/joypad helpers, immutable state getters, serial callback setter, serial-output drain. | Storage access is bounded by the 16-bit address map; cartridge read/write dispatch and APU register access now have non-throwing contracts. Serial drain swaps `std::string` with its default allocator. `tick()` remains throwing because serial output and APU sample generation can allocate and callbacks may throw. |
| Cartridge | Virtual mapper `read`, `write`, `metadata`, and `tick`; bounded bank/RAM helpers and RTC tick helpers. | Mapper operations only access fixed arrays/vectors after bounds checks, change scalar mapper state, and do not allocate or perform I/O. Save/load and cartridge factories remain potentially throwing. |
| APU | `reset`, register `read`/`write`, channel output, frame-sequencer clock, and sample-buffer drain. | Register/channel operations are bounded scalar/array operations. Sample drain default-constructs and swaps vectors using `std::allocator`, whose default construction and swap are non-throwing. `tick()` remains potentially throwing because sample `push_back` may allocate. |
| PPU | Constructor, reset, frame/readiness accessors, `clear_frame_ready`, STAT update and interrupt request. | Reset and STAT paths use the non-throwing bus and fixed-size framebuffer. `tick()` and scanline rendering remain potentially throwing because rendering invokes the generic `std::sort` interface; no `noexcept` guarantee is imposed on that standard algorithm call path. |
| Emulator/debugger/SDL | Emulator constructor/reset and simple state/reference accessors; debugger stopped/history accessors; SDL session guard constructor/destructor and key mapping helper. | Construction/reset only initialize references and reset fixed state; emulator reset clears an existing string. The emulator's copy/move operations are deleted because CPU/PPU references would otherwise continue pointing at the old owned bus after a move. SDL cleanup calls the C `SDL_Quit` API and is explicitly non-throwing. Debugger `record`, `registers`, and `disassemble` remain throwing because streams and containers may allocate. |

### Deliberately potentially throwing

- `cpu_t::step()` and CB dispatch preserve runtime errors for unsupported/illegal
  opcodes. Marking them `noexcept` would turn useful diagnostics into
  `std::terminate`.
- `memory_bus_t::set_boot_rom`, cartridge file factories, save/load, and emulator
  ROM/save APIs validate input and report failures through exceptions.
- `memory_bus_t::tick`, `apu_t::tick`, `emulator_t::run_cycles`, and headless
  execution can allocate samples/serial output, invoke user callbacks, or
  propagate CPU errors.
- PPU `tick`/rendering is left potentially throwing because it calls
  `std::sort`; marking it `noexcept` would rely on an exception guarantee the
  generic algorithm interface does not declare.
- SDL/frontend and debugger formatting/resource APIs retain their existing
  error propagation. No move constructor/assignment declarations were added.

### Move and resource guarantees

`apu_t::take_samples()` and `memory_bus_t::take_audio_samples()` move sample
ownership through a local vector and swap; with the standard allocator this is
non-throwing. `memory_bus_t::insert_cartridge()` transfers its `unique_ptr`
without allocation; mapper destruction follows the explicitly non-throwing
base destructor contract. SDL `unique_ptr` wrappers retain standard
non-throwing destruction, and the session guard has an explicit `noexcept`
cleanup destructor. No SDL ownership or subsystem initialization behavior was
changed. Static assertions verify vector move construction is non-throwing and
that allocation/error-capable `tick()` and exception-reporting CPU `step()` are
not declared `noexcept`. Move-trait inspection found `emulator_t` was movable
despite its CPU and PPU retaining references to the source object's bus; its
copy and move operations are now deleted. Compile-time assertions prevent this
lifetime hazard from returning. `memory_bus_t` and `apu_t` remain nothrow
move-constructible value owners.

No conditional `noexcept` template declarations were needed: the non-throwing
templates operate on fixed-width operands and dispatch to the explicitly
non-throwing bus API. No custom move constructor or move assignment was added;
the sample-buffer transfer uses `std::vector` with its standard allocator.

### Validation for this audit

- `cmake --build cmake-build-debug -j4`: passed with strict warnings enabled.
- `cmake --build /tmp/gb-release -j4`: passed with strict warnings enabled.
- `cmake --build cmake-build-asan -j4`: passed with strict warnings and
  ASan/UBSan enabled. Four APU signed-conversion warnings appeared on the first
  build and were fixed by explicitly widening register bytes before frequency
  shifts/OR; final builds were warning-clean.
- Debug: `ctest --test-dir cmake-build-debug --output-on-failure` — 7/7 passed.
- Release: `ctest --test-dir /tmp/gb-release --output-on-failure` — 7/7 passed.
- Sanitizers/leaks: `ASAN_OPTIONS=detect_leaks=1 ctest --test-dir
  cmake-build-asan --output-on-failure` — 7/7 passed.
- Formatting: clang-format 18.1.3 `--dry-run --Werror` on all modified C++ files
  — passed.
- Analysis: clang-tidy 18.1.3 completed on the changed CPU, bus, APU, cartridge,
  PPU, emulator, debugger, frontend, and phase3-test translation units using the
  GCC 15 internal include path. No enabled project diagnostics were printed;
  248,366 diagnostics were suppressed as non-project headers and 34 by the
  configured check filters. This is a changed-translation-unit run, not a new
  all-project analysis claim.
- Compile-time assertions verify `read`, `write`, state snapshots, APU reset and
  sample draining are `noexcept`, while CPU `step`, bus `tick`, and APU `tick`
  remain potentially throwing. `std::vector<int16_t>` move construction is
  asserted non-throwing with the standard allocator; bus/APU nothrow moves and
  disabled emulator moves are also checked.

### Follow-up review during cycle-visible CPU work

The added private CPU stage helpers (`is_cycle_visible_instruction`, cycle
classification and condition evaluation, indexed register access, ALU helpers,
CB value transformation, and `execute_micro_stage`) are declared `noexcept`.
Their call paths contain only scalar/fixed-width operations, `advance_pc`, flag
helpers, and the already-`noexcept` `memory_bus_t::read`/`write` interfaces; the
CB register operation path applies the operation directly and does not call a
potentially throwing member-function pointer. CPU `step()` remains throwing for
illegal opcode diagnostics. The staged path does not allocate or invoke user
callbacks.

The pointed-to `memory_bus.cpp` interfaces were rechecked: bus `read`/`write`,
I/O access, timer, interrupt, joypad, and PPU-internal memory helpers already
have justified `noexcept` declarations. `memory_bus_t::tick()` deliberately
remains potentially throwing because serial completion appends to a string,
peripheral ticking can append audio samples, and the serial callback type does
not promise non-throwing invocation. `set_boot_rom` can allocate and rejects
invalid sizes; save/load and cartridge factories perform I/O and retain
exception propagation. No broad `noexcept` changes were made to these APIs.

This follow-up has not yet received the final full Debug/Release/sanitizer and
all-ROM validation; results in the earlier section predate the new CPU stage
implementation. See the hardware audit's cycle-visible work log for targeted
ROM evidence, and do not treat it as a final project-wide exception-safety
validation.

### `noexcept` review continuation — PPU path

The PPU call graph was rechecked before changing exception specifications.
`ppu_t::tick()` reads and writes only through `noexcept` internal bus APIs,
updates scalar state, and may call `render_scanline()`. Scanline rendering uses
fixed-size `std::array` storage and a local sprite record of scalar fields; the
`std::sort` comparator is explicitly `noexcept`, and record moves/swaps are
non-throwing. No allocation, callback, or I/O occurs. Accordingly,
`ppu_t::tick()` and `render_scanline()` are now declared and defined `noexcept`.
`tests/phase3_tests.cpp` adds a compile-time assertion for the public tick
contract. Debug build and all 7 CTest programs passed immediately after this
change.

No further `noexcept` changes were made in this pass: `memory_bus_t::tick()`
and `apu_t::tick()` may allocate while buffering output/samples; CPU `step()`
may throw for an illegal opcode; file, save, and resource creation interfaces
propagate errors. The existing scalar accessors and arithmetic helpers already
have non-throwing declarations.

### Final current-tree validation update (2026-11-05)

After adding `noexcept` to `ppu_t::tick()` and `render_scanline()`, clean-first
Debug and Release builds and a clean-first ASan/UBSan build completed with
strict warnings enabled for project C++ targets. CTest passed 7/7 in all three
configurations. A captured clean Debug build had no project-owned C++ warning
or error; it emitted two unsuppressed warnings from fetched SDL X11 C sources
(`SDL_x11toolkit.c`: unused `NOXRANDR` label; `SDL_x11window.c`: unused
`use_resize_sync` variable). The
ASan/UBSan run used `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1` and
`UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`; no sanitizer report occurred.

Clang-tidy 18.1.3 was run with the project compilation database over all 16
project C++ translation units (7 implementation `.cpp`, `main.cpp`,
`frontend_sdl.cpp`, and 7 test `.cpp` files), using the GCC 15 internal include
path workaround. Exit status was zero; no project diagnostic was printed. The
summary had 436,298 generated warning diagnostics, with 436,256 from non-user
headers and 42 suppressed by configured check filters. This is not a claim that
all upstream/system-header diagnostics were fixed. clang-format 18.1.3
`--dry-run --Werror` passed for all project `.cpp` and `.h` files.

Commands:

- `cmake --build cmake-build-debug --clean-first -j4 && ctest --test-dir cmake-build-debug --output-on-failure`
- `cmake --build /tmp/gb-release --clean-first -j4 && ctest --test-dir /tmp/gb-release --output-on-failure`
- `cmake --build cmake-build-asan --clean-first -j4 && ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 ctest --test-dir cmake-build-asan --output-on-failure`
- `/tmp/llvm-tools/usr/lib/llvm-18/bin/clang-tidy -p cmake-build-debug --extra-arg-before=-isystem --extra-arg-before=/usr/lib/gcc/x86_64-linux-gnu/15/include implementation/apu.cpp implementation/cartridge.cpp implementation/cpu.cpp implementation/debugger.cpp implementation/emulator.cpp implementation/memory_bus.cpp implementation/ppu.cpp frontend_sdl.cpp main.cpp tests/cartridge_edge_tests.cpp tests/cpu_tests.cpp tests/emulator_tests.cpp tests/memory_edge_tests.cpp tests/memory_tests.cpp tests/phase3_tests.cpp tests/ppu_tests.cpp`
- `files=$(rg --files -g '*.cpp' -g '*.h' -g '!cmake-build-*' -g '!build*' | sort); /tmp/llvm-tools/usr/lib/llvm-18/bin/clang-format --dry-run --Werror $files`

The exact final hardware-test and accuracy limitations are recorded in
`docs/hardware-accuracy-audit.md`; the seven CTest programs are not evidence of
complete hardware compatibility.
