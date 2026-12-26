#include "base.h"
#include "cdrom.h"
#include "machine.h"
#include "spu.h"
#include "test_support.h"

#include <cstring>

struct CdFake {
  s16 left;
  s16 right;
};

struct CdSink {
  s16 frames[8][2];
  u32 count;
};

static void cd_fake_frame(void* ctx, s16* left, s16* right) {
  CdFake* fake = (CdFake*)ctx;
  *left = fake->left;
  *right = fake->right;
}

static void cd_sink_push(void* ctx, s16 const* frames, u32 count) {
  CdSink* sink = (CdSink*)ctx;
  for (u32 i = 0; i < count && sink->count < 8; i++) {
    sink->frames[sink->count][0] = frames[i * 2];
    sink->frames[sink->count][1] = frames[i * 2 + 1];
    sink->count++;
  }
}
void test_cdda_playback() {
  Arena* arena = arena_create(64 << 20);
  u8 sectors[12 * DISC_SECTOR_SIZE];
  mem_zero(sectors, (iz)sizeof(sectors));
  for (u32 frame = 0; frame < 588u * 2u; frame++) {
    s16 left = (s16)(frame + 1u);
    s16 right = (s16)(-(s32)(frame + 1u));
    iz base = (iz)10 * DISC_SECTOR_SIZE + (iz)frame * 4;
    sectors[base + 0] = (u8)(left & 0xFF);
    sectors[base + 1] = (u8)((u16)left >> 8);
    sectors[base + 2] = (u8)(right & 0xFF);
    sectors[base + 3] = (u8)((u16)right >> 8);
  }

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = sectors;
  disc.files[0].map.size = (iz)sizeof(sectors);
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 2;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode1;
  disc.tracks[0].start_lba = 0;
  disc.tracks[0].end_lba = 10;
  disc.tracks[0].file_index = 0;
  disc.tracks[1].number = 2;
  disc.tracks[1].mode = DiscTrackMode::Audio;
  disc.tracks[1].start_lba = 10;
  disc.tracks[1].end_lba = 12;
  disc.tracks[1].file_offset = 10 * DISC_SECTOR_SIZE;
  disc.tracks[1].file_index = 0;
  disc.lead_out_lba = 12;
  disc.region = DiscRegion::America;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_send_param(machine, 0x02); // auto-pause at the end of the track
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "setmode acknowledges");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PLAY);
  cdrom_send_param(machine, 0x01); // data track
  cdrom_promote(machine);
  check(!machine->cdrom.playing, "play of a data track is rejected");
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "data track reports an error");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PLAY);
  cdrom_send_param(machine, 0x02); // track 2
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "play acknowledges");
  check(machine->cdrom.seeking, "play seeks before playing");
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  check(machine->cdrom.playing, "cdda playback starts");
  check((cdrom_status(&machine->cdrom) & CDROM_STAT_PLAYING) != 0,
        "cdda reports playing");

  s16 left = 0;
  s16 right = 0;
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(left == 1 && right == -1, "cdda first frame");
  for (u32 i = 1; i < 588; i++) {
    cdrom_cdda_frame(&machine->cdrom, &left, &right);
  }
  check(left == 588 && right == -588, "cdda last frame of the sector");
  check(machine->cdrom.position_lba == 11, "cdda advances to the next sector");

  cdrom_send_command(machine, CDROM_CMD_MUTE);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(left == 0 && right == 0 && machine->cdrom.playing,
        "mute silences playback");
  cdrom_send_command(machine, CDROM_CMD_DEMUTE);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);

  // Swap channels with the CD matrix.
  bus_write8(&machine->bus, CDROM_REG_INDEX, 2);
  bus_write8(&machine->bus, CDROM_REG_PARAMETER, 0x00); // ATV0
  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x80);   // ATV1
  bus_write8(&machine->bus, CDROM_REG_INDEX, 3);
  bus_write8(&machine->bus, CDROM_REG_RESPONSE, 0x00);  // ATV2
  bus_write8(&machine->bus, CDROM_REG_PARAMETER, 0x80); // ATV3
  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(left == -590 && right == 590, "cdda matrix swaps channels");

  // Drain to the end of the track (1176 frames total).
  for (u32 i = 0; i < 586; i++) {
    cdrom_cdda_frame(&machine->cdrom, &left, &right);
  }
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(!machine->cdrom.playing, "cdda stops at the end of the track");
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_END, "auto-pause reports the end");
  cdrom_clear_cause(machine);

  cdrom_send_setloc(machine, 0x00, 0x02, 0x11);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_PLAY);
  cdrom_promote(machine);
  check(machine->cdrom.seeking, "play without a track uses the setloc seek");
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  check(machine->cdrom.playing && machine->cdrom.position_lba == 11,
        "play starts at the pending setloc position");
  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_promote(machine);
  check(!machine->cdrom.playing, "pause stops cdda playback");

  arena_destroy(arena);
}

void test_cdrom_play_report() {
  Arena* arena = arena_create(16 << 20);
  u8 sectors[3 * DISC_SECTOR_SIZE];
  mem_zero(sectors, (iz)sizeof(sectors));

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = sectors;
  disc.files[0].map.size = (iz)sizeof(sectors);
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 2;
  disc.tracks[0].mode = DiscTrackMode::Audio;
  disc.tracks[0].start_lba = 0;
  disc.tracks[0].end_lba = 3;
  disc.tracks[0].index0_lba = 0;
  disc.tracks[0].file_index = 0;
  disc.lead_out_lba = 3;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_send_param(machine, 0x04); // report interrupt
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "report setmode acknowledges");
  cdrom_clear_cause(machine);

  cdrom_send_setloc(machine, 0x00, 0x02, 0x00); // absolute 00:02:00 is LBA 0
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "report setloc acknowledges");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PLAY);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "report play acknowledges");
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  check(machine->cdrom.playing, "report playback starts");

  s16 left = 0;
  s16 right = 0;
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  cdrom_step(&machine->cdrom, CDROM_INTERRUPT_SPACING);
  check(machine->cdrom.cause == CDROM_CAUSE_DATA,
        "play report is a data-ready cause");
  u8 report[8];
  for (u32 i = 0; i < 8; i++) {
    report[i] = cdrom_result(machine);
  }
  check((report[0] & CDROM_STAT_PLAYING) != 0,
        "play report carries the playing status");
  check(report[1] == 0x02 && report[2] == 0x01, "play report track and index");
  check(report[3] == 0x00 && report[4] == 0x02 && report[5] == 0x00,
        "play report absolute msf");
  check(report[6] == 0 && report[7] == 0, "play report peak");

  arena_destroy(arena);
}
struct SpuDiffCapture {
  s16 samples[2048 * 2];
  u32 frames;
};

static void spu_diff_push(void* ctx, s16 const* frames, u32 frame_count) {
  SpuDiffCapture* cap = (SpuDiffCapture*)ctx;
  CHECK(cap->frames + frame_count <= 2048);
  mem_copy(cap->samples + (iz)cap->frames * 2, frames,
           (iz)frame_count * 2 * (iz)sizeof(s16));
  cap->frames += frame_count;
}

struct SpuDiffCd {
  u32 index;
};

static void spu_diff_cd_frame(void* ctx, s16* left, s16* right) {
  SpuDiffCd* cd = (SpuDiffCd*)ctx;
  u32 n = cd->index++;
  *left = (s16)(n * 40503u);
  *right = (s16)(n * 25173u);
}

static void spu_diff_cd_block(void* ctx, s16* interleaved, u32 frames) {
  SpuDiffCd* cd = (SpuDiffCd*)ctx;
  for (u32 i = 0; i < frames; i++) {
    u32 n = cd->index++;
    interleaved[i * 2] = (s16)(n * 40503u);
    interleaved[i * 2 + 1] = (s16)(n * 25173u);
  }
}

static bool spu_diff_state_equal(Spu const* a, Spu const* b) {
  return memcmp(a->regs, b->regs, sizeof(a->regs)) == 0 &&
         memcmp(a->voice, b->voice, sizeof(a->voice)) == 0 &&
         memcmp(a->voice_hot, b->voice_hot, sizeof(a->voice_hot)) == 0 &&
         a->cycle_accum == b->cycle_accum && a->control == b->control &&
         a->status == b->status && a->transfer_busy == b->transfer_busy &&
         a->irq == b->irq && a->irq_line == b->irq_line &&
         a->transfer_address == b->transfer_address &&
         a->transfer_current == b->transfer_current &&
         a->fifo_count == b->fifo_count &&
         memcmp(a->fifo, b->fifo, sizeof(a->fifo)) == 0 &&
         a->noise_lfsr == b->noise_lfsr && a->noise_sample == b->noise_sample &&
         a->noise_counter == b->noise_counter &&
         a->noise_divisor == b->noise_divisor && a->pmon_mask == b->pmon_mask &&
         a->noise_mask == b->noise_mask && a->stage_frames == b->stage_frames &&
         memcmp(a->stage, b->stage,
                (iz)a->stage_frames * 2 * (iz)sizeof(s16)) == 0 &&
         a->active_mask == b->active_mask &&
         a->pending_mask == b->pending_mask && a->sweep_mask == b->sweep_mask;
}

static void spu_advance_frames_scalar(Spu* spu, u32 frames) {
  for (u32 i = 0; i < frames; i++) {
    spu_step(spu, SPU_SAMPLE_CYCLES);
  }
  spu_flush(spu);
}

void test_spu_block_differential() {
  Arena* arena = arena_create(8 << 20);
  SpuDiffCapture cap_fast{};
  SpuDiffCapture cap_ref{};
  SpuAudioSink sink_fast{
      .push = spu_diff_push,
      .ctx = &cap_fast,
  };
  SpuAudioSink sink_ref{
      .push = spu_diff_push,
      .ctx = &cap_ref,
  };
  Spu fast{};
  Spu ref{};
  spu_init(&fast, push_array(arena, u8, SPU_RAM_SIZE), &sink_fast);
  spu_init(&ref, fast.ram, &sink_ref);

  for (u32 trial = 0; trial < 12; trial++) {
    cap_fast = {};
    cap_ref = {};
    spu_reset(&fast);
    spu_reset(&ref);
    fast.sink = &sink_fast;
    ref.sink = &sink_ref;

    u32 rng = 0x1234567u + trial * 0x9E3779B9u;
    for (u32 i = 0; i < SPU_RAM_SIZE; i++) {
      rng = rng * 1664525u + 1013904223u;
      fast.ram[i] = (u8)(rng >> 24);
    }
    for (u32 v = 0; v < 4; v++) {
      u8* base = fast.ram + (iz)v * 1024;
      for (u32 block = 0; block < 16; block++) {
        u8* b = base + block * 16;
        u32 shift = (block + v + trial) % 16u;
        u32 filter = (block + v * 2u + trial) % 5u;
        b[0] = (u8)(shift | (filter << 4));
        b[1] = block == 0
                   ? (u8)SPU_ADPCM_LOOP_START
                   : (block == 15
                          ? (u8)(SPU_ADPCM_LOOP_END | SPU_ADPCM_LOOP_REPEAT)
                          : 0u);
      }
    }

    for (u32 v = 0; v < 4; v++) {
      u32 const base = v * SPU_VOICE_REG_SIZE;
      spu_write(&fast, base + SPU_VOICE_VOLL * 2u,
                (u16)(0x1800u + (v & 3u) * 0x200u), 2);
      spu_write(&fast, base + SPU_VOICE_VOLR * 2u,
                (u16)(0x1000u + ((trial + v) & 3u) * 0x300u), 2);
      spu_write(&fast, base + SPU_VOICE_PITCH * 2u,
                (u16)(0x0C00u + ((trial + v) & 7u) * 0x100u), 2);
      spu_write(&fast, base + SPU_VOICE_SSA * 2u, (u16)(v * 128u), 2);
      spu_write(&fast, base + SPU_VOICE_ADSR1 * 2u,
                (u16)((trial + v) & 0x0Fu | ((v + 1u) << 4) | ((v & 3u) << 8) |
                      (9u << 10) | (((trial >> v) & 1u) << 15)),
                2);
      spu_write(&fast, base + SPU_VOICE_ADSR2 * 2u,
                (u16)(0x10u | ((trial & 3u) << 6) | (0x10u << 8)), 2);
    }
    if (trial & 1) {
      spu_write(&fast, SPU_OFFSET_PMON0, 0x0002u, 2);
      spu_write(&fast, SPU_OFFSET_PMON1, 0u, 2);
    }
    if (trial & 2) {
      spu_write(&fast, SPU_OFFSET_NON0, 0x0004u, 2);
      spu_write(&fast, SPU_OFFSET_NON1, 0u, 2);
    }
    if (trial & 4) {
      spu_write(&fast, 1 * SPU_VOICE_REG_SIZE + SPU_VOICE_VOLL * 2u,
                (u16)(0x8000u | (12u << 2)), 2);
    }
    spu_write(&fast, SPU_OFFSET_MVOLL, 0x3FFFu, 2);
    spu_write(&fast, SPU_OFFSET_MVOLR, 0x3FFFu, 2);
    if (trial & 8) {
      spu_write(&fast, SPU_OFFSET_AVOLL, 0x7FFFu, 2);
      spu_write(&fast, SPU_OFFSET_AVOLR, 0x7FFFu, 2);
    }
    spu_write(&fast, SPU_OFFSET_SPUCNT, (trial & 8) ? 0xC001u : 0xC000u, 2);
    spu_write(&fast, SPU_OFFSET_KON0, 0x000Fu, 2);
    if (trial % 3 == 0) {
      // Same-sample KON/KOF cancellation must match scalar pending order.
      spu_write(&fast, SPU_OFFSET_KOF0, 0x0008u, 2);
    }

    SpuDiffCd cd_fast{};
    SpuDiffCd cd_ref{};
    if (trial & 8) {
      fast.cd_source.frame = spu_diff_cd_frame;
      fast.cd_source.frame_block = spu_diff_cd_block;
      fast.cd_source.ctx = &cd_fast;
    }
    mem_copy(&ref, &fast, (iz)sizeof(Spu));
    ref.sink = &sink_ref;
    if (trial & 8) {
      ref.cd_source.ctx = &cd_ref;
    }

    u32 frames = 61u + trial * 37u;
    spu_advance_frames(&fast, frames);
    spu_advance_frames_scalar(&ref, frames);
    check(cap_fast.frames == cap_ref.frames,
          "spu block frame count matches scalar");
    check(memcmp(cap_fast.samples, cap_ref.samples,
                 (iz)cap_fast.frames * 2 * (iz)sizeof(s16)) == 0,
          "spu block samples match scalar");
    check(spu_diff_state_equal(&fast, &ref), "spu block state matches scalar");
    if (trial & 8) {
      check(cd_fast.index == cd_ref.index,
            "spu block CD source consumption matches scalar");
    }
  }
  arena_destroy(arena);
}

void test_spu_transfer_bulk() {
  Arena* arena = arena_create(8 << 20);
  Spu fast{};
  Spu ref{};
  u8* ram_fast = push_array(arena, u8, SPU_RAM_SIZE);
  u8* ram_ref = push_array(arena, u8, SPU_RAM_SIZE);
  SpuAudioSink sink{};
  spu_init(&fast, ram_fast, &sink);
  spu_init(&ref, ram_ref, &sink);
  for (u32 i = 0; i < SPU_RAM_SIZE; i++) {
    ram_fast[i] = (u8)(i * 31u + 7u);
    ram_ref[i] = ram_fast[i];
  }

  u32 const starts[] = {
      0u,      2u, 4u, SPU_RAM_SIZE - 4u, SPU_RAM_SIZE - 2u, SPU_RAM_SIZE - 8u,
      0x12344u};
  u32 const counts[] = {1u, 3u, 129u};
  u32 values[160];
  for (u32 i = 0; i < countof(values); i++) {
    values[i] = 0x9E3779B9u * (i + 1u);
  }
  for (u32 start : starts) {
    for (u32 count : counts) {
      fast.transfer_current = start;
      ref.transfer_current = start;
      spu_transfer_write_words(&fast, values, count);
      for (u32 i = 0; i < count; i++) {
        spu_transfer_write_word(&ref, values[i]);
      }
      check(fast.transfer_current == ref.transfer_current,
            "spu bulk write cursor matches");
      check(memcmp(ram_fast, ram_ref, SPU_RAM_SIZE) == 0,
            "spu bulk write bytes match");

      u32 read_fast[160];
      u32 read_ref[160];
      fast.transfer_current = start;
      ref.transfer_current = start;
      spu_transfer_read_words(&fast, read_fast, count);
      for (u32 i = 0; i < count; i++) {
        read_ref[i] = spu_transfer_read_word(&ref);
      }
      check(memcmp(read_fast, read_ref, (iz)count * sizeof(u32)) == 0,
            "spu bulk read words match");
      check(fast.transfer_current == ref.transfer_current,
            "spu bulk read cursor matches");
    }
  }

  // Manual-write FIFO drain across the 512 KiB wrap.
  Spu fifo{};
  u8* ram_fifo = push_array(arena, u8, SPU_RAM_SIZE);
  u8* ram_expect = push_array(arena, u8, SPU_RAM_SIZE);
  SpuAudioSink fifo_sink{};
  spu_init(&fifo, ram_fifo, &fifo_sink);
  mem_zero(ram_expect, (iz)SPU_RAM_SIZE);
  spu_write(&fifo, SPU_OFFSET_TSA, (u16)((SPU_RAM_SIZE - 8) / 8), 2);
  for (u32 i = 0; i < 6; i++) {
    u16 half = (u16)(0x1200u + i * 0x33u);
    spu_write(&fifo, SPU_OFFSET_FIFO, half, 2);
    u32 addr = (SPU_RAM_SIZE - 8 + i * 2u) & SPU_RAM_MASK;
    ram_expect[addr] = (u8)(half & 0xFFu);
    ram_expect[(addr + 1u) & SPU_RAM_MASK] = (u8)(half >> 8);
  }
  spu_write(&fifo, SPU_OFFSET_SPUCNT, 0x0050u, 2); // ManualWrite + IRQ
  check(fifo.fifo_count == 0, "spu manual write drains the FIFO");
  check(memcmp(ram_fifo, ram_expect, SPU_RAM_SIZE) == 0,
        "spu FIFO drain wraps the transfer address");
  check(fifo.transfer_current == ((SPU_RAM_SIZE - 8 + 12) & SPU_RAM_MASK),
        "spu FIFO drain advances the transfer cursor");
  check(fifo.irq, "spu FIFO drain latches the transfer IRQ");

  arena_destroy(arena);
}
void test_cdrom_cdda_render() {
  Arena* arena = arena_create(1 << 20);
  Cdrom base{};
  base.atv[0] = 0x80;
  base.atv[2] = 0x80;
  base.playing = true;
  base.position_lba = 0;
  base.cdda_end_lba = 100;
  base.cdda_frame = 1;
  for (u32 i = 0; i < DISC_SECTOR_SIZE; i++) {
    base.cdda_sector[i] = (u8)(i * 7u + 3u);
  }
  Cdrom frame_player{};
  mem_copy(&frame_player, &base, (iz)sizeof(Cdrom));
  Cdrom bulk_player{};
  mem_copy(&bulk_player, &base, (iz)sizeof(Cdrom));
  // 600 frames starting at cdda_frame 1 crosses the 588-frame sector boundary.
  constexpr u32 CDDA_FRAMES = 600;
  s16 bulk[CDDA_FRAMES * 2];
  cdrom_cdda_render(&bulk_player, bulk, CDDA_FRAMES);
  bool samples_match = true;
  for (u32 i = 0; i < CDDA_FRAMES; i++) {
    s16 left = 0;
    s16 right = 0;
    cdrom_cdda_frame(&frame_player, &left, &right);
    samples_match =
        samples_match && bulk[i * 2] == left && bulk[i * 2 + 1] == right;
  }
  check(samples_match, "cdda render matches per-frame output");
  check(frame_player.cdda_frame == bulk_player.cdda_frame &&
            frame_player.position_lba == bulk_player.position_lba &&
            frame_player.position_lba == 1,
        "cdda render advances sector position identically");

  Cdrom xa_base{};
  xa_base.xa_active = true;
  xa_base.xa_frames = 400;
  xa_base.xa_phase = 0;
  xa_base.xa_step = (u32)((((u64)37800u << 16) + 44100u / 2u) / 44100u);
  xa_base.atv[0] = 0x80;
  xa_base.atv[2] = 0x80;
  for (u32 i = 0; i < CDROM_XA_FRAME_CAPACITY; i++) {
    xa_base.xa_left[i] = (s16)(i * 97u);
    xa_base.xa_right[i] = (s16)(-(s32)(i * 53u));
  }
  Cdrom xa_frame_player{};
  mem_copy(&xa_frame_player, &xa_base, (iz)sizeof(Cdrom));
  Cdrom xa_bulk_player{};
  mem_copy(&xa_bulk_player, &xa_base, (iz)sizeof(Cdrom));
  // 480 frames consumes the 400-frame queue (resampled to 467 output frames)
  // and renders the silence after it.
  constexpr u32 XA_FRAMES = 480;
  s16 xa_bulk[XA_FRAMES * 2];
  cdrom_cdda_render(&xa_bulk_player, xa_bulk, XA_FRAMES);
  bool xa_match = true;
  for (u32 i = 0; i < XA_FRAMES; i++) {
    s16 left = 0;
    s16 right = 0;
    cdrom_cdda_frame(&xa_frame_player, &left, &right);
    xa_match =
        xa_match && xa_bulk[i * 2] == left && xa_bulk[i * 2 + 1] == right;
  }
  check(xa_match, "xa render matches per-frame output");
  check(xa_frame_player.xa_phase == xa_bulk_player.xa_phase &&
            xa_frame_player.xa_active == xa_bulk_player.xa_active &&
            !xa_bulk_player.xa_active,
        "xa render advances phase and active state identically");

  // Ending playback at a sector boundary must take the same path in bulk.
  Cdrom ended{};
  ended.playing = true;
  ended.position_lba = 5;
  ended.cdda_end_lba = 5;
  ended.cdda_frame = 0;
  Cdrom ended_bulk{};
  mem_copy(&ended_bulk, &ended, (iz)sizeof(Cdrom));
  s16 ended_left = 0;
  s16 ended_right = 0;
  cdrom_cdda_frame(&ended, &ended_left, &ended_right);
  s16 ended_buffer[2] = {1, 1};
  cdrom_cdda_render(&ended_bulk, ended_buffer, 1);
  check(ended_left == ended_buffer[0] && ended_right == ended_buffer[1] &&
            ended.playing == ended_bulk.playing,
        "cdda render matches end-of-track transition");
  arena_destroy(arena);
}

void test_spu_cd_audio() {
  Arena* arena = arena_create(64 << 20);
  CdSink capture{};
  SpuAudioSink sink{
      .push = cd_sink_push,
      .ctx = &capture,
  };
  MachineConfig config{
      .audio_sink = &sink,
  };
  Machine* machine = machine_create(arena, config);

  CdFake fake{0x1000, 0x2000};
  machine->spu.cd_source.frame = cd_fake_frame;
  machine->spu.cd_source.ctx = &fake;
  check(!spu_sample_idle(&machine->spu),
        "active CD source keeps the SPU on exact samples");
  check(spu_next_observable_cycles(&machine->spu) ==
            spu_next_sample_cycles(&machine->spu),
        "active CD source keeps the sample deadline");
  machine->spu.regs[SPU_OFFSET_AVOLL >> 1] = 0x7FFF;
  machine->spu.regs[SPU_OFFSET_AVOLR >> 1] = 0x7FFF;
  machine->spu.control = 0;
  machine->spu.control_enable = 1;
  machine->spu.control_unmute = 1;
  machine->spu.control_i2sa_input = 1;

  spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  spu_flush(&machine->spu);
  check(capture.count == 1 && capture.frames[0][0] == 0x0FFF &&
            capture.frames[0][1] == 0x1FFF,
        "cd audio is mixed");

  machine->spu.control = 0; // voices disabled, CD still on
  machine->spu.control_i2sa_input = 1;
  spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  spu_flush(&machine->spu);
  check(capture.count == 2 && capture.frames[1][0] == 0x0FFF,
        "cd audio bypasses the spu enable and mute bits");

  machine->spu.control = 0; // gate off
  machine->spu.control_enable = 1;
  machine->spu.control_unmute = 1;
  spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  spu_flush(&machine->spu);
  check(capture.count == 3 && capture.frames[2][0] == 0,
        "cd input enable gates audio");

  machine->spu.control = 0;
  machine->spu.control_enable = 1;
  machine->spu.control_unmute = 1;
  machine->spu.control_i2sa_input = 1;
  machine->spu.regs[SPU_OFFSET_AVOLL >> 1] = 0x4000;
  machine->spu.regs[SPU_OFFSET_AVOLR >> 1] = 0x4000;
  spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  spu_flush(&machine->spu);
  check(capture.count == 4 && capture.frames[3][0] == 0x0800 &&
            capture.frames[3][1] == 0x1000,
        "cd volume scales the input");

  arena_destroy(arena);
}
