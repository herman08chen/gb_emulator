# Optimized CMake Release Build

## Goal
Provide a reproducible, portable-by-default Release configuration with maximum safe, supported compiler and linker optimizations for `gb_emulator`, while preserving Debug, tests, and emulation correctness.

## Standard workflow
```bash
cmake -S . -B cmake-build-release \
  -DCMAKE_BUILD_TYPE=Release \
  -DGB_ENABLE_CLANG_TIDY=OFF

cmake --build cmake-build-release -j
ctest --test-dir cmake-build-release --output-on-failure
```

Use `GB_ENABLE_CLANG_TIDY=OFF` for performance-focused builds (clang-tidy is a developer check; it slows compilation).

## Compiler optimizations
| Optimization | Status | Mechanism / flag |
|---|---|---|
| `-O3` | enabled | CMake `Release` default (`CMAKE_CXX_FLAGS_RELEASE` includes `-O3`) |
| `-DNDEBUG` | enabled | CMake `Release` default |
| LTO / IPO | enabled when supported | `CheckIPOSupported` + `CMAKE_INTERPROCEDURAL_OPTIMIZATION_{RELEASE,RELWITHDEBINFO,MINSIZEREL}`. GCC 15 verified: `-flto=auto -fno-fat-lto-objects` (compile+link). Disabled automatically if `GB_ENABLE_SANITIZERS=ON`. |
| Function inlining / loop / vector / IPCP / dead-code | enabled via `-O3`+LTO | Compiler-driven under `-O3` and IPO; no unsafe flags added (`-ffast-math` not used). |
| Function/data sections | enabled (Release-like) | `-ffunction-sections -fdata-sections` for linker GC. |
| Native architecture (`-march=native -mtune=native`) | **optional, default OFF** | `GB_ENABLE_NATIVE_OPTIMIZATIONS=ON` (Release only). Non-portable. |

## Linker optimizations
| Optimization | Status | Mechanism / flag |
|---|---|---|
| Link-Time Optimization | enabled when supported | IPO/LTO link flags from CMake. |
| Cross-TU IPO | enabled when supported | CMake IPO support. |
| Dead-section elimination | enabled (GNU/Clang, non-Debug) | `-Wl,--gc-sections` with `-ffunction-sections -fdata-sections`. |
| Identical Code Folding (ICF) | **probed, enabled only if supported** | `-Wl,--icf=safe` probe; added only on success. **Not supported** by bfd `/usr/bin/ld` in the verified environment (linker rejects `--icf=safe`). Supported by some `gold`/`lld` setups. |
| Fast/optimized linker selection | **optional, not required** | `GB_PREFER_FAST_LINKER=ON` prefers `mold`/`lld` when the compiler accepts `-fuse-ld=...`. None detected in verified environment; falls back to system linker. |
| Optimized release linking | enabled | Release flags + LTO + gc-sections. |

## Portability / safety
- Default Release is portable (no `-march=native`).
- No `-ffast-math` or unsafe FP optimizations.
- Debug configuration preserved; test executables keep existing `-UNDEBUG` compile option (project behavior).
- Sanitizers and max-performance LTO are separated (LTO disabled when sanitizers enabled).
- FetchContent SDL3 and all targets build under the same profile; `CheckIPOSupported`/probes avoid blind assumptions.

## Verified results (2026-11-07, Linux, GCC 15, bfd ld)
**Configure:** `cmake -S . -B cmake-build-release -DCMAKE_BUILD_TYPE=Release -DGB_ENABLE_CLANG_TIDY=OFF`  
Status: `IPO/LTO enabled for optimized configurations`.

**Actual compile command (from `compile_commands.json`):**
```text
/usr/bin/g++-15 -I.../implementation -O3 -DNDEBUG -std=c++20 -flto=auto -fno-fat-lto-objects -fdiagnostics-color=always -ffunction-sections -fdata-sections -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -o .../emulator.cpp.o -c .../emulator.cpp
```

**Actual link command (`CMakeFiles/gb_emulator.dir/link.txt`):**
```text
/usr/bin/g++-15 -O3 -DNDEBUG -flto=auto -fno-fat-lto-objects -Wl,--gc-sections ... -o gb_emulator ... libgb_core.a _deps/sdl3-build/libSDL3.so...
```

**Correctness (optimized Release):**
- CTest: **7/7 passed** (`ctest --test-dir cmake-build-release --output-on-failure`)
- Mooneye configured: **84/84 passed** (`python3 run_all_tests.py --only mooneye --binary ./cmake-build-release/gb_emulator`)
- Blargg configured: **35 pass, 23 unsupported, 0 fail** (`python3 run_all_tests.py --only rom --binary ./cmake-build-release/gb_emulator --jobs 2`)

## Unsupported / not enabled in verified environment
| Item | Reason |
|---|---|
| `--icf=safe` | bfd `/usr/bin/ld` does not support it (`unrecognized option '--icf=safe'`); probe correctly omitted it. |
| `mold`/`lld` auto-selection | Not installed; no required dependency added. |
| `-march=native` default | Intentionally OFF for portability. |

## Optional max local performance (non-portable)
```bash
cmake -S . -B cmake-build-release-native \
  -DCMAKE_BUILD_TYPE=Release \
  -DGB_ENABLE_CLANG_TIDY=OFF \
  -DGB_ENABLE_NATIVE_OPTIMIZATIONS=ON
cmake --build cmake-build-release-native -j
```
Binaries may not run on older/different CPUs. Re-verify tests after enabling.