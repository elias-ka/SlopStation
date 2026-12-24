#include "disc.h"

bool disc_bcd_valid(u8 value) {
  return (value & 0x0Fu) <= 9 && (value >> 4) <= 9;
}

u8 disc_to_bcd(u8 value) { return (u8)(((value / 10u) << 4) | (value % 10u)); }

u8 disc_from_bcd(u8 value) {
  return (u8)((value >> 4) * 10u + (value & 0x0Fu));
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
  if (second > 59 || frame > 74) {
    return false;
  }

  u32 sectors = (minute * 60u + second) * 75u + frame;
  if (sectors < DISC_LEAD_IN_SECTORS) {
    return false;
  }
  *lba = sectors - DISC_LEAD_IN_SECTORS;
  return true;
}

static DiscMsf relative_msf(u32 sectors) {
  DiscMsf out{};
  out.frame = disc_to_bcd((u8)(sectors % 75u));
  sectors /= 75u;
  out.second = disc_to_bcd((u8)(sectors % 60u));
  sectors /= 60u;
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
  if (text.len == 0 || text.len > 9) {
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
  if (second_value > 59 || frame > 74) {
    return false;
  }
  *out = (minute * 60u + second_value) * 75u + frame;
  return true;
}

static Str path_directory(Str path) {
  iz cut = -1;
  for (iz i = 0; i < path.len; i++) {
    if (path.data[i] == '/' || path.data[i] == '\\') {
      cut = i;
    }
  }
  return cut < 0 ? Str{} : Str{path.data, cut};
}

static Str path_extension(Str path) {
  for (iz i = path.len - 1; i >= 0; i--) {
    if (path.data[i] == '/' || path.data[i] == '\\') {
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
    if (out[length - 1] != '/' && out[length - 1] != '\\') {
      out[length++] = '/';
    }
  }
  if (length + name.len + 1 > capacity) {
    return false;
  }
  mem_copy(out + length, name.data, name.len);
  out[length + name.len] = 0;
  return true;
}

static bool parse_track_mode(Str text, DiscTrackMode* mode, u32* sector_size) {
  if (str_equal_fold(text, "AUDIO")) {
    *mode = DiscTrackMode::Audio;
    *sector_size = DISC_SECTOR_SIZE;
    return true;
  }
  if (str_equal_fold(text, "MODE1/2352")) {
    *mode = DiscTrackMode::Mode1;
    *sector_size = DISC_SECTOR_SIZE;
    return true;
  }
  if (str_equal_fold(text, "MODE2/2352")) {
    *mode = DiscTrackMode::Mode2;
    *sector_size = DISC_SECTOR_SIZE;
    return true;
  }
  if (str_equal_fold(text, "MODE2/2336")) {
    *mode = DiscTrackMode::Mode2;
    *sector_size = 2336;
    return true;
  }
  if (str_equal_fold(text, "MODE1/2048")) {
    *mode = DiscTrackMode::Mode1;
    *sector_size = DISC_USER_DATA_SIZE;
    return true;
  }
  if (str_equal_fold(text, "MODE2/2048")) {
    *mode = DiscTrackMode::Mode2;
    *sector_size = DISC_USER_DATA_SIZE;
    return true;
  }
  return false;
}

// Copy a display title into the disc's fixed buffer, trimming the padding that
// CUE sheets and the ISO9660 volume identifier carry.
static void disc_set_title(Disc* disc, Str title) {
  if (!disc || title.len <= 0) {
    return;
  }
  for (iz i = 0; i < title.len; i++) {
    if (title.data[i] == '\0') {
      title.len = i;
      break;
    }
  }
  title = str_trim(title);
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
        *error = "cue: too many files";
        disc_unload(disc);
        return false;
      }
      if (have_file) {
        if (!file_has_track || file_sector_size == 0) {
          *error = "cue: file without a track";
          disc_unload(disc);
          return false;
        }
        file_sectors =
            (u32)(disc->files[file_index].map.size / file_sector_size);
        file_base_lba += file_sectors + pregap_lba;
        pregap_lba = 0;
      }

      Str name = cue_token(&cursor);
      Str type = cue_token(&cursor);
      if (name.len == 0 || !str_equal_fold(type, "BINARY")) {
        *error = "cue: unsupported FILE entry";
        disc_unload(disc);
        return false;
      }

      char path[4096];
      if (!join_path(path, (iz)sizeof(path), directory, name)) {
        *error = "cue: file path too long";
        disc_unload(disc);
        return false;
      }

      DiscFile* file = &disc->files[disc->file_count];
      if (!file_map(str_from_cstr(path), &file->map)) {
        *error = "cue: could not open referenced file";
        disc_unload(disc);
        return false;
      }
      file->sector_size = 0;
      file_index = disc->file_count++;
      file_sectors = 0;
      file_sector_size = 0;
      have_file = true;
      file_has_track = false;
    } else if (str_equal_fold(keyword, "TRACK")) {
      if (!have_file || file_index < 0) {
        *error = "cue: TRACK before FILE";
        disc_unload(disc);
        return false;
      }
      if (disc->track_count >= DISC_MAX_TRACKS) {
        *error = "cue: too many tracks";
        disc_unload(disc);
        return false;
      }

      Str number_text = cue_token(&cursor);
      Str mode_text = cue_token(&cursor);
      u32 number = 0;
      DiscTrackMode mode = DiscTrackMode::Mode2;
      u32 sector_size = 0;
      if (!parse_u32(number_text, &number) || number == 0 || number > 99 ||
          !parse_track_mode(mode_text, &mode, &sector_size)) {
        *error = "cue: unsupported TRACK entry";
        disc_unload(disc);
        return false;
      }

      if (file_sector_size == 0) {
        file_sector_size = sector_size;
        disc->files[file_index].sector_size = sector_size;
      } else if (file_sector_size != sector_size) {
        *error = "cue: mixed sector sizes in one file";
        disc_unload(disc);
        return false;
      }

      DiscTrack* track = &disc->tracks[disc->track_count++];
      track->number = (u8)number;
      track->mode = mode;
      track->file_index = (u8)file_index;
      track->index0_lba = 0xFFFFFFFFu;
      track->start_lba = 0xFFFFFFFFu;
      track->file_offset = 0;
      file_has_track = true;
    } else if (str_equal_fold(keyword, "INDEX")) {
      if (disc->track_count == 0) {
        *error = "cue: INDEX before TRACK";
        disc_unload(disc);
        return false;
      }

      Str number_text = cue_token(&cursor);
      Str time_text = cue_token(&cursor);
      u32 number = 0;
      u32 cue_lba = 0;
      if (!parse_u32(number_text, &number) ||
          !parse_cue_time(time_text, &cue_lba)) {
        *error = "cue: invalid INDEX entry";
        disc_unload(disc);
        return false;
      }

      DiscTrack* track = &disc->tracks[disc->track_count - 1];
      if (file_sector_size == 0) {
        *error = "cue: INDEX before TRACK mode";
        disc_unload(disc);
        return false;
      }
      u64 offset = (u64)cue_lba * file_sector_size;
      if (offset > disc->files[track->file_index].map.size) {
        *error = "cue: INDEX beyond the end of its file";
        disc_unload(disc);
        return false;
      }

      u32 lba = file_base_lba + pregap_lba + cue_lba;
      if (number == 0) {
        track->index0_lba = lba;
      } else if (number == 1) {
        track->start_lba = lba;
        track->file_offset = (u32)offset;
        if (track->index0_lba == 0xFFFFFFFFu) {
          track->index0_lba = lba;
        }
      }
    } else if (str_equal_fold(keyword, "PREGAP")) {
      Str time_text = cue_token(&cursor);
      u32 length = 0;
      if (!parse_cue_time(time_text, &length)) {
        *error = "cue: invalid PREGAP entry";
        disc_unload(disc);
        return false;
      }
      pregap_lba += length;
    } else if (str_equal_fold(keyword, "POSTGAP")) {
      // A postgap only extends the disc; it carries no data.
      Str time_text = cue_token(&cursor);
      u32 length = 0;
      if (!parse_cue_time(time_text, &length)) {
        *error = "cue: invalid POSTGAP entry";
        disc_unload(disc);
        return false;
      }
      pregap_lba += length;
    }
  }

  if (!have_file || disc->track_count == 0) {
    *error = "cue: no tracks";
    disc_unload(disc);
    return false;
  }

  if (file_sector_size == 0 || !file_has_track) {
    *error = "cue: file without a track";
    disc_unload(disc);
    return false;
  }

  file_sectors =
      (u32)(disc->files[disc->file_count - 1].map.size / file_sector_size);
  disc->lead_out_lba = file_base_lba + file_sectors + pregap_lba;

  for (iz i = 0; i < disc->track_count; i++) {
    DiscTrack* track = &disc->tracks[i];
    if (track->start_lba == 0xFFFFFFFFu) {
      *error = "cue: track without INDEX 01";
      disc_unload(disc);
      return false;
    }
    if (track->index0_lba == 0xFFFFFFFFu) {
      track->index0_lba = track->start_lba;
    }
  }

  for (iz i = 0; i < disc->track_count; i++) {
    DiscTrack* track = &disc->tracks[i];
    u32 end = i + 1 < disc->track_count ? disc->tracks[i + 1].start_lba
                                        : disc->lead_out_lba;
    // A track cannot read past the file that holds its sectors. Per-track
    // rips give each track its own file with an INDEX 00 pregap, so the
    // next track's INDEX 01 lies 150 sectors past the end of this file.
    DiscFile const* file = &disc->files[track->file_index];
    if (file->sector_size != 0 && track->file_offset <= file->map.size) {
      u32 remaining =
          (u32)((file->map.size - track->file_offset) / file->sector_size);
      if (track->start_lba + remaining < end) {
        end = track->start_lba + remaining;
      }
    }
    if (end <= track->start_lba) {
      *error = "cue: empty or out-of-order track";
      disc_unload(disc);
      return false;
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
  if (letters < 4 || letters > 5) {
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
  if (digits < 3 || digits > 5) {
    return false;
  }
  if (i < title.len && title.data[i] >= 'A' && title.data[i] <= 'Z') {
    i++;
  }
  return i == title.len;
}

// Reads the ISO9660 primary volume identifier into `buffer`.
static Str disc_volume_title(Disc const* disc, char* buffer, iz capacity) {
  if (!buffer || capacity <= 1) {
    return {};
  }
  buffer[0] = 0;
  DiscSector sector;
  if (!disc_read_sector(disc, 16, &sector)) {
    return {};
  }
  if (sector.data_length < 72) {
    return {};
  }
  u8 const* pvd = sector.raw + sector.data_offset;
  if (memcmp(pvd + 1, "CD001", 5) != 0) {
    return {};
  }
  Str raw((char const*)(pvd + 40), 32);
  for (iz i = 0; i < raw.len; i++) {
    if (raw.data[i] == '\0') {
      raw.len = i;
      break;
    }
  }
  raw = str_trim(raw);
  iz n = raw.len < capacity - 1 ? raw.len : capacity - 1;
  mem_copy(buffer, raw.data, n);
  buffer[n] = 0;
  return {buffer, n};
}

// CUE TITLE wins. Otherwise a real volume title wins; a serial-like volume ID
// loses to the image file stem. This keeps "Crash Bandicoot (USA)" instead of
// "SCUS-94900".
static void disc_resolve_title(Disc* disc, Str path) {
  if (!disc || disc->title_len > 0) {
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

  // A plain .iso is a Mode 1 user-data image; a raw image carries its own
  // sector headers. ps1_docs/cdr/cdromformat.md
  bool const user_data_image = str_equal_fold(extension, "iso");
  u32 sector_size = user_data_image ? DISC_USER_DATA_SIZE : DISC_SECTOR_SIZE;
  if (disc->file_count >= DISC_MAX_FILES) {
    *error = "too many disc files";
    return false;
  }

  DiscFile* file = &disc->files[disc->file_count];
  if (!file_map(path, &file->map)) {
    *error = "could not open disc image";
    return false;
  }
  file->sector_size = sector_size;
  disc->file_count = 1;

  DiscTrack* track = &disc->tracks[disc->track_count++];
  track->number = 1;
  track->mode = user_data_image ? DiscTrackMode::Mode1 : DiscTrackMode::Mode2;
  track->file_index = 0;
  track->start_lba = 0;
  track->end_lba = (u32)(file->map.size / sector_size);
  if (track->end_lba == 0) {
    disc_unload(disc);
    *error = "disc image has no sectors";
    return false;
  }
  track->index0_lba = 0;

  disc->lead_out_lba = track->end_lba;
  disc->present = true;
  disc->region = disc_detect_region(disc, default_region);
  disc_resolve_title(disc, path);
  return true;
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
    out->mode = 0;
    out->submode = 0;
    return true;
  }

  if (sector_size == DISC_USER_DATA_SIZE) {
    // A 2048-byte image has no sync, header, or subheader; synthesize them
    // from the LBA. ps1_docs/cdr/cdromformat.md
    DiscMsf msf = disc_lba_to_msf(lba);
    out->raw[0] = 0x00;
    mem_set(out->raw + 1, 0xFF, 10);
    out->raw[11] = 0x00;
    out->raw[12] = msf.minute;
    out->raw[13] = msf.second;
    out->raw[14] = msf.frame;
    out->raw[15] = (u8)track->mode;
    out->data_offset = track->mode == DiscTrackMode::Mode1 ? 16 : 24;
    mem_copy(out->raw + out->data_offset, source, DISC_USER_DATA_SIZE);
    out->data_length = DISC_USER_DATA_SIZE;
    out->mode = (u8)track->mode;
    out->submode = 0;
    return true;
  }

  if (sector_size == 2336) {
    // A 2336-byte Mode 2 dump omits the 12 sync bytes. Restore them and let
    // the header/subheader at raw[12] carry the mode and submode.
    out->raw[0] = 0x00;
    mem_set(out->raw + 1, 0xFF, 10);
    out->raw[11] = 0x00;
    mem_copy(out->raw + 12, source, 2336);
    out->mode = out->raw[15];
    out->data_offset = 24;
    out->submode = out->mode == 2 ? out->raw[18] : 0;
    out->data_length = (out->mode == 2 && (out->submode & 0x20) != 0)
                           ? 2324
                           : DISC_USER_DATA_SIZE;
    return true;
  }

  mem_copy(out->raw, source, DISC_SECTOR_SIZE);
  out->mode = out->raw[15];
  if (out->mode == 2) {
    out->data_offset = 24;
    out->submode = out->raw[18];
    out->data_length = (out->submode & 0x20) != 0 ? 2324 : DISC_USER_DATA_SIZE;
  } else {
    out->data_offset = 16;
    out->data_length = DISC_USER_DATA_SIZE;
    out->submode = 0;
  }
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
  if (lba < base) {
    return false;
  }

  out->track = disc_to_bcd(track->number);
  out->index = disc_to_bcd(pregap ? 0 : 1);
  out->relative = relative_msf(lba - base);
  out->absolute = disc_lba_to_msf(lba);
  return true;
}

DiscRegion disc_detect_region(Disc const* disc, DiscRegion fallback) {
  CHECK(disc);

  DiscSector sector;
  if (!disc_read_sector(disc, 4, &sector) || sector.mode == 0) {
    return fallback;
  }

  iz offset = (iz)sector.data_offset + 0x20;
  if (offset + 32 > (iz)DISC_SECTOR_SIZE) {
    return fallback;
  }

  u8 const* line = sector.raw + offset;
  if (memcmp(line, "Sony Computer Entertainment ", 28) != 0) {
    return fallback;
  }
  if (memcmp(line + 28, "Amer", 4) == 0) {
    return DiscRegion::America;
  }
  if (memcmp(line + 28, "Euro", 4) == 0) {
    return DiscRegion::Europe;
  }
  if (memcmp(line + 28, "Inc.", 4) == 0) {
    return DiscRegion::Japan;
  }
  return fallback;
}
