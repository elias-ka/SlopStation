#pragma once

#include "base.h"
#include "region.h"

// Disc media model. The image bytes are read-only file mappings; see
// disc.cpp for the cue and ISO paths.
//
// Sector numbering follows the PS1 convention: logical block address 0 is
// absolute MSF 00:02:00, so conversions add the 150-sector lead-in.
// ps1_docs/cdr/cdromformat.md
enum : u32 {
  DISC_MAX_TRACKS = 99,
  // Per-track rips give every track its own BIN file, and each FILE entry
  // must own at least one track, so the file table never needs to be larger
  // than the track table.
  DISC_MAX_FILES = DISC_MAX_TRACKS,
  DISC_SECTOR_SIZE = 2352,
  DISC_USER_DATA_SIZE = 2048,
  DISC_DATA_WINDOW_SIZE = 2340,
  DISC_LEAD_IN_SECTORS = 150,
  DISC_LBA_UNSET = 0xFFFFFFFFu,
};

inline constexpr iz DISC_TITLE_SIZE = 128;

using DiscRegion = ConsoleRegion;

enum class DiscTrackMode : u8 {
  Audio = 0,
  Mode1 = 1,
  Mode2 = 2,
};

struct DiscFile {
  FileMap map;
  u32 sector_size;
};

struct DiscTrack {
  u32 index0_lba;
  u32 start_lba; // INDEX 01
  u32 end_lba;   // exclusive
  u32 file_offset;
  u8 number;
  DiscTrackMode mode;
  u8 file_index;
};

struct Disc {
  DiscFile files[DISC_MAX_FILES];
  iz file_count;
  DiscTrack tracks[DISC_MAX_TRACKS];
  iz track_count;
  u32 lead_out_lba;
  DiscRegion region;
  bool present;
  char title[DISC_TITLE_SIZE];
  iz title_len;
};

// Packed BCD. 0x59 is decimal 59.
bool disc_bcd_valid(u8 value);
u8 disc_to_bcd(u8 value);
u8 disc_from_bcd(u8 value);

struct DiscMsf {
  u8 minute;
  u8 second;
  u8 frame;
};

// Absolute MSF includes the 150-sector lead-in: LBA 0 is 00:02:00.
bool disc_msf_to_lba(DiscMsf msf, u32* lba);
DiscMsf disc_lba_to_msf(u32 lba);

// Loads a .cue, .bin, or .iso image. Returns false and sets `error` to a
// static diagnostic string on failure; the disc is left empty.
[[nodiscard]] bool disc_load(Disc* disc, Str path, DiscRegion default_region,
                             Str* error);
bool disc_parse_cue(Disc* disc, Str text, Str directory,
                    DiscRegion default_region, Str* error);
void disc_unload(Disc* disc);

// Disc title from a CUE TITLE directive or the ISO9660 volume identifier.
Str disc_title(Disc const* disc);

// Index of the track containing `lba`, or -1 outside the disc.
iz disc_track_at(Disc const* disc, u32 lba);

// A sector in its 2352-byte form. `data_offset` locates the user data
// (24 for Mode 2 Form 1, 16 for Mode 1, 0 for audio) and `submode` is the
// Mode 2 subheader submode byte.
struct DiscSector {
  u8 raw[DISC_SECTOR_SIZE];
  u16 data_offset;
  u16 data_length;
  u8 mode;
  u8 submode;
};

bool disc_read_sector(Disc const* disc, u32 lba, DiscSector* out);

struct DiscPosition {
  u8 track; // BCD
  u8 index; // BCD
  DiscMsf relative;
  DiscMsf absolute;
};

// False at or beyond the lead-out.
bool disc_position(Disc const* disc, u32 lba, DiscPosition* out);

// Reads sector 4's license line and returns the fallback when it is absent.
DiscRegion disc_detect_region(Disc const* disc, DiscRegion fallback);
