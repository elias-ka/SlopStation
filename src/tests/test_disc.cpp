#include "base.h"
#include "disc.h"
#include "test_support.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>

void test_disc_msf() {
  check(disc_to_bcd(59) == 0x59, "bcd encode");
  check(disc_from_bcd(0x59) == 59, "bcd decode");
  check(disc_bcd_valid(0x59) && !disc_bcd_valid(0x5A) && !disc_bcd_valid(0xA9),
        "bcd validity");

  DiscMsf msf = disc_lba_to_msf(0);
  check(msf.minute == 0x00 && msf.second == 0x02 && msf.frame == 0x00,
        "lba 0 is 00:02:00");
  msf = disc_lba_to_msf(150);
  check(msf.minute == 0x00 && msf.second == 0x04 && msf.frame == 0x00,
        "lba 150 is 00:04:00");

  u32 lba = 123;
  check(disc_msf_to_lba({0x00, 0x02, 0x00}, &lba) && lba == 0,
        "00:02:00 is lba 0");
  check(disc_msf_to_lba({0x00, 0x04, 0x00}, &lba) && lba == 150,
        "00:04:00 is lba 150");
  check(!disc_msf_to_lba({0x00, 0x02, 0x0F}, &lba), "non-bcd frame rejected");
  check(!disc_msf_to_lba({0x00, 0x00, 0x00}, &lba), "before lead-in rejected");
}
static bool make_sized_file(char const* path, u32 size) {
  std::FILE* file = std::fopen(path, "wb");
  if (!file) {
    return false;
  }
  if (size > 0) {
    if (std::fseek(file, (long)size - 1, SEEK_SET) != 0 ||
        std::fputc(0, file) == EOF) {
      std::fclose(file);
      return false;
    }
  }
  std::fclose(file);
  return true;
}
void test_disc_cue() {
  char const* one_path = "slopstation_cue_one.bin";
  char const* a_path = "slopstation_cue_a.bin";
  char const* b_path = "slopstation_cue_b.bin";
  char const* cue_path = "slopstation_cue_test.cue";
  char const* iso_path = "slopstation_cue_test.iso";
  check(make_sized_file(one_path, 80 * DISC_SECTOR_SIZE), "cue file one");
  check(make_sized_file(a_path, 50 * DISC_SECTOR_SIZE), "cue file a");
  check(make_sized_file(b_path, 200 * DISC_SECTOR_SIZE), "cue file b");
  check(make_sized_file(iso_path, 16 * DISC_USER_DATA_SIZE), "iso file");

  // Fourteen tracks in one file: track 1 data, the rest audio.
  char cue_text[4096];
  iz pos = std::snprintf(cue_text, sizeof(cue_text),
                         "TITLE \"Test Disc\"\nFILE \"%s\" BINARY\n", one_path);
  for (u32 i = 0; i < 14; i++) {
    pos += std::snprintf(cue_text + pos, sizeof(cue_text) - pos,
                         "  TRACK %02u %s\n    INDEX 01 00:00:%02u\n", i + 1,
                         i == 0 ? "MODE2/2352" : "AUDIO", i * 5);
  }

  std::FILE* cue_file = std::fopen(cue_path, "wb");
  check(cue_file != nullptr, "cue file create");
  check(std::fwrite(cue_text, 1, (uz)pos, cue_file) == (uz)pos,
        "cue file write");
  std::fclose(cue_file);

  Disc disc{};
  DiscSector sector_scratch{};
  Str error;
  check(disc_load(&disc, str_from_cstr(cue_path), DiscRegion::America, &error),
        "cue loads through the file path");
  check(disc.present && disc.track_count == 14, "cue track count");
  check(disc.tracks[0].mode == DiscTrackMode::Mode2, "track 1 is data");
  check(disc.tracks[1].mode == DiscTrackMode::Audio, "track 2 is audio");
  check(disc.tracks[13].start_lba == 65, "last track start");
  check(disc.lead_out_lba == 80, "lead-out at the end of the file");
  check(disc_title(&disc) == "Test Disc", "cue title");
  disc_unload(&disc);

  // Two files: the second track starts after the first file plus its pregap.
  char multi[512];
  pos = std::snprintf(multi, sizeof(multi),
                      "FILE \"%s\" BINARY\n"
                      "  TRACK 01 MODE2/2352\n"
                      "    INDEX 01 00:00:00\n"
                      "FILE \"%s\" BINARY\n"
                      "  TRACK 02 AUDIO\n"
                      "    INDEX 00 00:00:00\n"
                      "    INDEX 01 00:02:00\n",
                      a_path, b_path);
  check(disc_parse_cue(&disc, str_from_cstr(multi), Str{}, DiscRegion::America,
                       &error),
        "two-file cue parses");
  check(disc.track_count == 2, "two-file track count");
  check(disc.tracks[1].start_lba == 200,
        "second file starts after the first plus pregap");
  check(disc.tracks[1].file_offset == 150 * DISC_SECTOR_SIZE,
        "pregap offset in the second file");
  check(disc.lead_out_lba == 250, "two-file lead-out");
  disc_unload(&disc);

  // One file per track, the layout of common PAL per-track rips: each audio
  // file starts with a two-second INDEX 00 pregap.
  char const* per_track_path = "slopstation_cue_per_track.cue";
  char per_track[4096];
  iz per_track_pos =
      std::snprintf(per_track, sizeof(per_track), "TITLE \"Per Track\"\n");
  for (u32 i = 0; i < 14; i++) {
    char name[64];
    std::snprintf(name, sizeof(name), "slopstation_cue_track_%02u.bin", i + 1);
    u32 sectors = i == 0 ? 80 : 200 + i;
    check(make_sized_file(name, sectors * DISC_SECTOR_SIZE), "per-track file");
    if (i == 0) {
      per_track_pos += std::snprintf(
          per_track + per_track_pos, sizeof(per_track) - (uz)per_track_pos,
          "FILE \"%s\" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n",
          name);
    } else {
      per_track_pos += std::snprintf(
          per_track + per_track_pos, sizeof(per_track) - (uz)per_track_pos,
          "FILE \"%s\" BINARY\n  TRACK %02u AUDIO\n"
          "    INDEX 00 00:00:00\n    INDEX 01 00:02:00\n",
          name, i + 1);
    }
  }

  std::FILE* per_track_file = std::fopen(per_track_path, "wb");
  check(per_track_file != nullptr, "per-track cue create");
  check(std::fwrite(per_track, 1, (uz)per_track_pos, per_track_file) ==
            (uz)per_track_pos,
        "per-track cue write");
  std::fclose(per_track_file);

  check(disc_parse_cue(&disc, str_from_cstr(per_track), Str{},
                       DiscRegion::America, &error),
        "one-file-per-track cue parses");
  check(disc.track_count == 14 && disc.file_count == 14,
        "per-track file and track counts");
  check(disc.tracks[0].end_lba == 80, "data track ends at its own file");
  check(disc.tracks[1].start_lba == 230,
        "second track starts after its own pregap");
  check(disc.tracks[1].end_lba == 281, "audio track ends at its own file");
  check(disc.lead_out_lba == 2771, "per-track lead-out");

  bool tails_ok = true;
  for (iz i = 0; i < disc.track_count; i++) {
    DiscSector tail{};
    if (!disc_read_sector(&disc, disc.tracks[i].end_lba - 1, &tail)) {
      tails_ok = false;
    }
  }
  check(tails_ok, "every track tail reads from its own file");
  check(!disc_read_sector(&disc, disc.lead_out_lba, &sector_scratch),
        "sectors at the lead-out have no file");
  check(disc_read_sector(&disc, disc.tracks[1].index0_lba, &sector_scratch),
        "a per-track pregap reads from the next track file");
  DiscPosition pregap_position{};
  check(disc_position(&disc, disc.tracks[1].index0_lba, &pregap_position) &&
            pregap_position.index == 0,
        "pregap position reports index 0");
  disc_unload(&disc);

  // A declared PREGAP carries no bytes, so it is not part of the track before
  // it and the preceding track ends at its own last sector.
  Str pregap = "FILE \"slopstation_cue_a.bin\" BINARY\n"
               "  TRACK 01 MODE2/2352\n"
               "    INDEX 01 00:00:00\n"
               "PREGAP 00:02:00\n"
               "FILE \"slopstation_cue_b.bin\" BINARY\n"
               "  TRACK 02 AUDIO\n"
               "    INDEX 01 00:00:00\n";
  check(disc_parse_cue(&disc, pregap, Str{}, DiscRegion::America, &error),
        "pregap cue parses");
  check(disc.tracks[0].end_lba == 50,
        "track before a pregap ends at its own file");
  check(disc.tracks[1].start_lba == 200, "pregap shifts the next file base");
  check(disc.lead_out_lba == 400, "pregap lead-out");
  check(disc_read_sector(&disc, 49, &sector_scratch),
        "sector before a pregap reads");
  check(!disc_read_sector(&disc, 50, &sector_scratch),
        "pregap sectors have no track");
  disc_unload(&disc);

  // A 2336-byte Mode 2 dump omits the sync bytes; the loader restores them.
  char const* c2336_path = "slopstation_cue_2336.bin";
  std::FILE* c2336 = std::fopen(c2336_path, "wb");
  check(c2336 != nullptr, "2336 fixture create");
  u8 c2336_sector[2336] = {};
  c2336_sector[3] = 2;
  for (u32 i = 0; i < 10; i++) {
    check(std::fwrite(c2336_sector, 1, sizeof(c2336_sector), c2336) ==
              sizeof(c2336_sector),
          "2336 fixture write");
  }
  std::fclose(c2336);
  Str c2336_cue =
      "FILE \"slopstation_cue_2336.bin\" BINARY\n  TRACK 01 MODE2/2336\n   "
      " INDEX 01 00:00:00\n";
  check(disc_parse_cue(&disc, c2336_cue, Str{}, DiscRegion::America, &error),
        "2336 cue parses");
  DiscSector c2336_read{};
  check(disc_read_sector(&disc, 0, &c2336_read), "2336 sector reads");
  check(c2336_read.mode == 2 && c2336_read.data_offset == 24,
        "2336 sector is restored to 2352");
  disc_unload(&disc);
  std::remove(c2336_path);

  // Unsupported track modes are rejected.
  Str bad = "FILE \"slopstation_cue_one.bin\" BINARY\n  TRACK 01 MODE1/1024\n  "
            "  INDEX "
            "01 00:00:00\n";
  check(!disc_parse_cue(&disc, bad, Str{}, DiscRegion::America, &error),
        "bad mode rejected");
  check(error.len > 0, "bad mode sets a diagnostic");
  disc_unload(&disc);

  // A plain ISO is one Mode 1 user-data track.
  check(disc_load(&disc, str_from_cstr(iso_path), DiscRegion::America, &error),
        "iso loads");
  check(disc.track_count == 1 && disc.lead_out_lba == 16,
        "iso track and lead-out");
  check(disc.files[0].sector_size == DISC_USER_DATA_SIZE, "iso sector size");
  check(disc.tracks[0].mode == DiscTrackMode::Mode1, "iso is mode 1");
  disc_unload(&disc);

  std::remove(one_path);
  std::remove(a_path);
  std::remove(b_path);
  std::remove(cue_path);
  std::remove(iso_path);
  std::remove(per_track_path);
  for (u32 i = 0; i < 14; i++) {
    char name[64];
    std::snprintf(name, sizeof(name), "slopstation_cue_track_%02u.bin", i + 1);
    std::remove(name);
  }
}
void test_disc_title_serial() {
  char stem[96];
  char path[128];
  iz stem_len = std::snprintf(stem, sizeof(stem), "Crash Bandicoot (USA) %llu",
                              (unsigned long long)os_time_ns());
  check(stem_len > 0 && stem_len < (iz)sizeof(stem), "title stem fits");
  iz path_len = std::snprintf(path, sizeof(path), "%s.iso", stem);
  check(path_len > 0 && path_len < (iz)sizeof(path), "title path fits");

  std::FILE* file = std::fopen(path, "wx");
  check(file != nullptr, "title image create");
  u8 sector[DISC_USER_DATA_SIZE];
  bool ok = true;
  for (u32 lba = 0; lba < 17 && ok; lba++) {
    mem_zero(sector, (iz)sizeof(sector));
    if (lba == 16) {
      sector[0] = 1;
      mem_copy(sector + 1, "CD001", 5);
      sector[6] = 1;
      mem_set(sector + 40, ' ', 32);
      mem_copy(sector + 40, "SCUS-94900", 10);
    }
    ok = std::fwrite(sector, 1, sizeof(sector), file) == sizeof(sector);
  }
  ok = std::fclose(file) == 0 && ok;
  check(ok, "title image write");

  Disc disc{};
  Str error;
  bool loaded =
      disc_load(&disc, str_from_cstr(path), DiscRegion::America, &error);
  bool title_ok = disc_title(&disc) == Str{stem, stem_len};
  disc_unload(&disc);
  bool removed = std::remove(path) == 0;
  check(loaded, "title image loads");
  check(title_ok, "path title beats serial");
  check(removed, "title image removed");
}
void test_disc_sector() {
  u8 raw[DISC_SECTOR_SIZE];
  for (u32 i = 0; i < DISC_SECTOR_SIZE; i++) {
    raw[i] = (u8)i;
  }
  raw[15] = 2;
  raw[18] = 0x64; // audio + real-time submode, Form 2

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = raw;
  disc.files[0].map.size = DISC_SECTOR_SIZE;
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].start_lba = 0;
  disc.tracks[0].end_lba = 1;
  disc.lead_out_lba = 1;

  DiscSector sector{};
  check(disc_read_sector(&disc, 0, &sector), "raw mode 2 sector");
  check(sector.mode == 2 && sector.data_offset == 24, "mode 2 data offset");
  check(sector.raw[24] == 24, "mode 2 user data follows the header");
  check(sector.submode == 0x64 && sector.data_length == 2324, "form 2 submode");
  check(!disc_read_sector(&disc, 1, &sector),
        "sector past the track is rejected");

  raw[15] = 1;
  check(disc_read_sector(&disc, 0, &sector), "raw mode 1 sector");
  check(sector.mode == 1 && sector.data_offset == 16, "mode 1 data offset");

  u8 iso[DISC_USER_DATA_SIZE];
  for (u32 i = 0; i < DISC_USER_DATA_SIZE; i++) {
    iso[i] = (u8)(0xA0 + (i & 0x0F));
  }
  Disc iso_disc{};
  iso_disc.present = true;
  iso_disc.file_count = 1;
  iso_disc.files[0].map.data = iso;
  iso_disc.files[0].map.size = DISC_USER_DATA_SIZE;
  iso_disc.files[0].sector_size = DISC_USER_DATA_SIZE;
  iso_disc.track_count = 1;
  iso_disc.tracks[0].number = 1;
  iso_disc.tracks[0].mode = DiscTrackMode::Mode2;
  iso_disc.tracks[0].end_lba = 1;
  iso_disc.lead_out_lba = 1;

  check(disc_read_sector(&iso_disc, 0, &sector), "iso sector");
  check(sector.raw[0] == 0x00 && sector.raw[1] == 0xFF &&
            sector.raw[11] == 0x00,
        "iso sync");
  check(sector.raw[12] == 0x00 && sector.raw[13] == 0x02 &&
            sector.raw[14] == 0x00 && sector.raw[15] == 2,
        "iso header from lba 0");
  check(sector.data_offset == 24 && sector.raw[24] == iso[0], "iso user data");
}

void test_disc_position_region() {
  Arena* arena = arena_create(1 << 20);
  u32 const sector_count = 80;
  u8* data = push_array(arena, u8, sector_count * DISC_SECTOR_SIZE);

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = sector_count * DISC_SECTOR_SIZE;
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 3;

  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].index0_lba = 0;
  disc.tracks[0].start_lba = 0;
  disc.tracks[0].end_lba = 5;
  disc.tracks[0].file_offset = 0;

  disc.tracks[1].number = 2;
  disc.tracks[1].mode = DiscTrackMode::Audio;
  disc.tracks[1].index0_lba = 5;
  disc.tracks[1].start_lba = 5;
  disc.tracks[1].end_lba = 10;
  disc.tracks[1].file_offset = 5 * DISC_SECTOR_SIZE;

  disc.tracks[2].number = 3;
  disc.tracks[2].mode = DiscTrackMode::Audio;
  disc.tracks[2].index0_lba = 10;
  disc.tracks[2].start_lba = 10;
  disc.tracks[2].end_lba = 80;
  disc.tracks[2].file_offset = 10 * DISC_SECTOR_SIZE;
  disc.lead_out_lba = 80;

  DiscPosition position{};
  check(disc_position(&disc, 3, &position), "position in track 1");
  check(position.track == 0x01 && position.index == 0x01, "track and index");
  check(position.relative.minute == 0x00 && position.relative.second == 0x00 &&
            position.relative.frame == 0x03,
        "relative msf");
  check(position.absolute.minute == 0x00 && position.absolute.second == 0x02 &&
            position.absolute.frame == 0x03,
        "absolute msf");

  check(disc_position(&disc, 10, &position), "position in track 3");
  check(position.track == 0x03 && position.relative.frame == 0x00,
        "audio track position");
  check(position.absolute.second == 0x02 && position.absolute.frame == 0x10,
        "audio absolute msf");
  check(!disc_position(&disc, 80, &position),
        "position past the lead-out is rejected");

  // Sector 4 holds the license line at user-data offset 20h.
  u8* license = data + 4 * DISC_SECTOR_SIZE;
  license[15] = 2;
  mem_copy(license + 24 + 0x20, "Sony Computer Entertainment Amer  ica ", 32);
  check(disc_detect_region(&disc, DiscRegion::Europe) == DiscRegion::America,
        "american region");
  mem_copy(license + 24 + 0x20, "Sony Computer Entertainment Euro pe   ", 32);
  check(disc_detect_region(&disc, DiscRegion::America) == DiscRegion::Europe,
        "european region");
  mem_copy(license + 24 + 0x20, "Sony Computer Entertainment Inc.\n", 32);
  check(disc_detect_region(&disc, DiscRegion::America) == DiscRegion::Japan,
        "japanese region");
  mem_set(license + 24 + 0x20, 0, 32);
  check(disc_detect_region(&disc, DiscRegion::Europe) == DiscRegion::Europe,
        "missing license falls back");

  arena_destroy(arena);
}

void test_region_from_exe() {
  u8 header[0x800] = {};
  Str data((char const*)header, (iz)sizeof(header));

  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::America,
        "zero-filled exe header falls back to America");
  check(region_from_exe(data, ConsoleRegion::Japan) == ConsoleRegion::Japan,
        "zero-filled exe header keeps the fallback");

  Str europe = "Sony Computer Entertainment Inc. for Europe area";
  mem_copy(header + 0x4C, europe.data, europe.len);
  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::Europe,
        "european exe marker");

  mem_set(header + 0x4C, 0, (iz)sizeof(header) - 0x4C);
  Str japan = "Sony Computer Entertainment Inc. for Japan area";
  mem_copy(header + 0x4C, japan.data, japan.len);
  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::Japan,
        "japanese exe marker");

  mem_set(header + 0x4C, 0, (iz)sizeof(header) - 0x4C);
  Str america = "Sony Computer Entertainment Inc. for North America area";
  mem_copy(header + 0x4C, america.data, america.len);
  check(region_from_exe(data, ConsoleRegion::Europe) == ConsoleRegion::America,
        "american exe marker");

  // The documented marker strings are exact and case-sensitive.
  mem_set(header + 0x4C, 0, (iz)sizeof(header) - 0x4C);
  Str lower = "sony computer entertainment inc. for europe area";
  mem_copy(header + 0x4C, lower.data, lower.len);
  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::America,
        "lowercase exe marker does not match");

  mem_set(header + 0x4C, 0, (iz)sizeof(header) - 0x4C);
  mem_copy(header + 0x100, europe.data, europe.len);
  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::America,
        "marker text outside the marker field does not match");

  mem_set(header + 0x4C, 0, (iz)sizeof(header) - 0x4C);
  mem_copy(header + 0x4D, europe.data, europe.len);
  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::America,
        "marker text not starting at offset 0x4C does not match");
}

void test_region_from_bios() {
  Arena* arena = arena_create(8 << 20);
  constexpr iz BIOS_SIZE = 512 * 1024;
  u8* bios = push_array(arena, u8, BIOS_SIZE);
  mem_zero(bios, BIOS_SIZE);
  Str data((char const*)bios, BIOS_SIZE);

  check(region_from_bios(data, ConsoleRegion::America) ==
            ConsoleRegion::America,
        "bios without a version string falls back");
  check(region_from_bios(str_take_head(data, 0x7FF32), ConsoleRegion::Europe) ==
            ConsoleRegion::Europe,
        "short bios keeps the fallback");

  Str europe = "System ROM Version 3.0 01/06/97 E";
  mem_copy(bios + 0x7FF32, europe.data, europe.len);
  check(region_from_bios(data, ConsoleRegion::America) == ConsoleRegion::Europe,
        "european bios version");

  mem_set(bios + 0x7FF32, 0, 0x40);
  Str america = "System ROM Version 2.2 12/04/95 A";
  mem_copy(bios + 0x7FF32, america.data, america.len);
  check(region_from_bios(data, ConsoleRegion::Europe) == ConsoleRegion::America,
        "american bios version");

  mem_set(bios + 0x7FF32, 0, 0x40);
  Str japan = "System ROM Version 2.2 12/04/95 J";
  mem_copy(bios + 0x7FF32, japan.data, japan.len);
  check(region_from_bios(data, ConsoleRegion::America) == ConsoleRegion::Japan,
        "japanese bios version");

  mem_set(bios + 0x7FF32, 0, 0x40);
  Str no_letter = "System ROM Version 1.1 01/22/95";
  mem_copy(bios + 0x7FF32, no_letter.data, no_letter.len);
  check(region_from_bios(data, ConsoleRegion::Europe) == ConsoleRegion::Europe,
        "letter-less bios version keeps the fallback");

  mem_set(bios + 0x7FF32, 0, 0x40);
  Str masked = "System ROM Version 4.4 03/24/00 ..XXX..";
  mem_copy(bios + 0x7FF32, masked.data, masked.len);
  check(region_from_bios(data, ConsoleRegion::Japan) == ConsoleRegion::Japan,
        "masked bios version keeps the fallback");

  arena_destroy(arena);
}
