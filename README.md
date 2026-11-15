# gb_emulator

Game Boy (DMG-oriented) emulator with CGB support.

## Release Build Instructions

### Optimized Release (production/performance)

```bash
cmake -S . -B cmake-build-release \
  -DCMAKE_BUILD_TYPE=Release \
  -DGB_ENABLE_CLANG_TIDY=OFF \
  -DCMAKE_CXX_COMPILER=g++-15
cmake --build cmake-build-release -j
```

**C++26 requirement:** The project uses C++26 features (`std::print`, `std::span`, `std::string_view`, etc.) and requires GCC 15+ or Clang 18+. Use `-DCMAKE_CXX_COMPILER=g++-15` (or `clang++-18+`) if your system's default compiler is older.

### Optimizations (Release-like configs)

Configured in `CMakeLists.txt` using CMake-native mechanisms where possible:
- **Compiler:** `-O3 -DNDEBUG` (CMake Release defaults), `-ffunction-sections -fdata-sections` (for linker GC), plus project warnings.

## Third-party dependencies

Runtime dependency:

- **SDL3** — window, input, and audio frontend: <https://github.com/libsdl-org/SDL>
  (pinned by `FetchContent` to commit `87f0e4a25fc5a4146cde74f6f6d934df36eba080`)

## Limitations

- **DMG-oriented.** CGB hardware is not fully implemented: CGB PPU/APU behavior, CGB double-speed mode, and CGB boot ROM are absent. CGB-only cartridges are rejected by the interactive path (exit code 4).
- **APU is initial and unvalidated.** The DMG APU model is not yet validated against the Blargg sound ROM suite, and CGB audio is unsupported. Sound ROMs are classified as unsupported rather than pass/fail.
- **PPU timing is approximate.** Some Mooneye PPU ROMs fail on direct invocation.
- **Memory timing is incomplete.** `halt_bug.gb` and the `mem_timing-2` suite time out, and STOP micro-stage behavior is under investigation.
- **OAM corruption** and MBC1/MBC2 hardware quirks beyond those listed are not implemented.

## License

MIT (or appropriate license)
