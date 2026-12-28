# Design

## Context

See `proposal.md` - Why. `region_from_exe` in `src/emulator/region.cpp`
receives the loaded PS-X EXE bytes and a fallback region. The PS-X EXE header is
`0x800` bytes and the marker field starts at offset `0x4C`
(`ps1_docs/cdr/cdromfileformats/executables.md`).

## Goals / Non-Goals

**Goals:**

- Match only the three documented full marker strings at the start of the
  marker field, case-sensitively.
- Preserve the existing API, fallback chain, and region result enum.

**Non-Goals:**

- Changing disc license-area region detection or BIOS version detection.
- Adding a new console-region enum value for unknown markers.

## Decisions

Replace the case-insensitive substring scan with exact prefix comparisons of
the three full marker strings at offset `0x4C`. Because a PS-X EXE header is
only `0x800` bytes, the marker view is bounded to the remaining header bytes;
shorter headers and zero-filled markers fall back unchanged. `str_starts_with`
already performs exact case-sensitive `Str` prefix comparison, so no new helper
or allocation is needed.

## Risks / Trade-offs

- Homebrew headers with lowercase or custom markers no longer resolve a region
  from the header; they use the existing fallback chain (disc, BIOS, default).
  This matches the documented PS-X EXE marker format.
- Real disc games with the documented uppercase marker are unaffected.

## Migration Plan

No data migration. Rollback is restoring the previous substring scan; no
dependencies or persistent state change.

## Open Questions

None.
