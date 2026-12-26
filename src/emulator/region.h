#pragma once

#include "base.h"

// Size of the PS-X EXE header, including the marker and padding.
// ps1_docs/cdr/cdromfileformats/executables.md
inline constexpr iz EXE_HEADER_SIZE = 0x800;

// Console and media region. The PS-X EXE header marker and the CD-ROM license
// area each name one of these, and the machine presents one console region to
// software. The name avoids `Region`, which is the bus I/O map entry.
// ps1_docs/cdr/cdromfileformats/executables.md
// ps1_docs/cdr/cdromdrive.md (SCEA/SCEE/SCEI)
enum class ConsoleRegion : u8 {
  America,
  Europe,
  Japan,
};

// Resolves a console region from the PS-X EXE header marker at offset 0x4C.
// The marker must start with the exact case-sensitive ASCII string for North
// America, Japan, or Europe. Returns `fallback` when the header is short,
// zero-filled, or does not start with one of those markers.
// ps1_docs/cdr/cdromfileformats/executables.md
ConsoleRegion region_from_exe(Str exe_data, ConsoleRegion fallback);

// Resolves a console region from the BIOS version string's region letter at
// 0xBFC7FF32 (file offset 0x7FF32): `A`, `E`, or `J`. Returns `fallback` when
// the string or letter is missing.
// ps1_docs/kernelbios/versions.md
ConsoleRegion region_from_bios(Str bios_data, ConsoleRegion fallback);

// Diagnostic name for a region: "America", "Europe", or "Japan".
char const* region_name(ConsoleRegion region);

// Parses an option value ("auto", "america", "europe", or "japan",
// case-insensitive) and updates `region_set`; "auto" clears it.
[[nodiscard]] bool console_region_parse(Str text, ConsoleRegion* region,
                                        bool* region_set);
