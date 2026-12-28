# Proposal

## Why

`region_from_exe` currently scans the rest of the PS-X EXE header
case-insensitively for short region substrings. That can match stray text or
lowercase homebrew markers instead of the documented PS-X EXE marker at offset
`0x4C`, where the three full Sony Computer Entertainment region strings are
defined (`ps1_docs/cdr/cdromfileformats/executables.md`).

## What Changes

- Match the PS-X EXE region marker at offset `0x4C` against the three exact
  full strings, case-sensitively:
  - `Sony Computer Entertainment Inc. for North America area`
  - `Sony Computer Entertainment Inc. for Japan area`
  - `Sony Computer Entertainment Inc. for Europe area`
- Return the caller's fallback when the header is short, zero-filled, lowercase,
  or contains marker text elsewhere in the header.
- Keep the existing console-region fallback precedence unchanged.
- Update the region helper comment and the `emulator/console-region` tests and
  spec delta.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `emulator/console-region`: specifies exact case-sensitive PS-X EXE marker
  matching at offset `0x4C`, with no match for stray or lowercase text.

## Impact

- `src/emulator/region.cpp` and `src/emulator/region.h`
- `src/tests/test_base.cpp` region-resolution checks
- Hardware reference: `ps1_docs/cdr/cdromfileformats/executables.md`
