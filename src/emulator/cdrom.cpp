#include "cdrom.h"

#include "log.h"
#include "spu.h"
#include "str_format.h"

// CD-ROM decoder host interface. Register banks and bit layouts follow
// ps1_docs/cdr/cdromdrive.md ("CDROM Controller I/O Ports").

// Command metadata: parameter counts and pickup class.
// ps1_docs/cdr/cdromdrive.md, command list and "Command Pickup". A null name
// marks an unimplemented command.
enum : u8 {
  CDROM_PICKUP_NORMAL = 0,
  CDROM_PICKUP_INIT,
};

struct CdromCommandInfo {
  char const* name;
  u8 min_params;
  u8 max_params;
  u8 pickup;
};

static constexpr CdromCommandInfo CDROM_COMMANDS[0x1F] = {
    {nullptr, 0, 0, CDROM_PICKUP_NORMAL},     // 00h Sync
    {"Nop", 0, 0, CDROM_PICKUP_NORMAL},       // 01h
    {"Setloc", 3, 3, CDROM_PICKUP_NORMAL},    // 02h
    {"Play", 0, 1, CDROM_PICKUP_NORMAL},      // 03h
    {nullptr, 0, 0, CDROM_PICKUP_NORMAL},     // 04h Forward
    {nullptr, 0, 0, CDROM_PICKUP_NORMAL},     // 05h Backward
    {"ReadN", 0, 0, CDROM_PICKUP_NORMAL},     // 06h
    {"MotorOn", 0, 0, CDROM_PICKUP_NORMAL},   // 07h
    {"Stop", 0, 0, CDROM_PICKUP_NORMAL},      // 08h
    {"Pause", 0, 0, CDROM_PICKUP_NORMAL},     // 09h
    {"Init", 0, 0, CDROM_PICKUP_INIT},        // 0Ah
    {"Mute", 0, 0, CDROM_PICKUP_NORMAL},      // 0Bh
    {"Demute", 0, 0, CDROM_PICKUP_NORMAL},    // 0Ch
    {"Setfilter", 2, 2, CDROM_PICKUP_NORMAL}, // 0Dh
    {"Setmode", 1, 1, CDROM_PICKUP_NORMAL},   // 0Eh
    {"Getparam", 0, 0, CDROM_PICKUP_NORMAL},  // 0Fh
    {"GetlocL", 0, 0, CDROM_PICKUP_NORMAL},   // 10h
    {"GetlocP", 0, 0, CDROM_PICKUP_NORMAL},   // 11h
    {nullptr, 0, 0, CDROM_PICKUP_NORMAL},     // 12h ReadT
    {"GetTN", 0, 0, CDROM_PICKUP_NORMAL},     // 13h
    {"GetTD", 1, 1, CDROM_PICKUP_NORMAL},     // 14h
    {"SeekL", 0, 0, CDROM_PICKUP_NORMAL},     // 15h
    {"SeekP", 0, 0, CDROM_PICKUP_NORMAL},     // 16h
    {nullptr, 0, 0, CDROM_PICKUP_NORMAL},     // 17h SetClock
    {nullptr, 0, 0, CDROM_PICKUP_NORMAL},     // 18h GetClock
    {"Test", 1, 16, CDROM_PICKUP_NORMAL},     // 19h
    {"GetID", 0, 0, CDROM_PICKUP_NORMAL},     // 1Ah
    {"ReadS", 0, 0, CDROM_PICKUP_NORMAL},     // 1Bh
    {"Reset", 0, 0, CDROM_PICKUP_NORMAL},     // 1Ch
    {"GetQ", 2, 2, CDROM_PICKUP_NORMAL},      // 1Dh
    {"ReadTOC", 0, 0, CDROM_PICKUP_NORMAL},   // 1Eh
};

static CdromCommandInfo const& cdrom_command_info(u8 command) {
  static constexpr CdromCommandInfo UNKNOWN = {nullptr, 0, 0,
                                               CDROM_PICKUP_NORMAL};
  return command < 0x1F ? CDROM_COMMANDS[command] : UNKNOWN;
}

static u32 cdrom_pickup_cycles(Cdrom const* cdrom,
                               CdromCommandInfo const& info) {
  u32 cycles = info.pickup == CDROM_PICKUP_INIT ? CDROM_INIT_CYCLES
                                                : CDROM_COMMAND_CYCLES;
  if (cdrom->disc.present) {
    cycles += CDROM_DISC_PICKUP_EXTRA;
  }
  return cycles;
}

static u8 cdrom_hsts(Cdrom const* cdrom) {
  u8 value = (u8)(cdrom->bank & 3u);
  if (cdrom->param_count == 0) {
    value |= 0x08; // PRMEMPT
  }
  if (cdrom->param_count < CDROM_PARAM_SIZE) {
    value |= 0x10; // PRMWRDY
  }
  if (cdrom->result_read < cdrom->result_count) {
    value |= 0x20; // RSLRRDY
  }
  if (cdrom->xa_active) {
    value |= 0x04; // ADPBUSY
  }
  if (cdrom->data_request) {
    value |= 0x40; // DRQSTS
  }
  if (cdrom->busy) {
    value |= 0x80; // BUSYSTS
  }
  return value;
}

static u8 cdrom_read_result(Cdrom* cdrom) {
  if (cdrom->result_count == 0) {
    return 0;
  }
  // The response is padded with zeros to 16 bytes and then repeats from the
  // first byte until a new response arrives.
  // ps1_docs/cdr/cdromdrive.md, RESULT.
  u32 index = (u32)cdrom->result_read % 16u;
  cdrom->result_read++;
  return index < cdrom->result_count ? cdrom->result[index] : 0;
}
static u8 cdrom_read_data(Cdrom* cdrom) {
  if (cdrom->data_request && cdrom->data_pos < cdrom->data_len) {
    u8 value = cdrom->data[cdrom->data_pos++];
    if (cdrom->data_pos >= cdrom->data_len) {
      cdrom->data_request = false;
    }
    return value;
  }

  // Reading past the window repeats a byte near its end; 8 bytes back in
  // 2048-byte mode and 4 bytes back in 2340-byte mode.
  // ps1_docs/cdr/cdromdrive.md, RDDATA.
  if (cdrom->data_len > 0 && cdrom->data_pos >= cdrom->data_len) {
    u16 pad = cdrom->data_len == DISC_DATA_WINDOW_SIZE ? 4 : 8;
    if (cdrom->data_len >= pad) {
      return cdrom->data[cdrom->data_len - pad];
    }
  }
  return 0;
}

static u8 cdrom_read_byte(Cdrom* cdrom, u32 offset) {
  switch (offset) {
  case 0:
    return cdrom_hsts(cdrom);
  case 1: {
    u8 value = cdrom_read_result(cdrom);
    return value;
  }
  case 2:
    return cdrom_read_data(cdrom);
  case 3:
    if (cdrom->bank == 0 || cdrom->bank == 2) {
      return (u8)(cdrom->hintmsk | 0xE0);
    }
    return (u8)(cdrom->cause | 0xE0);
  default:
    return 0;
  }
}

u32 cdrom_read(Cdrom* cdrom, u32 offset, u32 width) {
  DCHECK(cdrom);
  if (width == 0) {
    return 0;
  }

  // The two FIFOs return one byte per access; a wider access reads that
  // many successive bytes. Other registers repeat their byte because the
  // BIU auto-increment is off. ps1_docs/cdr/cdromdrive.md, "Misc".
  if (offset == 1 || offset == 2) {
    u32 value = 0;
    for (u32 i = 0; i < width; i++) {
      value |= (u32)cdrom_read_byte(cdrom, offset) << (i * 8);
    }
    return value;
  }

  u32 byte = cdrom_read_byte(cdrom, offset);
  u32 value = 0;
  for (u32 i = 0; i < width; i++) {
    value |= byte << (i * 8);
  }
  return value;
}

[[maybe_unused]] static void cdrom_store_response(CdromResponse* response,
                                                  u8 cause, u8 const* bytes,
                                                  u8 count) {
  if (count > CDROM_RESULT_SIZE) {
    count = CDROM_RESULT_SIZE;
  }
  response->cause = cause;
  response->count = count;
  mem_copy(response->bytes, bytes, count);
}

// One trace line for a cause and its result bytes: the log formatter writes
// into a fixed buffer, so the bytes are laid out there first.
static void cdrom_trace_line(char const* label, u8 cause, u8 const* bytes,
                             u8 count) {
  char buffer[128];
  char* out =
      std::format_to_n(buffer, sizeof(buffer), "{} irq {}:", label, cause).out;
  u8 shown = count < CDROM_RESULT_SIZE ? count : (u8)CDROM_RESULT_SIZE;
  for (u8 i = 0; i < shown; i++) {
    if (sizeof(buffer) - (size_t)(out - buffer) < 4) {
      break;
    }
    out = std::format_to_n(out, sizeof(buffer) - (size_t)(out - buffer),
                           " {:02x}", bytes[i])
              .out;
  }
  LOG_DEBUG(Cdrom, "{}", Str{buffer, (iz)(out - buffer)});
}

[[maybe_unused]] static void cdrom_push_response(Cdrom* cdrom, u8 cause,
                                                 u8 const* bytes, u8 count) {
  if (cdrom->pending_count >= CDROM_RESPONSE_QUEUE) {
    return;
  }
  if (cdrom->trace) {
    cdrom_trace_line("response", cause, bytes, count);
  }
  cdrom_store_response(&cdrom->pending[cdrom->pending_count++], cause, bytes,
                       count);
}

// Drive-generated causes wait in their own queue so they cannot displace a
// command response. The oldest held cause is dropped when the queue is full.
static void cdrom_push_drive_cause(Cdrom* cdrom, u8 cause, u8 const* bytes,
                                   u8 count) {
  if (cdrom->trace) {
    cdrom_trace_line("drive cause", cause, bytes, count);
  }
  if (cdrom->drive_pending_count >= CDROM_DRIVE_QUEUE) {
    if (cdrom->trace) {
      LOG_DEBUG(Cdrom, "drive cause queue full, dropping oldest");
    }
    mem_move(&cdrom->drive_pending[0], &cdrom->drive_pending[1],
             (iz)sizeof(CdromResponse) * (CDROM_DRIVE_QUEUE - 1));
    cdrom->drive_pending_count = CDROM_DRIVE_QUEUE - 1;
  }
  cdrom_store_response(&cdrom->drive_pending[cdrom->drive_pending_count++],
                       cause, bytes, count);
}

// A queued response becomes visible only when the previous cause is cleared.
// Command responses win; drive causes wait for the spacing timer.
static void cdrom_deliver_response(Cdrom* cdrom) {
  if (cdrom->cause != CDROM_CAUSE_NONE) {
    return;
  }

  CdromResponse response;
  if (cdrom->pending_count > 0) {
    response = cdrom->pending[0];
    if (cdrom->pending_count > 1) {
      mem_move(&cdrom->pending[0], &cdrom->pending[1],
               (iz)sizeof(CdromResponse) * (cdrom->pending_count - 1));
    }
    cdrom->pending_count--;
  } else if (cdrom->drive_pending_count > 0) {
    if (cdrom->interrupt_spacing != 0) {
      return;
    }
    response = cdrom->drive_pending[0];
    if (cdrom->drive_pending_count > 1) {
      mem_move(&cdrom->drive_pending[0], &cdrom->drive_pending[1],
               (iz)sizeof(CdromResponse) * (cdrom->drive_pending_count - 1));
    }
    cdrom->drive_pending_count--;
  } else {
    return;
  }

  cdrom->result_count = response.count;
  cdrom->result_read = 0;
  mem_copy(cdrom->result, response.bytes, response.count);
  cdrom->cause = response.cause;
  cdrom->interrupt_spacing = CDROM_INTERRUPT_SPACING;

  // The Init completion is now visible, so a further Init may run again.
  if (response.cause == CDROM_CAUSE_COMPLETE) {
    cdrom->init_pending = false;
  }
}

// XA sectors are queued raw at delivery and decoded on consumption, so the
// pacing of SPU frame generation (guest-cycle or host-clock bursts) cannot
// overwrite the sector being played. ps1_docs/cdr/cdromformat.md, interleave.
static void cdrom_xa_clear(Cdrom* cdrom) {
  ring_clear(&cdrom->xa_queue);
  cdrom->xa_frames = 0;
  cdrom->xa_phase = 0;
  cdrom->xa_prime = 0;
  cdrom->xa_started = false;
  cdrom->xa_active = false;
}

static void cdrom_xa_enqueue(Cdrom* cdrom, DiscSector const* sector) {
  // The first sector of a stream (nothing popped since the last clear)
  // primes one sector of lag so consumption stays behind production by
  // more than any single consumption burst. Later idle enqueues mid-stream
  // (consumption caught up, then a delivery) do not re-prime: the queued
  // sector itself provides the lag, and re-priming would insert a spurious
  // pause of a full priming interval.
  bool const idle = (cdrom->xa_phase >> 16) >= cdrom->xa_frames &&
                    ring_empty(&cdrom->xa_queue) && !cdrom->xa_started;
  ring_push_drop_oldest(&cdrom->xa_queue, sector);
  cdrom->xa_active = true;
  if (idle) {
    cdrom->xa_prime = CDROM_XA_PRIME_FRAMES;
  }
}

static void cdrom_reset_decoder(Cdrom* cdrom) {
  // CHPRST resets the decoder chip only: the HC05, the spinning motor, the
  // head position, and the active read/play phase all survive. Only the
  // decoder-side registers and buffers return to their reset state.
  // ps1_docs/cdr/cdromdrive.md, HCLRCTL.
  cdrom->bank = 0;
  cdrom->hintmsk = 0;
  cdrom->hchpctl = 0;
  cdrom->param_count = 0;
  cdrom->atv[0] = 0x80;
  cdrom->atv[1] = 0;
  cdrom->atv[2] = 0x80;
  cdrom->atv[3] = 0;
  cdrom->cdda_muted = false;
  cdrom_xa_clear(cdrom);
  cdrom->data_len = 0;
  cdrom->data_pos = 0;
  cdrom->data_pending = false;
  cdrom->data_request = false;
  cdrom->result_count = 0;
  cdrom->result_read = 0;
  cdrom->cause = CDROM_CAUSE_NONE;
  cdrom->pending_count = 0;
  cdrom->drive_pending_count = 0;
}

static void cdrom_write_hclrctl(Cdrom* cdrom, u8 value) {
  if ((value & 0x80u) != 0) { // CHPRST resets the decoder
    cdrom_reset_decoder(cdrom);
    return;
  }
  if ((value & 0x40u) != 0) { // CLRPRM
    cdrom->param_count = 0;
  }
  if ((value & 0x1Fu) != 0) {
    // HINTSTS bits 0-2 hold the interrupt type as a value, but the clear
    // bits map to the individual INT lines. Clearing only part of the
    // current type can therefore leave the remaining bits as another
    // cause. ps1_docs/cdr/cdromdrive.md, HCLRCTL.
    u8 const clear = (u8)(value & 0x07u);
    bool const changed = (clear & cdrom->cause) != 0;
    cdrom->cause = (u8)(cdrom->cause & ~clear);
    if (changed && cdrom->cause == CDROM_CAUSE_NONE) {
      // The result FIFO stays readable until the next response arrives;
      // the HC05 needs a main-loop pass before it posts that response.
      cdrom->promote_timer = CDROM_PROMOTE_CYCLES;
    }
  }
}

static void cdrom_write_hchpctl(Cdrom* cdrom, u8 value) {
  cdrom->hchpctl = value;
  if ((value & 0x80u) != 0 && cdrom->data_pending) { // BFRD
    cdrom->data_pos = 0;
    cdrom->data_request = true;
    cdrom->data_pending = false;
  }
}

static void cdrom_begin_command(Cdrom* cdrom, u8 command) {
  CdromCommandInfo const& info = cdrom_command_info(command);
  u32 pickup = cdrom_pickup_cycles(cdrom, info);

  if (cdrom->busy) {
    // A second command while one is latched: keep the one that needs more
    // parameters, otherwise the latched command stays and reports the
    // incorrect-parameter error. Reference emulators use the same rule.
    CdromCommandInfo const& pending = cdrom_command_info(cdrom->command);
    bool const replace = info.name == nullptr || pending.name == nullptr ||
                         info.min_params >= pending.min_params;
    if (!replace) {
      if (cdrom->trace) {
        LOG_DEBUG(Cdrom, "drop command {:02x} while {:02x} is pending", command,
                  cdrom->command);
      }
      cdrom->param_count = 0;
      return;
    }
    // The replacement inherits the pickup time the previous command spent.
    u32 const elapsed = cdrom->command_pickup > cdrom->command_timer
                            ? cdrom->command_pickup - cdrom->command_timer
                            : 0;
    pickup = pickup > elapsed ? pickup - elapsed : 1;
  }

  cdrom->command = command;
  cdrom->busy = true;
  cdrom->command_pickup = pickup;
  cdrom->command_timer = pickup;
}

void cdrom_write(Cdrom* cdrom, u32 offset, u32 value, u32 width) {
  DCHECK(cdrom);
  (void)width;

  // On-die MMIO stores arrive as a 32-bit write shifted into the addressed
  // byte lane; recover the byte and dispatch on the register offset.
  u32 shift = (offset & 3u) * 8u;
  u32 data = shift ? value >> shift : value;

  switch (offset) {
  case 0:
    cdrom->bank = (u8)(data & 3u);
    break;
  case 1:
    if (cdrom->bank == 0) { // COMMAND
      cdrom_begin_command(cdrom, (u8)data);
    } else if (cdrom->bank == 3) { // ATV2 (R->R)
      cdrom->atv[2] = (u8)data;
    }
    break;
  case 2:
    if (cdrom->bank == 0) { // PARAMETER
      if (cdrom->param_count < CDROM_PARAM_SIZE) {
        cdrom->param[cdrom->param_count++] = (u8)data;
      }
    } else if (cdrom->bank == 1) { // HINTMSK
      cdrom->hintmsk = (u8)(data & 0x1Fu);
    } else if (cdrom->bank == 2) { // ATV0 (L->L)
      cdrom->atv[0] = (u8)data;
    } else if (cdrom->bank == 3) { // ATV3 (R->L)
      cdrom->atv[3] = (u8)data;
    }
    break;
  case 3:
    if (cdrom->bank == 0) { // HCHPCTL
      cdrom_write_hchpctl(cdrom, (u8)data);
    } else if (cdrom->bank == 1) { // HCLRCTL
      cdrom_write_hclrctl(cdrom, (u8)data);
    } else if (cdrom->bank == 2) { // ATV1 (L->R)
      cdrom->atv[1] = (u8)data;
    }
    break;
  default:
    break;
  }
}

void cdrom_reset(Cdrom* cdrom) {
  DCHECK(cdrom);

  // `disc` and `region` are configuration before `bank`; everything after
  // `bank` is drive decoder state, except `trace` which is a host option.
  bool const trace = cdrom->trace;
  iz const state_offset = (iz)((u8*)&cdrom->bank - (u8*)cdrom);
  mem_zero(&cdrom->bank, (iz)sizeof(*cdrom) - state_offset);
  cdrom->trace = trace;
  cdrom->stat = 0;
  cdrom->last_data_lba = 0xFFFFFFFFu;
  cdrom->atv[0] = 0x80;
  cdrom->atv[2] = 0x80;
}

void cdrom_init(Cdrom* cdrom, Disc const* disc, ConsoleRegion region) {
  CHECK(cdrom);
  mem_zero(&cdrom->disc, (iz)sizeof(cdrom->disc));
  if (disc && disc->present) {
    cdrom->disc = *disc;
  }
  cdrom->region = region;
  cdrom->trace = false;
  cdrom_reset(cdrom);
}

bool cdrom_irq_level(Cdrom const* cdrom) {
  DCHECK(cdrom);
  return (cdrom->cause & cdrom->hintmsk) != 0;
}

u32 cdrom_read_word(Cdrom* cdrom) {
  DCHECK(cdrom);
  if (cdrom->data_request && cdrom->data_pos + 4 <= cdrom->data_len) {
    u32 value;
    mem_copy(&value, cdrom->data + cdrom->data_pos, (iz)sizeof(value));
    cdrom->data_pos += 4;
    if (cdrom->data_pos >= cdrom->data_len) {
      cdrom->data_request = false;
    }
    return value;
  }
  u32 value = 0;
  for (u32 i = 0; i < 4; i++) {
    value |= (u32)cdrom_read_data(cdrom) << (i * 8);
  }
  return value;
}

// Command execution and sector delivery are added by the following tasks.
static void cdrom_region_string(Cdrom const* cdrom, u8 const** text,
                                u8* length) {
  switch (cdrom->region) {
  case DiscRegion::Europe:
    *text = (u8 const*)"for Europe";
    *length = 10;
    break;
  case DiscRegion::Japan:
    *text = (u8 const*)"for Japan";
    *length = 9;
    break;
  default:
    *text = (u8 const*)"for U/C";
    *length = 7;
    break;
  }
}

static void cdrom_error(Cdrom* cdrom, u8 status, u8 error) {
  u8 response[2] = {(u8)(status | CDROM_STAT_ERROR), error};
  cdrom_push_response(cdrom, CDROM_CAUSE_ERROR, response, 2);
}

static void cdrom_seek_complete(Cdrom* cdrom) {
  cdrom->seeking = false;
  cdrom->stat_seeking = 0;
  cdrom->stat_motor = 1;
  cdrom->position_lba = cdrom->target_lba;
  cdrom->position_valid = true;

  if (cdrom->play_after_seek) {
    // Play's implicit seek: no completion cause, just start playback.
    cdrom->play_after_seek = false;
    iz track = disc_track_at(&cdrom->disc, cdrom->target_lba);
    if (track >= 0) {
      cdrom->cdda_end_lba = cdrom->disc.tracks[track].end_lba;
    }
    cdrom->reading = false;
    cdrom->playing = true;
    cdrom->cdda_frame = 0;
    cdrom->sector_timer = 0;
    cdrom_xa_clear(cdrom);
    cdrom->stat_seeking = 0;
    cdrom->stat_reading = 0;
    cdrom->stat_playing = 1;
    cdrom->stat_motor = 1;
    return;
  }

  if (cdrom->read_after_seek) {
    // ReadN/ReadS seek implicitly and produce no completion cause: the
    // first data-ready follows the seek.
    cdrom->read_after_seek = false;
    cdrom->reading = true;
    cdrom->sector_timer = cdrom->mode_double_speed ? CDROM_SECTOR_CYCLES / 2
                                                   : CDROM_SECTOR_CYCLES;
    cdrom_xa_clear(cdrom);
    cdrom->stat_reading = 1;
    return;
  }

  cdrom_xa_clear(cdrom);
  u8 stat = cdrom->stat;
  cdrom_push_response(cdrom, CDROM_CAUSE_COMPLETE, &stat, 1);
}

static void cdrom_execute(Cdrom* cdrom, u8 command, u8 const* params,
                          u8 count) {
  CdromCommandInfo const& info = cdrom_command_info(command);
  if (info.name == nullptr || count < info.min_params ||
      count > info.max_params) {
    // Unimplemented commands report 40h; a known command with the wrong
    // parameter count reports 20h.
    cdrom_error(cdrom, cdrom->stat, info.name == nullptr ? 0x40 : 0x20);
    return;
  }

  switch (command) {
  case CDROM_CMD_NOP: {
    u8 stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
    break;
  }
  case CDROM_CMD_SETLOC: {
    DiscMsf msf{params[0], params[1], params[2]};
    u32 lba = 0;
    if (!disc_msf_to_lba(msf, &lba)) {
      cdrom_error(cdrom, cdrom->stat, 0x10);
      break;
    }
    cdrom->target_lba = lba;
    cdrom->setloc_pending = true;
    u8 stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
    break;
  }
  case CDROM_CMD_PLAY: {
    u8 track_number = 0;
    if (count >= 1) {
      if (!disc_bcd_valid(params[0])) {
        cdrom_error(cdrom, cdrom->stat, 0x10);
        break;
      }
      track_number = disc_from_bcd(params[0]);
    }

    iz start_track = -1;
    u32 start_lba = 0;
    bool have_start = false;

    if (track_number != 0) {
      for (iz i = 0; i < cdrom->disc.track_count; i++) {
        if (cdrom->disc.tracks[i].number == track_number) {
          start_track = i;
          break;
        }
      }
      if (start_track < 0) {
        // Parameters above the last track restart the current track.
        if (cdrom->position_valid) {
          start_track = disc_track_at(&cdrom->disc, cdrom->position_lba);
        }
      }
      if (start_track >= 0) {
        start_lba = cdrom->disc.tracks[start_track].start_lba;
        have_start = true;
      }
    } else if (cdrom->setloc_pending) {
      start_lba = cdrom->target_lba;
      start_track = disc_track_at(&cdrom->disc, start_lba);
      have_start = true;
    } else if (cdrom->position_valid) {
      start_lba = cdrom->position_lba;
      start_track = disc_track_at(&cdrom->disc, start_lba);
      have_start = true;
    }

    if (!have_start || start_track < 0 ||
        cdrom->disc.tracks[start_track].mode != DiscTrackMode::Audio) {
      cdrom_error(cdrom, cdrom->stat, 0x10);
      break;
    }

    // Play seeks like SeekP, then starts playback at the seeked location.
    // ps1_docs/cdr/cdromdrive.md, Play/SeekP
    cdrom->setloc_pending = false;
    cdrom->reading = false;
    cdrom->playing = false;
    cdrom->seeking = true;
    cdrom->read_after_seek = false;
    cdrom->play_after_seek = true;
    cdrom->motor_on = true;
    cdrom->target_lba = start_lba;
    cdrom->seek_timer = CDROM_SEEK_CYCLES;
    cdrom->sector_timer = 0;
    cdrom->stat_reading = 0;
    cdrom->stat_playing = 0;
    cdrom->stat_seeking = 1;
    cdrom->stat_motor = 1;
    u8 stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
    break;
  }
  case CDROM_CMD_SEEKL:
  case CDROM_CMD_SEEKP: {
    if (cdrom->target_lba >= cdrom->disc.lead_out_lba) {
      cdrom_error(cdrom, (u8)(cdrom->stat | CDROM_STAT_SEEK_ERROR), 0x04);
      break;
    }
    cdrom->reading = false;
    cdrom->playing = false;
    cdrom->seeking = true;
    cdrom->read_after_seek = false;
    cdrom->play_after_seek = false;
    cdrom->setloc_pending = false;
    cdrom->motor_on = true;
    cdrom->seek_timer = CDROM_SEEK_CYCLES;
    cdrom->position_lba = cdrom->target_lba;
    cdrom->stat_reading = 0;
    cdrom->stat_playing = 0;
    cdrom->stat_seeking = 1;
    cdrom->stat_motor = 1;
    u8 stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
    break;
  }
  case CDROM_CMD_GETLOCL: {
    bool explicit_seek = cdrom->seeking && !cdrom->read_after_seek;
    if (!cdrom->motor_on || !cdrom->position_valid || explicit_seek) {
      cdrom_error(cdrom, cdrom->stat, 0x80);
      break;
    }
    u32 lba = (cdrom->reading && cdrom->last_data_lba != 0xFFFFFFFFu)
                  ? cdrom->last_data_lba
                  : cdrom->position_lba;
    DiscSector sector;
    if (!disc_read_sector(&cdrom->disc, lba, &sector) || sector.mode == 0) {
      cdrom_error(cdrom, cdrom->stat, 0x80);
      break;
    }
    u8 response[8];
    mem_copy(response, sector.raw + 12, 4);
    mem_copy(response + 4, sector.raw + 16, 4);
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, response, 8);
    break;
  }
  case CDROM_CMD_GETLOCP: {
    // GetlocP reads subchannel Q, which works during a seek and reports the
    // head position, one sector ahead of the last delivered data sector.
    // It only fails while the drive is spun down.
    // ps1_docs/cdr/cdromdrive.md, GetlocP.
    if (!cdrom->motor_on) {
      cdrom_error(cdrom, cdrom->stat, 0x80);
      break;
    }
    u32 lba = cdrom->position_lba;
    DiscPosition position{};
    if (!disc_position(&cdrom->disc, lba, &position)) {
      cdrom_error(cdrom, cdrom->stat, 0x80);
      break;
    }
    u8 response[8] = {position.track,           position.index,
                      position.relative.minute, position.relative.second,
                      position.relative.frame,  position.absolute.minute,
                      position.absolute.second, position.absolute.frame};
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, response, 8);
    break;
  }
  case CDROM_CMD_GETTN: {
    if (cdrom->disc.track_count == 0) {
      cdrom_error(cdrom, cdrom->stat, 0x10);
      break;
    }
    u8 response[3] = {
        cdrom->stat,
        disc_to_bcd(cdrom->disc.tracks[0].number),
        disc_to_bcd(cdrom->disc.tracks[cdrom->disc.track_count - 1].number),
    };
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, response, 3);
    break;
  }
  case CDROM_CMD_GETTD: {
    if (!disc_bcd_valid(params[0])) {
      cdrom_error(cdrom, cdrom->stat, 0x10);
      break;
    }
    u32 track_number = disc_from_bcd(params[0]);
    u32 lba = cdrom->disc.lead_out_lba;
    if (track_number != 0) {
      iz index = -1;
      for (iz i = 0; i < cdrom->disc.track_count; i++) {
        if (cdrom->disc.tracks[i].number == track_number) {
          index = i;
          break;
        }
      }
      if (index < 0) {
        cdrom_error(cdrom, cdrom->stat, 0x10);
        break;
      }
      lba = cdrom->disc.tracks[index].start_lba;
    }
    DiscMsf msf = disc_lba_to_msf(lba);
    u8 response[3] = {cdrom->stat, msf.minute, msf.second};
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, response, 3);
    break;
  }
  case CDROM_CMD_READN:
  case CDROM_CMD_READS: {
    // Audio sectors need CDDA enabled in Setmode bit 0.
    // ps1_docs/cdr/cdromdrive.md, Read Commands.
    if (cdrom->mode_cdda == 0) {
      u32 check_lba =
          cdrom->setloc_pending ? cdrom->target_lba : cdrom->position_lba;
      iz track = disc_track_at(&cdrom->disc, check_lba);
      if (track >= 0 &&
          cdrom->disc.tracks[track].mode == DiscTrackMode::Audio) {
        cdrom_error(cdrom, cdrom->stat, 0x40);
        break;
      }
    }

    // Without an unprocessed Setloc, an active read keeps delivering.
    if (cdrom->reading && !cdrom->setloc_pending) {
      u8 stat = cdrom->stat;
      cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
      break;
    }

    if (!cdrom->setloc_pending && cdrom->position_valid) {
      // Resume from the current/pause position.
      cdrom->target_lba = cdrom->position_lba;
    }
    cdrom->setloc_pending = false;
    cdrom->playing = false;
    cdrom->reading = false;
    cdrom->seeking = true;
    cdrom->read_after_seek = true;
    cdrom->play_after_seek = false;
    cdrom->motor_on = true;
    cdrom->seek_timer = CDROM_SEEK_CYCLES;
    cdrom->stat_reading = 0;
    cdrom->stat_playing = 0;
    cdrom->stat_seeking = 1;
    cdrom->stat_motor = 1;
    u8 stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
    break;
  }
  case CDROM_CMD_MOTORON: {
    // ps1_docs/cdr/cdromdrive.md, MotorOn: works only while the motor is
    // off, and does not pause reading or playback.
    if (!cdrom->disc.present) {
      cdrom_error(cdrom, cdrom->stat, 0x80);
      break;
    }
    if (cdrom->motor_on) {
      cdrom_error(cdrom, cdrom->stat, 0x20);
      break;
    }
    cdrom->motor_on = true;
    cdrom->stat_motor = 1;
    u8 ack_stat = cdrom->stat;
    u8 complete_stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &ack_stat, 1);
    cdrom_push_response(cdrom, CDROM_CAUSE_COMPLETE, &complete_stat, 1);
    break;
  }
  case CDROM_CMD_PAUSE: {
    // A seek in progress cannot be paused. This covers explicit SeekL/SeekP
    // and the implicit seek of ReadN/ReadS/Play.
    // ps1_docs/cdr/cdromdrive.md, Pause.
    if (cdrom->seeking) {
      cdrom_error(cdrom, cdrom->stat, 0x80);
      break;
    }
    u8 ack_stat = cdrom->stat;
    cdrom->reading = false;
    cdrom->playing = false;
    cdrom->read_after_seek = false;
    cdrom_xa_clear(cdrom);
    cdrom->sector_timer = 0;
    cdrom->stat_reading = 0;
    cdrom->stat_playing = 0;
    cdrom->stat_seeking = 0;
    cdrom->stat_motor = 1;
    u8 complete_stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &ack_stat, 1);
    cdrom_push_response(cdrom, CDROM_CAUSE_COMPLETE, &complete_stat, 1);
    break;
  }
  case CDROM_CMD_STOP: {
    u8 ack_stat = cdrom->stat;
    cdrom->reading = false;
    cdrom->playing = false;
    cdrom->seeking = false;
    cdrom->read_after_seek = false;
    cdrom->play_after_seek = false;
    cdrom->setloc_pending = false;
    cdrom_xa_clear(cdrom);
    cdrom->position_valid = false;
    cdrom->motor_on = false;
    cdrom->sector_timer = 0;
    cdrom->stat_reading = 0;
    cdrom->stat_playing = 0;
    cdrom->stat_seeking = 0;
    cdrom->stat_motor = 0;
    cdrom->position_lba = 0;
    u8 complete_stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &ack_stat, 1);
    cdrom_push_response(cdrom, CDROM_CAUSE_COMPLETE, &complete_stat, 1);
    break;
  }
  case CDROM_CMD_MUTE:
  case CDROM_CMD_DEMUTE: {
    cdrom->cdda_muted = command == CDROM_CMD_MUTE;
    u8 stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
    break;
  }
  case CDROM_CMD_RESET: {
    cdrom->reading = false;
    cdrom->playing = false;
    cdrom->seeking = false;
    cdrom->read_after_seek = false;
    cdrom->play_after_seek = false;
    cdrom->setloc_pending = false;
    cdrom->position_valid = false;
    cdrom_xa_clear(cdrom);
    cdrom->sector_timer = 0;
    cdrom->stat = 0;
    cdrom->position_lba = 0;
    u8 stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
    break;
  }
  case CDROM_CMD_READTOC: {
    // Reread the current session's TOC without a reset. The command returns
    // only status; GetTN/GetTD supply the table itself.
    // ps1_docs/cdr/cdromdrive.md, ReadTOC.
    cdrom->reading = false;
    cdrom->playing = false;
    cdrom->seeking = false;
    cdrom->read_after_seek = false;
    cdrom->play_after_seek = false;
    cdrom->setloc_pending = false;
    cdrom_xa_clear(cdrom);
    cdrom->sector_timer = 0;
    cdrom->stat_reading = 0;
    cdrom->stat_playing = 0;
    cdrom->stat_seeking = 0;
    cdrom->stat_motor = 1;
    u8 stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
    cdrom_push_response(cdrom, CDROM_CAUSE_COMPLETE, &stat, 1);
    break;
  }
  case CDROM_CMD_SETMODE: {
    cdrom->mode = params[0];
    u8 stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
    break;
  }
  case CDROM_CMD_SETFILTER: {
    cdrom->filter_file = params[0];
    cdrom->filter_channel = params[1];
    u8 stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
    break;
  }
  case CDROM_CMD_GETID: {
    if (cdrom->disc.present) {
      // GetID spins the drive up before it reports.
      cdrom->motor_on = true;
      cdrom->stat_motor = 1;
    }
    u8 ack_stat = cdrom->stat;
    u8 response[8] = {cdrom->stat, 0x00, 0x20, 0x00, 'S', 'C', 'E', 'A'};
    if (cdrom->region == ConsoleRegion::Europe) {
      response[7] = 'E';
    } else if (cdrom->region == ConsoleRegion::Japan) {
      response[7] = 'I';
    }
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &ack_stat, 1);
    cdrom_push_response(cdrom, CDROM_CAUSE_COMPLETE, response, 8);
    break;
  }
  case CDROM_CMD_GETPARAM: {
    u8 response[5] = {cdrom->stat, cdrom->mode, 0x00, cdrom->filter_file,
                      cdrom->filter_channel};
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, response, 5);
    break;
  }
  case CDROM_CMD_TEST: {
    u8 subfunction = params[0];
    if (subfunction == 0x20) {
      u8 response[4] = {0x95, 0x07, 0x24, 0xC1};
      cdrom_push_response(cdrom, CDROM_CAUSE_ACK, response, 4);
    } else if (subfunction == 0x21) {
      u8 switches = cdrom->motor_on ? 0x00 : 0x01; // head at POS0 when stopped
      cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &switches, 1);
    } else if (subfunction == 0x22) {
      u8 const* text = nullptr;
      u8 length = 0;
      cdrom_region_string(cdrom, &text, &length);
      cdrom_push_response(cdrom, CDROM_CAUSE_ACK, text, length);
    } else {
      u8 response[2] = {(u8)(cdrom->stat | CDROM_STAT_ERROR), 0x10};
      cdrom_push_response(cdrom, CDROM_CAUSE_ERROR, response, 2);
    }
    break;
  }
  case CDROM_CMD_INIT: {
    // A second Init is silently dropped while the first one's completion is
    // still queued. ps1_docs/cdr/cdromdrive.md, Init.
    if (cdrom->init_pending) {
      break;
    }
    u8 ack_stat = cdrom->stat;
    cdrom->reading = false;
    cdrom->playing = false;
    cdrom->seeking = false;
    cdrom->read_after_seek = false;
    cdrom->play_after_seek = false;
    cdrom->setloc_pending = false;
    cdrom->position_valid = false;
    cdrom->motor_on = true;
    cdrom->mode = 0x20;
    cdrom_xa_clear(cdrom);
    cdrom->stat_reading = 0;
    cdrom->stat_playing = 0;
    cdrom->stat_seeking = 0;
    cdrom->stat_motor = 1;
    cdrom->init_pending = true;
    u8 complete_stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &ack_stat, 1);
    cdrom_push_response(cdrom, CDROM_CAUSE_COMPLETE, &complete_stat, 1);
    break;
  }
  case CDROM_CMD_GETQ: {
    u8 adr = (u8)(params[0] & 0x0Fu);
    u8 point = params[1];
    if (!cdrom->motor_on) {
      cdrom_error(cdrom, cdrom->stat, 0x80);
      break;
    }
    if (adr != 1) {
      cdrom_error(cdrom, cdrom->stat, 0x10);
      break;
    }

    u32 lba = 0;
    u8 control = 0;
    if (point == 0xA2) {
      lba = cdrom->disc.lead_out_lba;
    } else {
      u8 number = disc_from_bcd(point);
      iz track = -1;
      for (iz i = 0; i < cdrom->disc.track_count; i++) {
        if (cdrom->disc.tracks[i].number == number) {
          track = i;
          break;
        }
      }
      if (track < 0) {
        cdrom_error(cdrom, cdrom->stat, 0x10);
        break;
      }
      lba = cdrom->disc.tracks[track].start_lba;
      control = cdrom->disc.tracks[track].mode == DiscTrackMode::Audio ? 0 : 4;
    }

    DiscMsf msf = disc_lba_to_msf(lba);
    u8 response[11] = {};
    response[0] = (u8)((adr << 4) | control);
    response[1] = point;
    response[2] = 0x01;
    // In the Lead-In the relative position is zero and bytes 7..9 carry the
    // point's absolute address. ps1_docs/cdr/cdromdrive.md, Subchannel Q.
    response[7] = msf.minute;
    response[8] = msf.second;
    response[9] = msf.frame;
    response[10] = 0; // peak LSB
    u8 stat = cdrom->stat;
    cdrom_push_response(cdrom, CDROM_CAUSE_ACK, &stat, 1);
    cdrom_push_response(cdrom, CDROM_CAUSE_COMPLETE, response, 11);
    break;
  }
  default: {
    u8 response[2] = {(u8)(cdrom->stat | CDROM_STAT_ERROR), 0x40};
    cdrom_push_response(cdrom, CDROM_CAUSE_ERROR, response, 2);
    break;
  }
  }
}

[[maybe_unused]] static bool cdrom_data_cause_pending(Cdrom const* cdrom) {
  if (cdrom->cause == CDROM_CAUSE_DATA) {
    return true;
  }
  for (u8 i = 0; i < cdrom->pending_count; i++) {
    if (cdrom->pending[i].cause == CDROM_CAUSE_DATA) {
      return true;
    }
  }
  for (u8 i = 0; i < cdrom->drive_pending_count; i++) {
    if (cdrom->drive_pending[i].cause == CDROM_CAUSE_DATA) {
      return true;
    }
  }
  return false;
}

// Decodes the sector at the current position. Real-time XA sectors are
// consumed without host delivery, per ps1_docs/cdr/cdromdrive.md
// ("Data/ADPCM Sector Filtering/Delivery").
// ps1_docs/cdr/cdromformat.md, XA Audio ADPCM. Only four filters and 4-bit
// samples are modelled; 8-bit XA is left silent until a title needs it.
static s16 cdda_clamp(s32 value);
static constexpr s32 XA_POS_TABLE[4] = {0, 60, 115, 98};
static constexpr s32 XA_NEG_TABLE[4] = {0, 0, -52, -55};

static void xa_decode_block(Cdrom* cdrom, u8 const* portion, u32 block,
                            u32 nibble, s16* out, u32 at, u32 state) {
  u8 const header = portion[4 + block * 2 + nibble];
  u32 shift_field = header & 0x0Fu;
  if (shift_field > 12u) {
    shift_field = 9u;
  }
  u32 const filter = (header >> 4) & 3u;
  s32 const f0 = XA_POS_TABLE[filter];
  s32 const f1 = XA_NEG_TABLE[filter];
  s16 const* samples = SPU_NIBBLE.values[shift_field];
  s32 old = cdrom->xa_old[state];
  s32 older = cdrom->xa_older[state];

  for (u32 j = 0; j < 28; j++) {
    u8 const byte = portion[16 + block + j * 4];
    s32 s = (s32)samples[(byte >> (nibble * 4)) & 0x0Fu] +
            ((old * f0 + older * f1 + 32) / 64);
    if (s > 0x7FFF) {
      s = 0x7FFF;
    } else if (s < -0x8000) {
      s = -0x8000;
    }
    out[at + j] = (s16)s;
    older = old;
    old = s;
  }
  cdrom->xa_old[state] = old;
  cdrom->xa_older[state] = older;
}

// XA coding-info byte. ps1_docs/cdr/cdromformat.md, Codinginfo (CI).
union XaCodingBits {
  u8 value;
  BitField<0, 1, u8> stereo;
  BitField<2, 1, u8> half_rate;
  BitField<4, 1, u8> eight_bit;
};

static void cdrom_xa_decode(Cdrom* cdrom, DiscSector const* sector) {
  cdrom->xa_frames = 0;
  cdrom->xa_phase = 0;

  XaCodingBits coding;
  coding.value = sector->raw[19];
  bool const stereo = coding.stereo != 0;
  bool const half_rate = coding.half_rate != 0;
  bool const eight_bit = coding.eight_bit != 0;
  if (eight_bit) {
    return;
  }

  u32 count = 0;
  u8 const* data = sector->raw + 24;
  for (u32 portion = 0; portion < 18; portion++) {
    u8 const* p = data + portion * 128;
    for (u32 block = 0; block < 4; block++) {
      if (stereo) {
        xa_decode_block(cdrom, p, block, 0, cdrom->xa_left, count, 0);
        xa_decode_block(cdrom, p, block, 1, cdrom->xa_right, count, 1);
        count += 28;
      } else {
        xa_decode_block(cdrom, p, block, 0, cdrom->xa_left, count, 0);
        mem_copy(cdrom->xa_right + count, cdrom->xa_left + count,
                 (iz)(28 * sizeof(s16)));
        count += 28;
        xa_decode_block(cdrom, p, block, 1, cdrom->xa_left, count, 0);
        mem_copy(cdrom->xa_right + count, cdrom->xa_left + count,
                 (iz)(28 * sizeof(s16)));
        count += 28;
      }
    }
  }

  if (count == 0 || count > CDROM_XA_FRAME_CAPACITY) {
    return;
  }
  // Advance input samples per 44.1 kHz output frame: 37800/18900 Hz input
  // resampled to 44100 Hz. Rounded so a sector ends exactly on its frame
  // count (2016 samples -> 2352 frames) instead of drifting one frame long.
  // ps1_docs/cdr/cdromformat.md, Codinginfo.
  u32 const rate = half_rate ? 18900u : 37800u;
  cdrom->xa_step = (u32)((((u64)rate << 16) + 44100u / 2u) / 44100u);
  cdrom->xa_frames = count;
  cdrom->xa_active = true;
}

static SLOP_FORCEINLINE void cdrom_xa_frame(Cdrom* cdrom, s16* left,
                                            s16* right) {
  if (cdrom->xa_prime > 0) {
    cdrom->xa_prime--;
    return;
  }

  // Decode the next queued sector only once the current one is exhausted,
  // looping past sectors that decode to no frames (e.g. 8-bit XA).
  while ((cdrom->xa_phase >> 16) >= cdrom->xa_frames) {
    DiscSector const* queued = ring_pop_oldest(&cdrom->xa_queue);
    if (queued == nullptr) {
      break;
    }
    cdrom->xa_started = true;
    cdrom_xa_decode(cdrom, queued);
  }

  u32 const index = cdrom->xa_phase >> 16;
  if (index >= cdrom->xa_frames) {
    cdrom->xa_active = false;
    return;
  }
  u32 const next = index + 1u < cdrom->xa_frames ? index + 1u : index;
  s32 const frac = (s32)(cdrom->xa_phase & 0xFFFFu);
  s32 const l0 = cdrom->xa_left[index];
  s32 const r0 = cdrom->xa_right[index];
  s32 const l1 = cdrom->xa_left[next];
  s32 const r1 = cdrom->xa_right[next];
  s32 const l = l0 + (((l1 - l0) * frac) >> 16);
  s32 const r = r0 + (((r1 - r0) * frac) >> 16);
  if (!cdrom->cdda_muted) {
    s32 const out_l = (s32)l * (s32)cdrom->atv[0] + (s32)r * (s32)cdrom->atv[3];
    s32 const out_r = (s32)r * (s32)cdrom->atv[2] + (s32)l * (s32)cdrom->atv[1];
    *left = cdda_clamp(out_l >> 7);
    *right = cdda_clamp(out_r >> 7);
  }
  cdrom->xa_phase += cdrom->xa_step;
  if ((cdrom->xa_phase >> 16) >= cdrom->xa_frames &&
      ring_empty(&cdrom->xa_queue)) {
    cdrom->xa_active = false;
  }
}

static void cdrom_deliver_sector(Cdrom* cdrom) {
  if (cdrom->position_lba >= cdrom->disc.lead_out_lba) {
    cdrom->reading = false;
    cdrom->stat_reading = 0;
    u8 stat = cdrom->stat;
    cdrom_push_drive_cause(cdrom, CDROM_CAUSE_END, &stat, 1);
    return;
  }

  DiscSector sector;
  if (!disc_read_sector(&cdrom->disc, cdrom->position_lba, &sector)) {
    cdrom->reading = false;
    cdrom->stat_reading = 0;
    u8 stat = cdrom->stat;
    cdrom_push_drive_cause(cdrom, CDROM_CAUSE_END, &stat, 1);
    return;
  }

  // Submode byte. ps1_docs/cdr/cdromformat.md, Submode (SM).
  union {
    u8 value;
    BitField<2, 1, u8> audio;
    BitField<6, 1, u8> realtime;
  } submode_bits;
  submode_bits.value = sector.submode;
  bool realtime_audio =
      sector.mode == 2 && submode_bits.audio != 0 && submode_bits.realtime != 0;
  bool const filter_match =
      cdrom->mode_xa_filter == 0 || (sector.raw[16] == cdrom->filter_file &&
                                     sector.raw[17] == cdrom->filter_channel);
  bool const xa_enabled = cdrom->mode_xa_adpcm != 0;
  bool drop = false;

  if (realtime_audio && xa_enabled) {
    if (filter_match) {
      // Real-time XA is queued for the CD audio path and produces no
      // data-ready cause; it decodes on consumption so burst-paced
      // frame generation cannot lose the tail of the playing sector.
      // ps1_docs/cdr/cdromdrive.md
      cdrom_xa_enqueue(cdrom, &sector);
      cdrom->last_data_lba = cdrom->position_lba;
      cdrom->position_lba++;
      if (cdrom->trace) {
        LOG_DEBUG(Cdrom, "sector {} xa", cdrom->last_data_lba);
      }
      return;
    }
    drop = true;
  } else if (realtime_audio && !filter_match) {
    drop = true;
  }

  cdrom->last_data_lba = cdrom->position_lba;
  cdrom->position_lba++;
  if (cdrom->trace) {
    LOG_DEBUG(Cdrom, "sector {} {}", cdrom->last_data_lba,
              drop ? "dropped" : "delivered");
  }
  if (drop) {
    return;
  }

  if (cdrom->mode_sector_size) {
    mem_copy(cdrom->data, sector.raw + 12, DISC_DATA_WINDOW_SIZE);
    cdrom->data_len = DISC_DATA_WINDOW_SIZE;
  } else {
    mem_copy(cdrom->data, sector.raw + sector.data_offset, DISC_USER_DATA_SIZE);
    cdrom->data_len = DISC_USER_DATA_SIZE;
  }
  cdrom->data_pos = 0;
  cdrom->data_pending = true;
  cdrom->data_request = false;

  // Only one data-ready cause may wait; sectors decoded in between are
  // skipped so the newest is delivered.
  if (cdrom_data_cause_pending(cdrom)) {
    return;
  }
  u8 stat = cdrom->stat;
  cdrom_push_drive_cause(cdrom, CDROM_CAUSE_DATA, &stat, 1);
}

static s16 cdda_clamp(s32 value) {
  return (s16)(value < -32768 ? -32768 : (value > 32767 ? 32767 : value));
}

static void cdrom_end_playback(Cdrom* cdrom) {
  cdrom->playing = false;
  cdrom->cdda_frame = 0;
  cdrom->stat_playing = 0;
  if (cdrom->mode_autopause) {
    u8 stat = cdrom->stat;
    cdrom_push_drive_cause(cdrom, CDROM_CAUSE_END, &stat, 1);
  }
}

// Setmode bit 2 enables the Play report interrupt: data-ready responses with
// status, track, index, absolute MSF and the peak level. The hardware forwards
// SUBQ roughly every ten frames. ps1_docs/cdr/cdromdrive.md, "Report".
static void cdrom_push_play_report(Cdrom* cdrom) {
  if (cdrom->mode_report == 0) {
    return;
  }
  DiscPosition position{};
  if (!disc_position(&cdrom->disc, cdrom->position_lba, &position)) {
    return;
  }
  u8 report[8] = {
      cdrom->stat,
      position.track,
      position.index,
      position.absolute.minute,
      position.absolute.second,
      position.absolute.frame,
      0,
      0, // the emulated decoder has no analog peak detector
  };
  cdrom_push_drive_cause(cdrom, CDROM_CAUSE_DATA, report, 8);
}

static SLOP_FORCEINLINE void cdrom_cdda_step(Cdrom* cdrom, s16* left,
                                             s16* right) {
  DCHECK(cdrom);
  *left = 0;
  *right = 0;
  if (!cdrom->playing) {
    if (cdrom->xa_active) {
      cdrom_xa_frame(cdrom, left, right);
    }
    return;
  }

  if (cdrom->cdda_frame == 0) {
    if (cdrom->position_lba >= cdrom->cdda_end_lba) {
      cdrom_end_playback(cdrom);
      return;
    }
    DiscSector sector;
    if (!disc_read_sector(&cdrom->disc, cdrom->position_lba, &sector) ||
        sector.mode != 0) {
      cdrom_end_playback(cdrom);
      return;
    }
    mem_copy(cdrom->cdda_sector, sector.raw, DISC_SECTOR_SIZE);
    if ((cdrom->position_lba % 10u) == 0) {
      cdrom_push_play_report(cdrom);
    }
  }

  u32 offset = (u32)cdrom->cdda_frame * 4u;
  s16 l = (s16)((u16)cdrom->cdda_sector[offset] |
                ((u16)cdrom->cdda_sector[offset + 1] << 8));
  s16 r = (s16)((u16)cdrom->cdda_sector[offset + 2] |
                ((u16)cdrom->cdda_sector[offset + 3] << 8));
  if (!cdrom->cdda_muted) {
    s32 out_l = (s32)l * (s32)cdrom->atv[0] + (s32)r * (s32)cdrom->atv[3];
    s32 out_r = (s32)r * (s32)cdrom->atv[2] + (s32)l * (s32)cdrom->atv[1];
    *left = cdda_clamp(out_l >> 7);
    *right = cdda_clamp(out_r >> 7);
  }

  cdrom->cdda_frame++;
  if (cdrom->cdda_frame >= 588) {
    cdrom->cdda_frame = 0;
    cdrom->position_lba++;
  }
}

void cdrom_cdda_frame(Cdrom* cdrom, s16* left, s16* right) {
  cdrom_cdda_step(cdrom, left, right);
}

void cdrom_cdda_render(Cdrom* cdrom, s16* interleaved, u32 frames) {
  DCHECK(cdrom);
  DCHECK(interleaved);
  for (u32 i = 0; i < frames; i++) {
    s16 left = 0;
    s16 right = 0;
    cdrom_cdda_step(cdrom, &left, &right);
    interleaved[i * 2] = left;
    interleaved[i * 2 + 1] = right;
  }
}

char const* cdrom_command_name(u8 command) {
  CdromCommandInfo const& info = cdrom_command_info(command);
  return info.name != nullptr ? info.name : "unknown";
}

static void cdrom_trace_command(u8 command, u8 const* params, u8 count) {
  char buffer[128];
  char* out = std::format_to_n(buffer, sizeof(buffer), "cmd {:02x} {}", command,
                               cdrom_command_name(command))
                  .out;
  if (count > 0) {
    auto append = [&](char const* text) {
      while (*text && sizeof(buffer) - (size_t)(out - buffer) > 1) {
        *out++ = *text++;
      }
    };
    append(" (");
    for (u8 i = 0; i < count; i++) {
      if (sizeof(buffer) - (size_t)(out - buffer) < 8) {
        break;
      }
      out = std::format_to_n(out, sizeof(buffer) - (size_t)(out - buffer),
                             "{}{:02x}", i == 0 ? "" : " ", params[i])
                .out;
    }
    append(")");
  }
  LOG_DEBUG(Cdrom, "{}", Str{buffer, (iz)(out - buffer)});
}

void cdrom_step(Cdrom* cdrom, u32 cycles) {
  DCHECK(cdrom);
  // Nothing timed is pending and no response can become visible: the timers
  // are all expired, no seek or sector delivery is in flight, and either a
  // cause is already visible (queued responses and commands wait for software
  // to clear it) or the queues are empty and no command is executing.
  if (!cdrom_step_active(cdrom)) {
    return;
  }

  // The HC05 needs a main-loop pass before a queued response becomes
  // visible; keep the previous response readable in the result FIFO for
  // software that acknowledges the cause before reading it.
  if (cdrom->promote_timer > 0) {
    if (cdrom->promote_timer > cycles) {
      cdrom->promote_timer -= cycles;
    } else {
      cdrom->promote_timer = 0;
    }
  }
  if (cdrom->command_timer > 0) {
    if (cdrom->command_timer > cycles) {
      cdrom->command_timer -= cycles;
    } else {
      cdrom->command_timer = 0;
    }
  }
  if (cdrom->interrupt_spacing > 0) {
    if (cdrom->interrupt_spacing > cycles) {
      cdrom->interrupt_spacing -= cycles;
    } else {
      cdrom->interrupt_spacing = 0;
    }
  }
  if (cdrom->cause == CDROM_CAUSE_NONE && cdrom->promote_timer == 0) {
    cdrom_deliver_response(cdrom);
  }

  // The HC05 takes a command only when no cause is visible; a command
  // written in the meantime waits. ps1_docs/cdr/cdromdrive-overview.md
  if (cdrom->busy && cdrom->cause == CDROM_CAUSE_NONE &&
      cdrom->command_timer == 0) {
    u8 command = cdrom->command;
    u8 count = cdrom->param_count;
    u8 params[CDROM_PARAM_SIZE];
    mem_copy(params, cdrom->param, count);
    cdrom->param_count = 0;
    cdrom->busy = false;
    cdrom->command_pickup = 0;
    if (cdrom->trace) {
      cdrom_trace_command(command, params, count);
    }
    cdrom_execute(cdrom, command, params, count);
    cdrom_deliver_response(cdrom);
  }

  if (cdrom->seeking) {
    if (cdrom->seek_timer > cycles) {
      cdrom->seek_timer -= cycles;
    } else {
      cdrom->seek_timer = 0;
      cdrom_seek_complete(cdrom);
    }
  } else if (cdrom->reading) {
    if (cdrom->sector_timer > cycles) {
      cdrom->sector_timer -= cycles;
    } else {
      cdrom->sector_timer = cdrom->mode_double_speed ? CDROM_SECTOR_CYCLES / 2
                                                     : CDROM_SECTOR_CYCLES;
      cdrom_deliver_sector(cdrom);
    }
  }

  if (cdrom->cause == CDROM_CAUSE_NONE && cdrom->promote_timer == 0) {
    cdrom_deliver_response(cdrom);
  }
}

u32 cdrom_next_event_cycles(Cdrom const* cdrom) {
  DCHECK(cdrom);
  if (!cdrom->disc.present) {
    return 0xFFFFFFFFu;
  }
  // Zero-time transitions that cdrom_step performs at the end of a pass are
  // due now even when another timer is still running.
  if (cdrom->cause == CDROM_CAUSE_NONE && cdrom->promote_timer == 0 &&
      (cdrom->pending_count != 0 ||
       (cdrom->drive_pending_count != 0 && cdrom->interrupt_spacing == 0))) {
    return 0;
  }
  if (cdrom->busy && cdrom->cause == CDROM_CAUSE_NONE &&
      cdrom->command_timer == 0) {
    return 0;
  }
  if (cdrom->seeking && cdrom->seek_timer == 0) {
    return 0;
  }
  if (cdrom->reading && cdrom->sector_timer == 0) {
    return 0;
  }

  u32 next = 0xFFFFFFFFu;
  if (cdrom->command_timer != 0 && cdrom->command_timer < next) {
    next = cdrom->command_timer;
  }
  if (cdrom->promote_timer != 0 && cdrom->promote_timer < next) {
    next = cdrom->promote_timer;
  }
  if (cdrom->interrupt_spacing != 0 && cdrom->interrupt_spacing < next) {
    next = cdrom->interrupt_spacing;
  }
  if (cdrom->seeking && cdrom->seek_timer != 0 && cdrom->seek_timer < next) {
    next = cdrom->seek_timer;
  }
  if (cdrom->reading && cdrom->sector_timer != 0 &&
      cdrom->sector_timer < next) {
    next = cdrom->sector_timer;
  }
  if (next != 0xFFFFFFFFu) {
    return next;
  }
  return cdrom_step_active(cdrom) ? 0u : 0xFFFFFFFFu;
}

void cdrom_advance(Cdrom* cdrom, u32 cycles) {
  DCHECK(cdrom);
  if (!cdrom->disc.present) {
    return;
  }
  u32 remaining = cycles;
  u32 zero_steps = 0;
  for (;;) {
    if (!cdrom_step_active(cdrom)) {
      return;
    }
    u32 const next = cdrom_next_event_cycles(cdrom);
    if (next == 0xFFFFFFFFu) {
      return;
    }
    if (next == 0) {
      // A queued command, response, seek, or sector is runnable without
      // consuming time. Each step makes progress; cap the chain defensively.
      if (++zero_steps > 16u) {
        return;
      }
      cdrom_step(cdrom, 0);
      continue;
    }
    zero_steps = 0;
    if (remaining == 0) {
      return;
    }
    if (next > remaining) {
      cdrom_step(cdrom, remaining);
      return;
    }
    cdrom_step(cdrom, next);
    remaining -= next;
  }
}
