#include "disc.h"

enum : u32 {
  DISC_FRAMES_PER_SECOND = 75,
  DISC_SECONDS_PER_MINUTE = 60,
  DISC_MAX_FRAME = 74,
  DISC_MAX_SECOND = 59,
  DISC_SECTOR_SIZE_2336 = 2336,
  DISC_MODE2_FORM2_DATA_SIZE = 2324,
  DISC_SECTOR_MODE1_DATA_OFFSET = 16,
  DISC_SECTOR_MODE2_DATA_OFFSET = 24,
  DISC_LBA_UNSET = 0xFFFFFFFFu,
  CUE_U32_MAX_DIGITS = 9,
  CUE_PATH_CAPACITY = 4096,
  ISO9660_PVD_LBA = 16,
  ISO9660_PVD_MIN_DATA = 72,
  ISO9660_VOLUME_ID_OFFSET = 40,
  ISO9660_VOLUME_ID_SIZE = 32,
  DISC_LICENSE_SECTOR_LBA = 4,
  DISC_LICENSE_TEXT_OFFSET = 0x20,
  DISC_LICENSE_PREFIX_LEN = 28,
  DISC_LICENSE_REGION_LEN = 4,
  DISC_SERIAL_LETTERS_MIN = 4,
  DISC_SERIAL_LETTERS_MAX = 5,
  DISC_SERIAL_DIGITS_MIN = 3,
  DISC_SERIAL_DIGITS_MAX = 5,
  DISC_MAX_TRACK_NUMBER = 99,
};

enum : u8 {
  DISC_BCD_BASE = 10,
  DISC_BCD_DIGIT_MAX = 9,
  DISC_SECTOR_HEADER_OFFSET = 12,
  DISC_SECTOR_MODE_OFFSET = 15,
  DISC_SECTOR_SUBMODE_OFFSET = 18,
  DISC_SYNC_FF_COUNT = 10,
  DISC_SUBMODE_FORM2 = 0x20,
  CUE_INDEX_PREGAP = 0,
  CUE_INDEX_TRACK_START = 1,
};

bool disc_bcd_valid(u8 value) {
  return (value & 0x0Fu) <= DISC_BCD_DIGIT_MAX &&
         (value >> 4) <= DISC_BCD_DIGIT_MAX;
}

u8 disc_to_bcd(u8 value) {
  return (u8)(((value / DISC_BCD_BASE) << 4) | (value % DISC_BCD_BASE));
}

u8 disc_from_bcd(u8 value) {
  return (u8)((value >> 4) * DISC_BCD_BASE + (value & 0x0Fu));
}

bool disc_msf_to_lba(DiscMsf msf, u32* lba) {
  DCHECK(lba);
  if (!disc_bcd_valid(msf.minute) || !disc_bcd_valid(msf.second) ||
      !disc_bcd_valid(msf.frame)) {
    return false;
  }

  u32 minute = disc_from_bcd(msf.minute);
  u32 second = disc_from_bcd(msf.second);
  u32 frame = disc_from_bcd(msf.frame);
  if (second > DISC_MAX_SECOND || frame > DISC_MAX_FRAME) {
    return false;
  }

  u32 sectors =
      (minute * DISC_SECONDS_PER_MINUTE + second) * DISC_FRAMES_PER_SECOND +
      frame;
  if (sectors < DISC_LEAD_IN_SECTORS) {
    return false;
  }
  *lba = sectors - DISC_LEAD_IN_SECTORS;
  return true;
}

static DiscMsf relative_msf(u32 sectors) {
  DiscMsf out{};
  out.frame = disc_to_bcd((u8)(sectors % DISC_FRAMES_PER_SECOND));
  sectors /= DISC_FRAMES_PER_SECOND;
  out.second = disc_to_bcd((u8)(sectors % DISC_SECONDS_PER_MINUTE));
  sectors /= DISC_SECONDS_PER_MINUTE;
  out.minute = disc_to_bcd((u8)sectors);
  return out;
}

DiscMsf disc_lba_to_msf(u32 lba) {
  return relative_msf(lba + DISC_LEAD_IN_SECTORS);
}

// Cue parsing -------------------------------------------------------------

static Str cue_token(Str* rest) {
  Str text = str_trim_left(*rest);
  if (text.len == 0) {
    *rest = {};
    return {};
  }

  if (text.data[0] == '"') {
    iz end = 1;
    while (end < text.len && text.data[end] != '"') {
      end++;
    }
    Str token{text.data + 1, end - 1};
    *rest =
        end < text.len ? Str{text.data + end + 1, text.len - end - 1} : Str{};
    return token;
  }

  iz end = 0;
  while (end < text.len && text.data[end] != ' ' && text.data[end] != '\t') {
    end++;
  }
  Str token{text.data, end};
  *rest = Str{text.data + end, text.len - end};
  return token;
}

static bool parse_u32(Str text, u32* out) {
  CHECK(out);
  if (text.len == 0 || text.len > (iz)CUE_U32_MAX_DIGITS) {
    return false;
  }
  u32 value = 0;
  for (iz i = 0; i < text.len; i++) {
    if (text.data[i] < '0' || text.data[i] > '9') {
      return false;
    }
    value = value * 10u + (u32)(text.data[i] - '0');
  }
  *out = value;
  return true;
}

// Cue times are MM:SS:FF relative to the start of the file, in binary.
static bool parse_cue_time(Str text, u32* out) {
  Cut first = str_cut(text, ':');
  Cut second = str_cut(first.tail, ':');
  if (!first.ok || !second.ok || second.tail.len == 0) {
    return false;
  }

  u32 minute = 0;
  u32 second_value = 0;
  u32 frame = 0;
  if (!parse_u32(first.head, &minute) ||
      !parse_u32(second.head, &second_value) ||
      !parse_u32(second.tail, &frame)) {
    return false;
  }
  if (second_value > DISC_MAX_SECOND || frame > DISC_MAX_FRAME) {
    return false;
  }
  u64 sectors =
      ((u64)minute * DISC_SECONDS_PER_MINUTE + second_value) *
          DISC_FRAMES_PER_SECOND +
      frame;
  if (sectors > 0xFFFFFFFFu) {
    return false;
  }
  *out = (u32)sectors;
  return true;
}

// Cumulative CUE LBA/gap additions are u32; reject wraps instead of loading a
// plausible but wrong track layout.
static bool cue_add_lba(u32 a, u32 b, u32 c, u32* out) {
  u64 const sum = (u64)a + (u64)b + (u64)c;
  if (sum > 0xFFFFFFFFu) {
    return false;
  }
  *out = (u32)sum;
  return true;
}

static bool cue_u64_to_u32(u64 value, u32* out) {
  if (value > 0xFFFFFFFFu) {
    return false;
  }
  *out = (u32)value;
  return true;
}

static bool path_separator(char c) { return c == '/' || c == '\\'; }

static Str path_directory(Str path) {
  iz cut = -1;
  for (iz i = 0; i < path.len; i++) {
    if (path_separator(path.data[i])) {
      cut = i;
    }
  }
  return cut < 0 ? Str{} : Str{path.data, cut};
}

static Str path_extension(Str path) {
  for (iz i = path.len - 1; i >= 0; i--) {
    if (path_separator(path.data[i])) {
      break;
    }
    if (path.data[i] == '.') {
      return Str{path.data + i + 1, path.len - i - 1};
    }
  }
  return {};
}

static bool join_path(char* out, iz capacity, Str directory, Str name) {
  iz length = 0;
  if (directory.len > 0) {
    if (directory.len + name.len + 2 > capacity) {
      return false;
    }
    mem_copy(out, directory.data, directory.len);
    length = directory.len;
    if (!path_separator(out[length - 1])) {
      out[length++] = '/';
    }
  }
  if (length + name.len + 1 > capacity) {
    return false;
  }
  mem_copy(out + length, name.data, name.len);
  out[length + name.len] = '\0';
  return true;
}

struct TrackModeSpec {
  char const* name;
  DiscTrackMode mode;
  u32 sector_size;
};

static constexpr TrackModeSpec TRACK_MODES[] = {
    {"AUDIO", DiscTrackMode::Audio, DISC_SECTOR_SIZE},
    {"MODE1/2352", DiscTrackMode::Mode1, DISC_SECTOR_SIZE},
    {"MODE2/2352", DiscTrackMode::Mode2, DISC_SECTOR_SIZE},
    {"MODE2/2336", DiscTrackMode::Mode2, DISC_SECTOR_SIZE_2336},
    {"MODE1/2048", DiscTrackMode::Mode1, DISC_USER_DATA_SIZE},
    {"MODE2/2048", DiscTrackMode::Mode2, DISC_USER_DATA_SIZE},
};

static bool parse_track_mode(Str text, DiscTrackMode* mode, u32* sector_size) {
  for (TrackModeSpec const& spec : TRACK_MODES) {
    if (str_equal_fold(text, str_from_cstr(spec.name))) {
      *mode = spec.mode;
      *sector_size = spec.sector_size;
      return true;
    }
  }
  return false;
}

// Trims NUL padding from fixed-width CUE/ISO9660 text fields.
static Str trim_padded_text(Str text) {
  for (iz i = 0; i < text.len; i++) {
    if (text.data[i] == '\0') {
      text.len = i;
      break;
    }
  }
  return str_trim(text);
}

// Copy a display title into the disc's fixed buffer, trimming the padding that
// CUE sheets and the ISO9660 volume identifier carry.
static void disc_set_title(Disc* disc, Str title) {
  if (title.len <= 0) {
    return;
  }
  title = trim_padded_text(title);
  if (title.len <= 0) {
    disc->title_len = 0;
    disc->title[0] = 0;
    return;
  }
  iz n =
      title.len < (iz)DISC_TITLE_SIZE - 1 ? title.len : (iz)DISC_TITLE_SIZE - 1;
  mem_copy(disc->title, title.data, n);
  disc->title[n] = 0;
  disc->title_len = n;
}

static void disc_clear(Disc* disc, DiscRegion default_region) {
  mem_zero(disc, (iz)sizeof(*disc));
  disc->region = default_region;
}

void disc_unload(Disc* disc) {
  CHECK(disc);
  for (iz i = 0; i < disc->file_count; i++) {
    file_unmap(&disc->files[i].map);
  }
  disc_clear(disc, disc->region);
}

static bool disc_parse_fail(Disc* disc, Str* error, char const* message) {
  *error = str_from_cstr(message);
  disc_unload(disc);
  return false;
}

bool disc_parse_cue(Disc* disc, Str text, Str directory,
                    DiscRegion default_region, Str* error) {
  CHECK(disc);
  CHECK(error);
  disc_clear(disc, default_region);
  *error = {};

  iz file_index = -1;
  u32 file_base_lba = 0;
  u32 file_sectors = 0;
  u32 file_sector_size = 0;
  u32 pregap_lba = 0;
  bool have_file = false;
  bool file_has_track = false;

  Str rest = text;
  while (rest.len > 0) {
    Cut line = str_cut(rest, '\n');
    rest = line.tail;
    Str line_text = str_trim(line.head);
    if (line_text.len == 0 || line_text.data[0] == '#') {
      continue;
    }

    Str cursor = line_text;
    Str keyword = cue_token(&cursor);
    if (str_equal_fold(keyword, "TITLE")) {
      // Disc-level title; per-track titles appear after a TRACK entry.
      if (disc->track_count == 0) {
        disc_set_title(disc, cue_token(&cursor));
      }
    } else if (str_equal_fold(keyword, "FILE")) {
      if (disc->file_count >= DISC_MAX_FILES) {
        return disc_parse_fail(disc, error, "cue: too many files");
      }
      if (have_file) {
        if (!file_has_track || file_sector_size == 0) {
          return disc_parse_fail(disc, error, "cue: file without a track");
        }
        if (!cue_u64_to_u32(
                disc->files[file_index].map.size / file_sector_size,
                &file_sectors) ||
            !cue_add_lba(file_base_lba, file_sectors, pregap_lba,
                         &file_base_lba)) {
          return disc_parse_fail(disc, error, "cue: LBA overflow");
        }
        pregap_lba = 0;
      }

      Str name = cue_token(&cursor);
      Str type = cue_token(&cursor);
      if (name.len == 0 || !str_equal_fold(type, "BINARY")) {
        return disc_parse_fail(disc, error, "cue: unsupported FILE entry");
      }

      char path[CUE_PATH_CAPACITY];
      if (!join_path(path, (iz)sizeof(path), directory, name)) {
        return disc_parse_fail(disc, error, "cue: file path too long");
      }

      DiscFile* file = &disc->files[disc->file_count];
      if (!file_map(str_from_cstr(path), &file->map)) {
        return disc_parse_fail(disc, error,
                               "cue: could not open referenced file");
      }
      file->sector_size = 0;
      file_index = disc->file_count++;
      file_sectors = 0;
      file_sector_size = 0;
      have_file = true;
      file_has_track = false;
    } else if (str_equal_fold(keyword, "TRACK")) {
      if (!have_file || file_index < 0) {
        return disc_parse_fail(disc, error, "cue: TRACK before FILE");
      }
      if (disc->track_count >= DISC_MAX_TRACKS) {
        return disc_parse_fail(disc, error, "cue: too many tracks");
      }

      Str number_text = cue_token(&cursor);
      Str mode_text = cue_token(&cursor);
      u32 number = 0;
      DiscTrackMode mode = DiscTrackMode::Mode2;
      u32 sector_size = 0;
      if (!parse_u32(number_text, &number) || number == 0 ||
          number > DISC_MAX_TRACK_NUMBER ||
          !parse_track_mode(mode_text, &mode, &sector_size)) {
        return disc_parse_fail(disc, error, "cue: unsupported TRACK entry");
      }

      if (file_sector_size == 0) {
        file_sector_size = sector_size;
        disc->files[file_index].sector_size = sector_size;
      } else if (file_sector_size != sector_size) {
        return disc_parse_fail(disc, error,
                               "cue: mixed sector sizes in one file");
      }

      DiscTrack* track = &disc->tracks[disc->track_count++];
      track->number = (u8)number;
      track->mode = mode;
      track->file_index = (u8)file_index;
      track->index0_lba = DISC_LBA_UNSET;
      track->start_lba = DISC_LBA_UNSET;
      track->file_offset = 0;
      file_has_track = true;
    } else if (str_equal_fold(keyword, "INDEX")) {
      if (disc->track_count == 0) {
        return disc_parse_fail(disc, error, "cue: INDEX before TRACK");
      }

      Str number_text = cue_token(&cursor);
      Str time_text = cue_token(&cursor);
      u32 number = 0;
      u32 cue_lba = 0;
      if (!parse_u32(number_text, &number) ||
          !parse_cue_time(time_text, &cue_lba)) {
        return disc_parse_fail(disc, error, "cue: invalid INDEX entry");
      }

      DiscTrack* track = &disc->tracks[disc->track_count - 1];
      if (file_sector_size == 0) {
        return disc_parse_fail(disc, error, "cue: INDEX before TRACK mode");
      }
      u64 offset = (u64)cue_lba * file_sector_size;
      if (offset > disc->files[track->file_index].map.size) {
        return disc_parse_fail(disc, error,
                               "cue: INDEX beyond the end of its file");
      }

      u32 lba = 0;
      if (!cue_add_lba(file_base_lba, pregap_lba, cue_lba, &lba)) {
        return disc_parse_fail(disc, error, "cue: LBA overflow");
      }
      if (number == CUE_INDEX_PREGAP) {
        track->index0_lba = lba;
      } else if (number == CUE_INDEX_TRACK_START) {
        u32 file_offset = 0;
        if (!cue_u64_to_u32(offset, &file_offset)) {
          return disc_parse_fail(disc, error, "cue: file offset too large");
        }
        track->start_lba = lba;
        track->file_offset = file_offset;
        if (track->index0_lba == DISC_LBA_UNSET) {
          track->index0_lba = lba;
        }
      }
    } else if (str_equal_fold(keyword, "PREGAP") ||
               str_equal_fold(keyword, "POSTGAP")) {
      if (!have_file || !file_has_track) {
        return disc_parse_fail(disc, error,
                               "cue: PREGAP/POSTGAP before TRACK");
      }
      // A postgap only extends the disc; neither gap carries file data.
      Str time_text = cue_token(&cursor);
      u32 length = 0;
      if (!parse_cue_time(time_text, &length)) {
        return disc_parse_fail(disc, error, "cue: invalid gap entry");
      }
      if (!cue_add_lba(pregap_lba, length, 0, &pregap_lba)) {
        return disc_parse_fail(disc, error, "cue: LBA overflow");
      }
    }
  }

  if (!have_file || disc->track_count == 0) {
    return disc_parse_fail(disc, error, "cue: no tracks");
  }

  if (file_sector_size == 0 || !file_has_track) {
    return disc_parse_fail(disc, error, "cue: file without a track");
  }

  if (!cue_u64_to_u32(
          disc->files[disc->file_count - 1].map.size / file_sector_size,
          &file_sectors) ||
      !cue_add_lba(file_base_lba, file_sectors, pregap_lba,
                   &disc->lead_out_lba)) {
    return disc_parse_fail(disc, error, "cue: LBA overflow");
  }

  for (iz i = 0; i < disc->track_count; i++) {
    DiscTrack* track = &disc->tracks[i];
    if (track->start_lba == DISC_LBA_UNSET) {
      return disc_parse_fail(disc, error, "cue: track without INDEX 01");
    }
    if (track->index0_lba == DISC_LBA_UNSET) {
      track->index0_lba = track->start_lba;
    }
  }

  for (iz i = 0; i < disc->track_count; i++) {
    DiscTrack* track = &disc->tracks[i];
    u32 end = i + 1 < disc->track_count ? disc->tracks[i + 1].index0_lba
                                        : disc->lead_out_lba;
    // A track cannot read past the file that holds its sectors. Per-track
    // rips give each track its own file with an INDEX 00 pregap, so the
    // next track's INDEX 01 lies 150 sectors past the end of this file.
    DiscFile const* file = &disc->files[track->file_index];
    if (file->sector_size != 0 && track->file_offset <= file->map.size) {
      u32 remaining = 0;
      u32 clamped_end = 0;
      if (!cue_u64_to_u32(
              (file->map.size - track->file_offset) / file->sector_size,
              &remaining) ||
          !cue_add_lba(track->start_lba, remaining, 0, &clamped_end)) {
        return disc_parse_fail(disc, error, "cue: LBA overflow");
      }
      if (clamped_end < end) {
        end = clamped_end;
      }
    }
    if (end <= track->start_lba) {
      return disc_parse_fail(disc, error, "cue: empty or out-of-order track");
    }
    track->end_lba = end;
  }

  disc->present = true;
  disc->region = disc_detect_region(disc, default_region);
  return true;
}

// A disc serial such as SCUS-94900, or a packed boot name such as RAYEU145F,
// is an ID, not a game name. The ISO volume identifier often holds one, while
// the CUE/image file stem holds the name.
static bool disc_title_is_serial(Str title) {
  title = str_trim(title);
  iz i = 0;
  iz letters = 0;
  while (i < title.len && title.data[i] >= 'A' && title.data[i] <= 'Z') {
    i++;
    letters++;
  }
  if (letters < DISC_SERIAL_LETTERS_MIN || letters > DISC_SERIAL_LETTERS_MAX) {
    return false;
  }
  if (i < title.len && (title.data[i] == '-' || title.data[i] == '_')) {
    i++;
  }
  iz digits = 0;
  while (i < title.len && title.data[i] >= '0' && title.data[i] <= '9') {
    i++;
    digits++;
  }
  if (digits < DISC_SERIAL_DIGITS_MIN || digits > DISC_SERIAL_DIGITS_MAX) {
    return false;
  }
  if (i < title.len && title.data[i] >= 'A' && title.data[i] <= 'Z') {
    i++;
  }
  return i == title.len;
}

// Reads the ISO9660 primary volume identifier into `buffer`.
static Str disc_volume_title(Disc const* disc, char* buffer, iz capacity) {
  buffer[0] = 0;
  DiscSector sector;
  if (!disc_read_sector(disc, ISO9660_PVD_LBA, &sector)) {
    return {};
  }
  if (sector.data_length < ISO9660_PVD_MIN_DATA) {
    return {};
  }
  u8 const* pvd = sector.raw + sector.data_offset;
  if (memcmp(pvd + 1, "CD001", 5) != 0) {
    return {};
  }
  Str raw((char const*)(pvd + ISO9660_VOLUME_ID_OFFSET),
          ISO9660_VOLUME_ID_SIZE);
  raw = trim_padded_text(raw);
  iz n = raw.len < capacity - 1 ? raw.len : capacity - 1;
  mem_copy(buffer, raw.data, n);
  buffer[n] = 0;
  return {buffer, n};
}

// CUE TITLE wins. Otherwise a real volume title wins; a serial-like volume ID
// loses to the image file stem. This keeps "Crash Bandicoot (USA)" instead of
// "SCUS-94900".
static void disc_resolve_title(Disc* disc, Str path) {
  if (disc->title_len > 0) {
    return;
  }
  char volume_buffer[DISC_TITLE_SIZE];
  Str volume =
      disc_volume_title(disc, volume_buffer, (iz)sizeof(volume_buffer));
  Str path_title = path_stem(path);
  if (volume.len > 0 && !disc_title_is_serial(volume)) {
    disc_set_title(disc, volume);
  } else if (path_title.len > 0) {
    disc_set_title(disc, path_title);
  } else if (volume.len > 0) {
    disc_set_title(disc, volume);
  }
}

static bool disc_load_raw(Disc* disc, Str path, Str extension,
                          DiscRegion default_region, Str* error) {
  // A plain .iso is a Mode 1 user-data image; a raw image carries its own
  // sector headers. ps1_docs/cdr/cdromformat.md
  bool const user_data_image = str_equal_fold(extension, "iso");
  u32 const sector_size =
      user_data_image ? DISC_USER_DATA_SIZE : DISC_SECTOR_SIZE;

  DiscFile* file = &disc->files[0];
  if (!file_map(path, &file->map)) {
    *error = "could not open disc image";
    return false;
  }
  file->sector_size = sector_size;
  disc->file_count = 1;

  DiscTrack* track = &disc->tracks[0];
  track->number = 1;
  track->mode = user_data_image ? DiscTrackMode::Mode1 : DiscTrackMode::Mode2;
  track->file_index = 0;
  track->start_lba = 0;
  track->index0_lba = 0;
  track->end_lba = (u32)(file->map.size / sector_size);
  if (track->end_lba == 0) {
    disc_unload(disc);
    *error = "disc image has no sectors";
    return false;
  }
  disc->track_count = 1;

  disc->lead_out_lba = track->end_lba;
  disc->present = true;
  disc->region = disc_detect_region(disc, default_region);
  disc_resolve_title(disc, path);
  return true;
}

bool disc_load(Disc* disc, Str path, DiscRegion default_region, Str* error) {
  CHECK(disc);
  CHECK(error);
  disc_clear(disc, default_region);
  *error = {};

  if (path.len == 0) {
    *error = "empty disc path";
    return false;
  }

  Str extension = path_extension(path);
  if (str_equal_fold(extension, "cue")) {
    FileMap cue_map{};
    if (!file_map(path, &cue_map)) {
      *error = "could not open cue sheet";
      return false;
    }
    Str text{(char const*)cue_map.data, (iz)cue_map.size};
    bool ok =
        disc_parse_cue(disc, text, path_directory(path), default_region, error);
    file_unmap(&cue_map);
    if (ok) {
      disc_resolve_title(disc, path);
    }
    return ok;
  }

  return disc_load_raw(disc, path, extension, default_region, error);
}

Str disc_title(Disc const* disc) {
  if (!disc || disc->title_len <= 0) {
    return {};
  }
  return {disc->title, disc->title_len};
}

iz disc_track_at(Disc const* disc, u32 lba) {
  DCHECK(disc);
  for (iz i = 0; i < disc->track_count; i++) {
    // INDEX 00 (the pregap) belongs to the track that follows it.
    if (lba >= disc->tracks[i].index0_lba && lba < disc->tracks[i].end_lba) {
      return i;
    }
  }
  return -1;
}

static void disc_write_sector_sync(u8* raw) {
  raw[0] = 0x00;
  mem_set(raw + 1, 0xFF, DISC_SYNC_FF_COUNT);
  raw[11] = 0x00;
}

static void disc_apply_mode2_layout(DiscSector* out) {
  out->data_offset = (u16)DISC_SECTOR_MODE2_DATA_OFFSET;
  out->submode = out->raw[DISC_SECTOR_SUBMODE_OFFSET];
  out->data_length = (u16)((out->submode & DISC_SUBMODE_FORM2) != 0
                               ? DISC_MODE2_FORM2_DATA_SIZE
                               : DISC_USER_DATA_SIZE);
}

// Applies the mode, header-derived data offset, and submode fields shared by
// raw 2336- and 2352-byte sector layouts.
static void disc_finish_raw_sector(DiscSector* out, u32 sector_size) {
  out->mode = out->raw[DISC_SECTOR_MODE_OFFSET];
  if (out->mode == (u8)DiscTrackMode::Mode2) {
    disc_apply_mode2_layout(out);
    return;
  }
  out->data_offset = (u16)(sector_size == DISC_SECTOR_SIZE_2336
                               ? DISC_SECTOR_MODE2_DATA_OFFSET
                               : DISC_SECTOR_MODE1_DATA_OFFSET);
  out->submode = 0;
  out->data_length = DISC_USER_DATA_SIZE;
}

bool disc_read_sector(Disc const* disc, u32 lba, DiscSector* out) {
  DCHECK(disc);
  DCHECK(out);
  mem_zero(out, (iz)sizeof(*out));

  iz index = disc_track_at(disc, lba);
  if (index < 0) {
    return false;
  }

  DiscTrack const* track = &disc->tracks[index];
  DiscFile const* file = &disc->files[track->file_index];
  u32 sector_size = file->sector_size;
  if (sector_size == 0) {
    return false;
  }
  // INDEX 00 sectors sit before INDEX 01 in the same file; a negative delta
  // walks back into the pregap. ps1_docs/cdr/cdromdrive.md, Subchannel Q.
  s64 const delta = (s64)lba - (s64)track->start_lba;
  s64 const offset = (s64)track->file_offset + delta * (s64)sector_size;
  if (offset < 0 || (u64)offset + sector_size > file->map.size) {
    return false;
  }

  u8 const* source = file->map.data + (iz)offset;
  if (track->mode == DiscTrackMode::Audio) {
    if (sector_size != DISC_SECTOR_SIZE) {
      return false;
    }
    mem_copy(out->raw, source, DISC_SECTOR_SIZE);
    out->data_offset = 0;
    out->data_length = DISC_SECTOR_SIZE;
    out->mode = (u8)DiscTrackMode::Audio;
    out->submode = 0;
    return true;
  }

  if (sector_size == DISC_USER_DATA_SIZE) {
    // A 2048-byte image has no sync, header, or subheader; synthesize them
    // from the LBA. ps1_docs/cdr/cdromformat.md
    DiscMsf msf = disc_lba_to_msf(lba);
    disc_write_sector_sync(out->raw);
    out->raw[DISC_SECTOR_HEADER_OFFSET] = msf.minute;
    out->raw[DISC_SECTOR_HEADER_OFFSET + 1] = msf.second;
    out->raw[DISC_SECTOR_HEADER_OFFSET + 2] = msf.frame;
    out->raw[DISC_SECTOR_MODE_OFFSET] = (u8)track->mode;
    out->data_offset = (u16)(track->mode == DiscTrackMode::Mode1
                                 ? DISC_SECTOR_MODE1_DATA_OFFSET
                                 : DISC_SECTOR_MODE2_DATA_OFFSET);
    mem_copy(out->raw + out->data_offset, source, DISC_USER_DATA_SIZE);
    out->data_length = DISC_USER_DATA_SIZE;
    out->mode = (u8)track->mode;
    out->submode = 0;
    return true;
  }

  if (sector_size == DISC_SECTOR_SIZE_2336) {
    // A 2336-byte Mode 2 dump omits the 12 sync bytes. Restore them and let
    // the header/subheader at raw[12] carry the mode and submode.
    disc_write_sector_sync(out->raw);
    mem_copy(out->raw + DISC_SECTOR_HEADER_OFFSET, source,
             DISC_SECTOR_SIZE_2336);
  } else {
    mem_copy(out->raw, source, DISC_SECTOR_SIZE);
  }
  disc_finish_raw_sector(out, sector_size);
  return true;
}

bool disc_position(Disc const* disc, u32 lba, DiscPosition* out) {
  DCHECK(disc);
  DCHECK(out);
  mem_zero(out, (iz)sizeof(*out));

  if (lba >= disc->lead_out_lba) {
    return false;
  }
  iz index = disc_track_at(disc, lba);
  if (index < 0) {
    return false;
  }

  DiscTrack const* track = &disc->tracks[index];
  bool pregap = lba < track->start_lba;
  u32 base = pregap ? track->index0_lba : track->start_lba;

  out->track = disc_to_bcd(track->number);
  out->index = disc_to_bcd(pregap ? CUE_INDEX_PREGAP : CUE_INDEX_TRACK_START);
  out->relative = relative_msf(lba - base);
  out->absolute = disc_lba_to_msf(lba);
  return true;
}

DiscRegion disc_detect_region(Disc const* disc, DiscRegion fallback) {
  CHECK(disc);

  DiscSector sector;
  if (!disc_read_sector(disc, DISC_LICENSE_SECTOR_LBA, &sector) ||
      sector.mode == (u8)DiscTrackMode::Audio) {
    return fallback;
  }

  iz offset = (iz)sector.data_offset + DISC_LICENSE_TEXT_OFFSET;
  u8 const* line = sector.raw + offset;
  if (memcmp(line, "Sony Computer Entertainment ", DISC_LICENSE_PREFIX_LEN) !=
      0) {
    return fallback;
  }
  struct RegionMarker {
    char const* text;
    DiscRegion region;
  };
  static constexpr RegionMarker REGION_MARKERS[] = {
      {"Amer", DiscRegion::America},
      {"Euro", DiscRegion::Europe},
      {"Inc.", DiscRegion::Japan},
  };
  for (RegionMarker const& marker : REGION_MARKERS) {
    if (memcmp(line + DISC_LICENSE_PREFIX_LEN, marker.text,
               DISC_LICENSE_REGION_LEN) == 0) {
      return marker.region;
    }
  }
  return fallback;
}
