# Tasks

## 1. Exact PS-X EXE region marker matching

- [x] 1.1 In `src/emulator/region.cpp`, replace the case-insensitive substring
  scan with exact case-sensitive prefix checks for the three full marker
  strings at offset `0x4C`; update the `region_from_exe` comment in
  `src/emulator/region.h` to describe the exact matching rule. Verify that
  exact North America, Japan, and Europe markers still resolve their regions.
- [x] 1.2 Update `test_region_from_exe` in `src/tests/test_base.cpp` so the
  lowercase marker falls back instead of matching, and add checks that marker
  text elsewhere in the header and marker text not starting at `0x4C` fall
  back. Verify with `cmake --build --preset x64-windows-rel` and
  `ctest --test-dir out/build/x64-windows -R slopstation_base --output-on-failure`.
