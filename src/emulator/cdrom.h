#pragma once

#include "base.h"
#include "bit_field.h"
#include "disc.h"
#include "ring_buffer.h"

// CD-ROM decoder host interface. The CPU only reaches the decoder's four
// banked registers; commands, responses, and sector delivery are modeled
// behind them. ps1_docs/cdr/cdromdrive.md
enum : u32 {
  CDROM_BASE = 0x1F801800,
  CDROM_SIZE = 4,
  CDROM_IO_OFFSET = 0x800,
  CDROM_PARAM_SIZE = 16,
  CDROM_RESULT_SIZE = 16,
  CDROM_DATA_SIZE = DISC_DATA_WINDOW_SIZE,
  CDROM_RESPONSE_QUEUE = 8,
  CDROM_DRIVE_QUEUE = 4,
  // 18 portions x 4 blocks x 2 nibbles x 28 samples is the mono maximum;
  // the stereo buffer is half that.
  CDROM_XA_FRAME_CAPACITY = 4032,
  // Raw XA sectors waiting to decode. Delivery queues them so consumption
  // pacing (host-clock bursts) cannot overwrite the sector being played.
  CDROM_XA_QUEUE_SECTORS = 4,
  // Silence inserted before the first sector of a stream plays: one
  // full-rate sector of lag, more than the largest host-clock burst
  // (2205 frames), so the next sector is always delivered before it is
  // needed however consumption is paced.
  CDROM_XA_PRIME_FRAMES = 2352,
  CDROM_SECTOR_CYCLES = 451584, // 33.8688 MHz / 75 sectors per second
  CDROM_SEEK_CYCLES = 30000,
  CDROM_PROMOTE_CYCLES = 2000,
  // Command pickup is not instantaneous. ps1_docs/cdr/cdromdrive.md,
  // "Command Pickup" and the Init timing table.
  CDROM_COMMAND_CYCLES = 50401, // ~1.5 ms
  CDROM_INIT_CYCLES = 81102,    // ~2.4 ms
  // Reference emulators measure a pickup about 1.67x longer with a disc
  // mounted; ps1_docs does not fix the difference.
  CDROM_DISC_PICKUP_EXTRA = 33600,
  // A drive-generated cause waits this long after the previous response; the
  // exact value comes from reference emulator measurements.
  CDROM_INTERRUPT_SPACING = 1000,
  CDROM_NO_EVENT = 0xFFFFFFFFu,
};

enum : u8 {
  CDROM_CMD_NOP = 0x01,
  CDROM_CMD_SETLOC = 0x02,
  CDROM_CMD_PLAY = 0x03,
  CDROM_CMD_FORWARD = 0x04,
  CDROM_CMD_BACKWARD = 0x05,
  CDROM_CMD_READN = 0x06,
  CDROM_CMD_MOTORON = 0x07,
  CDROM_CMD_STOP = 0x08,
  CDROM_CMD_PAUSE = 0x09,
  CDROM_CMD_INIT = 0x0A,
  CDROM_CMD_MUTE = 0x0B,
  CDROM_CMD_DEMUTE = 0x0C,
  CDROM_CMD_SETFILTER = 0x0D,
  CDROM_CMD_SETMODE = 0x0E,
  CDROM_CMD_GETPARAM = 0x0F,
  CDROM_CMD_GETLOCL = 0x10,
  CDROM_CMD_GETLOCP = 0x11,
  CDROM_CMD_SETSESSION = 0x12,
  CDROM_CMD_GETTN = 0x13,
  CDROM_CMD_GETTD = 0x14,
  CDROM_CMD_SEEKL = 0x15,
  CDROM_CMD_SEEKP = 0x16,
  CDROM_CMD_TEST = 0x19,
  CDROM_CMD_GETID = 0x1A,
  CDROM_CMD_READS = 0x1B,
  CDROM_CMD_RESET = 0x1C,
  CDROM_CMD_GETQ = 0x1D,
  CDROM_CMD_READTOC = 0x1E,
};

// ps1_docs/cdr/cdromdrive.md, HINTSTS bits 0-2.
enum : u8 {
  CDROM_CAUSE_NONE = 0,
  CDROM_CAUSE_DATA = 1,
  CDROM_CAUSE_COMPLETE = 2,
  CDROM_CAUSE_ACK = 3,
  CDROM_CAUSE_END = 4,
  CDROM_CAUSE_ERROR = 5,
};

// ps1_docs/cdr/cdromdrive.md, status code.
enum : u8 {
  CDROM_STAT_ERROR = 1u << 0,
  CDROM_STAT_MOTOR = 1u << 1,
  CDROM_STAT_SEEK_ERROR = 1u << 2,
  CDROM_STAT_ID_ERROR = 1u << 3,
  CDROM_STAT_SHELL_OPEN = 1u << 4,
  CDROM_STAT_READING = 1u << 5,
  CDROM_STAT_SEEKING = 1u << 6,
  CDROM_STAT_PLAYING = 1u << 7,
};

// A response waits in this queue until the previous cause is cleared. The
// HC05 never writes a second response over an unread one.
struct CdromResponse {
  u8 cause;
  u8 count;
  u8 bytes[CDROM_RESULT_SIZE];
};

struct Cdrom {
  Disc disc;
  // The console region the drive reports through GetID and Test 22h. It is
  // configuration, not drive state, so cdrom_reset preserves it.
  ConsoleRegion region;

  u8 bank;
  u8 command;
  bool busy;
  u32 command_timer;
  // Total pickup for the latched command, so a replacement can inherit the
  // part that has already elapsed.
  u32 command_pickup;
  u8 param[CDROM_PARAM_SIZE];
  u8 param_count;

  u8 result[CDROM_RESULT_SIZE];
  u8 result_count;
  u8 result_read;

  u8 cause;
  CdromResponse pending[CDROM_RESPONSE_QUEUE];
  u8 pending_count;
  // Drive-generated causes (data ready, end, error) wait separately so they
  // cannot displace a command response.
  CdromResponse drive_pending[CDROM_DRIVE_QUEUE];
  u8 drive_pending_count;
  u32 promote_timer;
  u32 interrupt_spacing;

  u8 hintmsk;
  u8 hchpctl;
  // SetMode parameter byte. ps1_docs/cdr/cdromdrive.md, Setmode command.
  union {
    u8 mode;
    BitField<0, 1, u8> mode_cdda;
    BitField<1, 1, u8> mode_autopause;
    BitField<2, 1, u8> mode_report;
    BitField<3, 1, u8> mode_xa_filter;
    BitField<4, 1, u8> mode_ignore;
    BitField<5, 1, u8> mode_sector_size;
    BitField<6, 1, u8> mode_xa_adpcm;
    BitField<7, 1, u8> mode_double_speed;
  };
  u8 filter_file;
  u8 filter_channel;
  // Status byte mirrored to the host. ps1_docs/cdr/cdromdrive.md.
  union {
    u8 stat;
    BitField<0, 1, u8> stat_error;
    BitField<1, 1, u8> stat_motor;
    BitField<2, 1, u8> stat_seek_error;
    BitField<3, 1, u8> stat_id_error;
    BitField<4, 1, u8> stat_shell_open;
    BitField<5, 1, u8> stat_reading;
    BitField<6, 1, u8> stat_seeking;
    BitField<7, 1, u8> stat_playing;
  };
  u8 atv[4]; // CD-DA mix matrix, 80h = unity
  bool cdda_muted;

  u32 target_lba;
  u32 position_lba;
  u32 last_data_lba;
  u8 data[CDROM_DATA_SIZE];
  u16 data_len;
  u16 data_pos;
  bool data_pending;
  bool data_request;

  bool reading;
  bool seeking;
  bool playing;
  bool motor_on;
  bool position_valid;
  bool read_after_seek;
  bool play_after_seek;
  bool setloc_pending;
  // An Init completion is still queued; a further Init is dropped until it is
  // delivered. ps1_docs/cdr/cdromdrive.md, Init.
  bool init_pending;
  bool irq_line;
  u32 sector_timer;
  u32 seek_timer;
  u32 cdda_end_lba;
  u16 cdda_frame;
  u8 cdda_sector[DISC_SECTOR_SIZE];

  bool trace;
  // XA-ADPCM decode buffer, filled per real-time sector and resampled on the
  // SPU's 44.1 kHz pulls. ps1_docs/cdr/cdromformat.md, XA Audio ADPCM.
  s16 xa_left[CDROM_XA_FRAME_CAPACITY];
  s16 xa_right[CDROM_XA_FRAME_CAPACITY];
  s32 xa_old[2];
  s32 xa_older[2];
  u32 xa_frames;
  u32 xa_phase;
  u32 xa_step;
  bool xa_active;
  u32 xa_prime;
  bool xa_started;
  // Raw XA sectors waiting to decode, oldest first. Queued at delivery and
  // decoded on consumption so burst pacing cannot lose or repeat audio at
  // sector boundaries.
  RingBuffer<DiscSector, CDROM_XA_QUEUE_SECTORS> xa_queue;
};

// True when `cdrom_step` has timed state or a deliverable response to advance.
// The per-instruction machine step uses it to skip the call while idle.
inline bool cdrom_step_active(Cdrom const* cdrom) {
  return cdrom->disc.present &&
         (cdrom->command_timer != 0 || cdrom->promote_timer != 0 ||
          cdrom->interrupt_spacing != 0 || cdrom->seeking || cdrom->reading ||
          (cdrom->cause == CDROM_CAUSE_NONE &&
           (cdrom->pending_count != 0 || cdrom->drive_pending_count != 0 ||
            cdrom->busy)));
}

void cdrom_init(Cdrom* cdrom, Disc const* disc, ConsoleRegion region);
void cdrom_reset(Cdrom* cdrom);
u32 cdrom_read(Cdrom* cdrom, u32 offset, u32 width);
void cdrom_write(Cdrom* cdrom, u32 offset, u32 value, u32 width);
void cdrom_step(Cdrom* cdrom, u32 cycles);

// Cycles until the earliest CD-ROM timer expiry or zero when queued work is
// runnable at the current cycle. Returns CDROM_NO_EVENT when the drive is idle.
u32 cdrom_next_event_cycles(Cdrom const* cdrom);
// Advances the drive across every timer and state transition in `cycles` with
// exact per-event accounting; used when materializing the CD-ROM to now.
void cdrom_advance(Cdrom* cdrom, u32 cycles);
bool cdrom_irq_level(Cdrom const* cdrom);
char const* cdrom_command_name(u8 command);

// CD-DA source. Returns one stereo frame while a track is playing; muted
// playback still advances, but returns silence.
void cdrom_cdda_frame(Cdrom* cdrom, s16* left, s16* right);

// Renders `frames` interleaved stereo frames through the same per-frame state
// machine as `cdrom_cdda_frame`, avoiding per-frame callback overhead.
void cdrom_cdda_render(Cdrom* cdrom, s16* interleaved, u32 frames);

// DMA channel 3 source. Returns four successive data-port bytes.
u32 cdrom_read_word(Cdrom* cdrom);
