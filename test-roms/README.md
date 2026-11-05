# Game Boy ROM test configurations

The downloaded ROMs live in `gb-test-roms/`. `rom-configurations.json` is the
single source of truth and contains exactly one budget and hardware category
for every `.gb` file. Regenerate it when the ROM collection changes with:

```sh
python3 test-roms/run_rom_tests.py --write-config-only
```

Run the complete suite with:

```sh
python3 test-roms/run_rom_tests.py --binary cmake-build-debug/gb_emulator
```

The runner rejects missing, duplicate, or stale ROM entries. Captured serial
output is written to `test-roms/results/`; the machine-readable summary is
`test-roms/results/results.json`.

The runner uses serial `Passed`/`Failed` markers where the ROM provides them.
The core includes an initial DMG APU implementation, but it has not been
validated against the sound ROM suite. CGB audio and OAM-corruption behavior
remain unsupported. Results retain the hardware category in the `kind` field
so failures can be interpreted separately from CPU regressions.
