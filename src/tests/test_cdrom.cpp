#include "base.h"
#include "cdrom.h"
#include "machine.h"
#include "test_support.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>

void test_cdrom_registers() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  bus_write8(&machine->bus, CDROM_REG_INDEX, 1);
  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 3) == 1,
        "cdrom bank switch");
  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 3) == 0, "cdrom bank 0");

  u32 word = bus_read32(&machine->bus, CDROM_REG_INDEX);
  u8 byte = (u8)word;
  check(byte == (u8)(word >> 8) && byte == (u8)(word >> 16) &&
            byte == (u8)(word >> 24),
        "cdrom hsts word replication");

  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 0x08) != 0,
        "parameter empty initially");
  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 0x10) != 0,
        "parameter ready initially");
  bus_write8(&machine->bus, CDROM_REG_PARAMETER, 0x12);
  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 0x08) == 0,
        "parameter not empty after a write");

  bus_write8(&machine->bus, CDROM_REG_INDEX, 1);
  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x40);
  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 0x08) != 0,
        "clrprm empties the fifo");

  // HCLRCTL clears individual INT bits; a partial clear of the acknowledge
  // value 03h leaves the complete value 02h visible.
  machine->cdrom.cause = CDROM_CAUSE_ACK;
  bus_write8(&machine->bus, CDROM_REG_INDEX, 1);
  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x01);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE,
        "partial clear leaves the other int bits");
  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x07);
  check(machine->cdrom.cause == CDROM_CAUSE_NONE,
        "clear all removes the cause");

  bus_write8(&machine->bus, CDROM_REG_INDEX, 1);
  bus_write8(&machine->bus, CDROM_REG_PARAMETER, 0x1F); // HINTMSK bank 1
  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  check((bus_read8(&machine->bus, CDROM_REG_REQUEST) & 0xE0) == 0xE0,
        "hintmsk reserved bits");
  check((bus_read8(&machine->bus, CDROM_REG_REQUEST) & 0x1F) == 0x1F,
        "hintmsk value");
  bus_write8(&machine->bus, CDROM_REG_INDEX, 1);
  bus_write8(&machine->bus, CDROM_REG_PARAMETER, 0x00);
  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  check((bus_read8(&machine->bus, CDROM_REG_REQUEST) & 0x1F) == 0,
        "hintmsk cleared by write");
  bus_write8(&machine->bus, CDROM_REG_INDEX, 3);
  check((bus_read8(&machine->bus, CDROM_REG_REQUEST) & 0xE0) == 0xE0,
        "hintsts reserved bits");

  bus_write8(&machine->bus, CDROM_REG_INDEX, 1);
  bus_write8(&machine->bus, CDROM_REG_PARAMETER, 0x1F);
  machine->cdrom.motor_on = true;
  machine->cdrom.stat = CDROM_STAT_MOTOR;
  machine->cdrom.position_lba = 7;
  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x80);
  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 3) == 0,
        "chprst resets the bank");
  check(machine->cdrom.motor_on && machine->cdrom.position_lba == 7,
        "chprst keeps the motor and position");
  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  check((bus_read8(&machine->bus, CDROM_REG_REQUEST) & 0x1F) == 0,
        "chprst clears hintmsk");

  arena_destroy(arena);
}

void test_cdrom_inert() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  check(bus_read8(&machine->bus, CDROM_REG_INDEX) == 0, "no image reads zero");
  bus_write8(&machine->bus, CDROM_REG_INDEX, 3);
  check(bus_read8(&machine->bus, CDROM_REG_INDEX) == 0,
        "no image ignores writes");

  arena_destroy(arena);
}
void test_cdrom_causes() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);
  u32 const irq2 = 1u << INTERRUPTS_IRQ_CDROM;

  bus_write8(&machine->bus, CDROM_REG_INDEX, 1);
  bus_write8(&machine->bus, CDROM_REG_PARAMETER, 0x1F);
  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);

  bus_write8(&machine->bus, CDROM_REG_RESPONSE, CDROM_CMD_INIT);
  machine->cdrom.command_timer = 0;
  u8 const before_status = machine->cdrom.stat;
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "init acknowledges first");
  check(machine->cdrom.pending_count == 1, "completion waits in the queue");
  check((bus_read16(&machine->bus, INTERRUPTS_BASE) & irq2) != 0,
        "irq2 raised by the acknowledge");

  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  u8 ack_status = (u8)bus_read8(&machine->bus, CDROM_REG_RESPONSE);
  check(ack_status == before_status,
        "init acknowledge reports the status before the transition");

  bus_write8(&machine->bus, CDROM_REG_INDEX, 1);
  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x07);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "completion is promoted");
  check((u8)bus_read8(&machine->bus, CDROM_REG_RESPONSE) == machine->cdrom.stat,
        "init completion reports the status after the transition");
  machine_step(machine);
  check((bus_read16(&machine->bus, INTERRUPTS_BASE) & irq2) != 0,
        "irq2 stays asserted for the completion");

  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x07);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_NONE, "all causes cleared");
  // I_STAT latches: clearing the drive cause does not clear the request.
  check((bus_read16(&machine->bus, INTERRUPTS_BASE) & irq2) != 0,
        "irq2 stays latched after the drive cause clears");
  bus_write16(
      &machine->bus, INTERRUPTS_BASE,
      (u16)((u16)bus_read16(&machine->bus, INTERRUPTS_BASE) & ~(u16)irq2));
  check((bus_read16(&machine->bus, INTERRUPTS_BASE) & irq2) == 0,
        "irq2 released by the acknowledge");

  bus_write8(&machine->bus, CDROM_REG_PARAMETER, 0x00);
  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  bus_write8(&machine->bus, CDROM_REG_RESPONSE, CDROM_CMD_NOP);
  machine->cdrom.command_timer = 0;
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "masked cause is visible");
  check((bus_read16(&machine->bus, INTERRUPTS_BASE) & irq2) == 0,
        "masked cause does not raise irq2");

  bus_write8(&machine->bus, CDROM_REG_RESPONSE, CDROM_CMD_NOP);
  machine->cdrom.command_timer = 0;
  machine_step(machine);
  check(machine->cdrom.busy, "command waits while a cause is visible");
  bus_write8(&machine->bus, CDROM_REG_INDEX, 1);
  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x07);
  machine_step(machine);
  check(!machine->cdrom.busy && machine->cdrom.cause == CDROM_CAUSE_ACK,
        "held command runs after the clear");

  arena_destroy(arena);
}
void test_cdrom_pickup_delay() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  bus_write8(&machine->bus, CDROM_REG_RESPONSE, CDROM_CMD_INIT);
  check(machine->cdrom.command_timer ==
            CDROM_INIT_CYCLES + CDROM_DISC_PICKUP_EXTRA,
        "init pickup timer includes the disc extra");
  check(machine->cdrom.cause == CDROM_CAUSE_NONE,
        "init is not acknowledged before pickup");
  cdrom_step(&machine->cdrom, CDROM_INIT_CYCLES + CDROM_DISC_PICKUP_EXTRA);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "init acknowledges after pickup");

  arena_destroy(arena);
}
void test_cdrom_commands() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_NOP);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "nop acknowledges");
  check(cdrom_result(machine) == machine->cdrom.stat, "nop returns the status");
  cdrom_clear_cause(machine);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_NONE, "nop cause cleared");

  cdrom_send_command(machine, CDROM_CMD_GETPARAM);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "getparam acknowledges");
  u8 param[5];
  for (u32 i = 0; i < 5; i++) {
    param[i] = cdrom_result(machine);
  }
  check(param[0] == machine->cdrom.stat && param[1] == machine->cdrom.mode,
        "getparam status and mode");
  check(param[2] == 0 && param[3] == 0 && param[4] == 0,
        "getparam filter and null byte");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x20);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "test 20h acknowledges");
  check(cdrom_result(machine) == 0x95 && cdrom_result(machine) == 0x07 &&
            cdrom_result(machine) == 0x24 && cdrom_result(machine) == 0xC1,
        "test 20h version");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x21);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  u8 switches = cdrom_result(machine);
  check((switches & 0x02) == 0 && (switches & 0x01) != 0,
        "test 21h stopped switches");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x22);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  char region[10] = {};
  for (u32 i = 0; i < 7; i++) {
    region[i] = (char)cdrom_result(machine);
  }
  check(memcmp(region, "for U/C", 7) == 0, "test 22h region string");
  cdrom_clear_cause(machine);
  machine_step(machine);

  machine->cdrom.region = ConsoleRegion::Europe;
  cdrom_send_param(machine, 0x22);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  for (u32 i = 0; i < 10; i++) {
    region[i] = (char)cdrom_result(machine);
  }
  check(memcmp(region, "for Europe", 10) == 0,
        "test 22h european region string");
  cdrom_clear_cause(machine);
  machine_step(machine);

  machine->cdrom.region = ConsoleRegion::Japan;
  cdrom_send_param(machine, 0x22);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  for (u32 i = 0; i < 9; i++) {
    region[i] = (char)cdrom_result(machine);
  }
  check(memcmp(region, "for Japan", 9) == 0, "test 22h japanese region string");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x30);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "unknown test subfunction errors");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "test error status");
  check(cdrom_result(machine) == 0x10, "test error byte");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, 0x50);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "unsupported command errors");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "command error status");
  check(cdrom_result(machine) == 0x40, "command error byte");

  arena_destroy(arena);
}
void test_cdrom_seek_location() {
  Arena* arena = arena_create(64 << 20);
  u8* data = push_array(arena, u8, 200 * DISC_USER_DATA_SIZE);
  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = 200 * DISC_USER_DATA_SIZE;
  disc.files[0].sector_size = DISC_USER_DATA_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].end_lba = 200;
  disc.lead_out_lba = 200;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_setloc(machine, 0x00, 0x02, 0x16);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "setloc acknowledges");
  cdrom_clear_cause(machine);
  machine_step(machine);
  check(machine->cdrom.target_lba == 16, "setloc target");

  cdrom_send_command(machine, CDROM_CMD_SEEKL);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "seek acknowledges");
  check((machine->cdrom.stat & CDROM_STAT_SEEKING) != 0, "seeking status");
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "seek completes");
  check((machine->cdrom.stat & CDROM_STAT_SEEKING) == 0, "seek bit cleared");
  check(machine->cdrom.position_lba == 16, "seek position");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_GETLOCL);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "getlocl acknowledges");
  u8 loc[8];
  for (u32 i = 0; i < 8; i++) {
    loc[i] = cdrom_result(machine);
  }
  check(loc[0] == 0x00 && loc[1] == 0x02 && loc[2] == 0x16 && loc[3] == 0x02,
        "getlocl header");
  check(loc[4] == 0 && loc[5] == 0 && loc[6] == 0 && loc[7] == 0,
        "getlocl subheader");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_GETLOCP);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "getlocp acknowledges");
  u8 position[8];
  for (u32 i = 0; i < 8; i++) {
    position[i] = cdrom_result(machine);
  }
  check(position[0] == 0x01 && position[1] == 0x01, "getlocp track and index");
  check(position[2] == 0x00 && position[3] == 0x00 && position[4] == 0x16,
        "getlocp relative msf");
  check(position[5] == 0x00 && position[6] == 0x02 && position[7] == 0x16,
        "getlocp absolute msf");

  // RESULT pads the eight-byte response to 16 bytes with zeros, then repeats
  // from the first byte. ps1_docs/cdr/cdromdrive.md, RESULT.
  u8 padding[8];
  for (u32 i = 0; i < 8; i++) {
    padding[i] = cdrom_result(machine);
  }
  check(padding[0] == 0 && padding[7] == 0, "result pads after the response");
  check(cdrom_result(machine) == position[0], "result wraps to the first byte");

  cdrom_clear_cause(machine);
  machine_step(machine);

  // Mid-read GetlocP reports the head position, one sector past the data
  // sector GetlocL still describes. ps1_docs/cdr/cdromdrive.md, GetlocP.
  machine->cdrom.reading = true;
  machine->cdrom.last_data_lba = 16;
  machine->cdrom.position_lba = 17;
  cdrom_send_command(machine, CDROM_CMD_GETLOCP);
  machine_step(machine);
  u8 head[8];
  for (u32 i = 0; i < 8; i++) {
    head[i] = cdrom_result(machine);
  }
  check(head[0] == 0x01 && head[1] == 0x01 && head[7] == 0x17,
        "getlocp reports the head sector during a read");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_setloc(machine, 0x00, 0x05, 0x00);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);
  cdrom_send_command(machine, CDROM_CMD_SEEKL);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "seek past the lead-out errors");
  check((cdrom_result(machine) & CDROM_STAT_SEEK_ERROR) != 0,
        "seek error status");
  check(cdrom_result(machine) == 0x04, "seek error byte");
  cdrom_clear_cause(machine);
  machine_step(machine);

  machine->cdrom.disc.tracks[0].mode = DiscTrackMode::Audio;
  machine->cdrom.position_lba = 0;
  cdrom_send_command(machine, CDROM_CMD_GETLOCL);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "getlocl without a data sector errors");
  check((cdrom_result(machine) & CDROM_STAT_ERROR) != 0,
        "getlocl error status");
  check(cdrom_result(machine) == 0x80, "getlocl error byte");

  arena_destroy(arena);
}
void test_cdrom_toc() {
  Arena* arena = arena_create(64 << 20);
  u8* data = push_array(arena, u8, 200 * DISC_USER_DATA_SIZE);
  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = 200 * DISC_USER_DATA_SIZE;
  disc.files[0].sector_size = DISC_USER_DATA_SIZE;
  disc.track_count = 14;
  for (u32 i = 0; i < 14; i++) {
    disc.tracks[i].number = (u8)(i + 1);
    disc.tracks[i].mode = i == 0 ? DiscTrackMode::Mode2 : DiscTrackMode::Audio;
    disc.tracks[i].start_lba = i * 10;
    disc.tracks[i].index0_lba = i * 10;
    disc.tracks[i].end_lba = (i + 1) * 10;
    disc.tracks[i].file_offset = i * 10 * DISC_USER_DATA_SIZE;
  }
  disc.tracks[13].end_lba = 200;
  disc.lead_out_lba = 200;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_GETTN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "gettn acknowledges");
  check(cdrom_result(machine) == machine->cdrom.stat, "gettn status");
  check(cdrom_result(machine) == 0x01, "gettn first track");
  check(cdrom_result(machine) == 0x14, "gettn last track");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x02);
  cdrom_send_command(machine, CDROM_CMD_GETTD);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "gettd acknowledges");
  check(cdrom_result(machine) == machine->cdrom.stat, "gettd status");
  check(cdrom_result(machine) == 0x00, "gettd track minute");
  check(cdrom_result(machine) == 0x02, "gettd track second");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x00);
  cdrom_send_command(machine, CDROM_CMD_GETTD);
  machine_step(machine);
  check(cdrom_result(machine) == machine->cdrom.stat, "gettd lead-out status");
  check(cdrom_result(machine) == 0x00, "gettd lead-out minute");
  check(cdrom_result(machine) == 0x04, "gettd lead-out second");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x0F);
  cdrom_send_command(machine, CDROM_CMD_GETTD);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR, "missing track errors");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "missing track status");
  check(cdrom_result(machine) == 0x10, "missing track error byte");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x1A);
  cdrom_send_command(machine, CDROM_CMD_GETTD);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR, "non-bcd track errors");

  arena_destroy(arena);
}
void test_cdrom_drive_state() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_INIT);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "init acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "init completes");
  cdrom_clear_cause(machine);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_NONE, "init cause cleared");
  check(machine->cdrom.mode == 0x20, "init selects whole-sector mode");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) != 0, "init starts the motor");

  cdrom_send_command(machine, CDROM_CMD_GETPARAM);
  machine_step(machine);
  check(cdrom_result(machine) == machine->cdrom.stat,
        "getparam status after init");
  check(cdrom_result(machine) == 0x20, "getparam mode after init");
  cdrom_result(machine);
  cdrom_result(machine);
  cdrom_result(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x80);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x01);
  cdrom_send_param(machine, 0x02);
  cdrom_send_command(machine, CDROM_CMD_SETFILTER);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_GETPARAM);
  machine_step(machine);
  check(cdrom_result(machine) == machine->cdrom.stat,
        "getparam status after setmode");
  check(cdrom_result(machine) == 0x80, "setmode round trip");
  check(cdrom_result(machine) == 0x00, "getparam null byte");
  check(cdrom_result(machine) == 0x01 && cdrom_result(machine) == 0x02,
        "setfilter round trip");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_STOP);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "stop acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "stop completes");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) == 0, "stop clears the motor");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "pause acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "pause completes");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) != 0, "pause keeps the motor");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_MUTE);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "mute acknowledges");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_DEMUTE);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "demute acknowledges");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_RESET);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "reset acknowledges");

  arena_destroy(arena);
}
// ps1_docs/cdr/cdromdrive.md: MotorOn error paths, Pause during a seek, Init
// coalescing, and the CDDA gate on read commands.
void test_cdrom_command_edges() {
  Arena* arena = arena_create(64 << 20);
  u8* data = push_array(arena, u8, 300 * DISC_USER_DATA_SIZE);
  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = 300 * DISC_USER_DATA_SIZE;
  disc.files[0].sector_size = DISC_USER_DATA_SIZE;
  disc.track_count = 2;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].end_lba = 150;
  disc.tracks[1].number = 2;
  disc.tracks[1].mode = DiscTrackMode::Audio;
  disc.tracks[1].start_lba = 150;
  disc.tracks[1].end_lba = 300;
  disc.lead_out_lba = 300;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  // With the motor off, MotorOn starts the drive and completes.
  cdrom_send_command(machine, CDROM_CMD_MOTORON);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "motoron acknowledges");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) != 0,
        "motoron starts the motor");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "motoron completes");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // While spinning it fails with 20h and leaves the drive alone.
  cdrom_send_command(machine, CDROM_CMD_MOTORON);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "motoron errors while spinning");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "motoron error status");
  check(cdrom_result(machine) == 0x20, "motoron error byte 20h");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) != 0,
        "motoron error keeps the motor");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // After Stop it starts the drive again.
  cdrom_send_command(machine, CDROM_CMD_STOP);
  machine_step(machine);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) == 0, "stop clears the motor");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_MOTORON);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "motoron restarts a stopped drive");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  // Pause cannot stop a seek, and the seek still reaches its target.
  cdrom_send_setloc(machine, 0x00, 0x02, 0x16);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_SEEKL);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "seek acknowledges");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "pause during a seek errors");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "pause error status");
  check(cdrom_result(machine) == 0x80, "pause error byte 80h");
  check(machine->cdrom.seeking, "pause leaves the seek running");
  cdrom_clear_cause(machine);

  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE,
        "seek completes after a failed pause");
  check(machine->cdrom.position_lba == 16, "seek reached its target");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // Once the seek is over, Pause works normally.
  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "pause after the seek acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE,
        "pause after the seek completes");
  check((machine->cdrom.stat & (CDROM_STAT_READING | CDROM_STAT_SEEKING)) == 0,
        "pause after the seek clears reading and seeking");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) != 0,
        "pause after the seek keeps the motor");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // A second Init is dropped while the first completion is still queued.
  cdrom_send_command(machine, CDROM_CMD_INIT);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "init acknowledges");
  check(machine->cdrom.init_pending, "init completion is pending");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_INIT);
  machine_step(machine);
  check(machine->cdrom.pending_count == 0, "repeated init queues nothing");
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE,
        "first init completion is promoted unharmed");
  cdrom_clear_cause(machine);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_NONE,
        "repeated init posts no later response");

  cdrom_send_command(machine, CDROM_CMD_INIT);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "init works again after the completion");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  // Audio sectors need CDDA enabled in Setmode.
  cdrom_send_setloc(machine, 0x00, 0x04, 0x50);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);
  check(machine->cdrom.target_lba == 200,
        "setloc target lands in the audio track");

  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "read errors on audio without cdda");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "read error status");
  check(cdrom_result(machine) == 0x40, "read error byte 40h");
  check(!machine->cdrom.seeking, "read does not start a seek without cdda");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // Double speed (bit 7) alone must not enable audio reads.
  cdrom_send_param(machine, 0x80);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "double speed does not enable cdda");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "double-speed read error status");
  check(cdrom_result(machine) == 0x40, "double-speed read error byte 40h");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // CDDA is Setmode bit 0.
  cdrom_send_param(machine, 0x01);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "read starts with cdda enabled");
  check(machine->cdrom.seeking, "read starts its implicit seek");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // MotorOn during an active read leaves the read alone.
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_MOTORON);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "motoron errors during a read");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "motoron error status during a read");
  check(cdrom_result(machine) == 0x20, "motoron error byte during a read");
  check(machine->cdrom.seeking && machine->cdrom.read_after_seek,
        "motoron does not stop the read");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // Complete the implicit seek, then a Read without a new Setloc continues.
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  check(machine->cdrom.reading && !machine->cdrom.seeking,
        "implicit seek completes");
  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "read acknowledges while active");
  check(!machine->cdrom.seeking && machine->cdrom.reading,
        "read continues without a new setloc");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // GetQ returns the Lead-In SubQ for a point.
  cdrom_send_param(machine, 0x01); // ADR=1
  cdrom_send_param(machine, 0x02); // point = track 2
  cdrom_send_command(machine, CDROM_CMD_GETQ);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "getq acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "getq completes");
  u8 q[11];
  for (u32 i = 0; i < 11; i++) {
    q[i] = cdrom_result(machine);
  }
  check(q[0] == 0x10 && q[1] == 0x02 && q[2] == 0x01, "getq adr and point");
  check(q[7] == 0x00 && q[8] == 0x04 && q[9] == 0x00, "getq lead-in msf");
  check(q[10] == 0, "getq peak");
  cdrom_clear_cause(machine);
  machine_step(machine);

  arena_destroy(arena);
}
void test_cdrom_getid() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.region = DiscRegion::America;
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
      .region = ConsoleRegion::America,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_GETID);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "getid acknowledges");
  check(cdrom_result(machine) == machine->cdrom.stat, "getid ack status");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "getid completes");

  u8 id[8];
  for (u32 i = 0; i < 8; i++) {
    id[i] = cdrom_result(machine);
  }
  check(id[0] == 0x02 && id[1] == 0x00 && id[2] == 0x20 && id[3] == 0x00,
        "getid response header");
  check(memcmp(id + 4, "SCEA", 4) == 0, "getid american scex");
  cdrom_clear_cause(machine);
  machine_step(machine);

  machine->region = ConsoleRegion::Europe;
  machine->cdrom.region = ConsoleRegion::Europe;
  cdrom_send_command(machine, CDROM_CMD_GETID);
  machine_step(machine);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  for (u32 i = 0; i < 8; i++) {
    id[i] = cdrom_result(machine);
  }
  check(memcmp(id + 4, "SCEE", 4) == 0, "getid european scex");
  cdrom_clear_cause(machine);
  machine_step(machine);

  machine->region = ConsoleRegion::Japan;
  machine->cdrom.region = ConsoleRegion::Japan;
  cdrom_send_command(machine, CDROM_CMD_GETID);
  machine_step(machine);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  for (u32 i = 0; i < 8; i++) {
    id[i] = cdrom_result(machine);
  }
  check(memcmp(id + 4, "SCEI", 4) == 0, "getid japanese scex");

  arena_destroy(arena);
}
void test_cdrom_read() {
  Arena* arena = arena_create(64 << 20);
  u8* data = push_array(arena, u8, 200 * DISC_USER_DATA_SIZE);
  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = 200 * DISC_USER_DATA_SIZE;
  disc.files[0].sector_size = DISC_USER_DATA_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].end_lba = 200;
  disc.lead_out_lba = 200;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);
  Cdrom* cdrom = &machine->cdrom;

  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_step(cdrom, 0);
  check(cdrom->cause == CDROM_CAUSE_ACK, "setloc acknowledges before read");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  check(cdrom->cause == CDROM_CAUSE_ACK, "read acknowledges");
  check((cdrom->stat & CDROM_STAT_SEEKING) != 0, "read starts with a seek");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);
  check(cdrom->reading, "read is active");
  check((cdrom->stat & CDROM_STAT_READING) != 0, "reading status bit");

  cdrom_step(cdrom, CDROM_SECTOR_CYCLES - 1);
  check(cdrom->cause == CDROM_CAUSE_NONE, "no sector before the period");
  cdrom_step(cdrom, 1);
  check(cdrom->cause == CDROM_CAUSE_DATA, "data ready at the sector period");
  check(cdrom->last_data_lba == 0 && cdrom->position_lba == 1,
        "first sector position");
  check(cdrom->data_len == DISC_USER_DATA_SIZE && cdrom->data_pending,
        "sector staged");

  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA,
        "the pending data cause stays visible");
  check(cdrom->position_lba == 2, "the skipped sector advances the position");
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->position_lba == 3,
        "a second skipped sector advances the position again");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA, "the next sector is delivered");
  check(cdrom->last_data_lba == 3, "newest sector delivered");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_step(cdrom, 0);
  check(cdrom->cause == CDROM_CAUSE_ACK, "pause acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(cdrom->cause == CDROM_CAUSE_COMPLETE, "pause completes");
  cdrom_clear_cause(machine);
  check(!cdrom->reading && (cdrom->stat & CDROM_STAT_READING) == 0,
        "pause stops reading");

  cdrom_send_param(machine, 0x80);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES / 2 - 1);
  check(cdrom->cause == CDROM_CAUSE_NONE, "double speed waits half a period");
  cdrom_step(cdrom, 1);
  check(cdrom->cause == CDROM_CAUSE_DATA,
        "double speed delivers at half a period");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);

  cdrom_send_param(machine, 0x00);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);

  cdrom_send_setloc(machine, 0x00, 0x04, 0x49); // LBA 199
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 199,
        "last sector before the lead-out");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_END, "end cause at the lead-out");
  check(!cdrom->reading, "reading stops at the lead-out");

  arena_destroy(arena);
}
void test_cdrom_data_window() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);
  Cdrom* cdrom = &machine->cdrom;

  for (u32 i = 0; i < DISC_USER_DATA_SIZE; i++) {
    cdrom->data[i] = (u8)i;
  }
  cdrom->data_len = DISC_USER_DATA_SIZE;
  cdrom->data_pending = true;
  cdrom->data_pos = 0;
  cdrom->data_request = false;

  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x80); // BFRD
  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 0x40) != 0,
        "drqsts after bfrd");
  for (u32 i = 0; i < DISC_USER_DATA_SIZE; i++) {
    check((u8)bus_read8(&machine->bus, CDROM_REG_PARAMETER) == (u8)i,
          "data byte order");
  }
  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 0x40) == 0,
        "drqsts clears at the end");
  check((u8)bus_read8(&machine->bus, CDROM_REG_PARAMETER) ==
            cdrom->data[DISC_USER_DATA_SIZE - 8],
        "2048 mode pad byte");

  for (u32 i = 0; i < DISC_DATA_WINDOW_SIZE; i++) {
    cdrom->data[i] = (u8)(i * 3u);
  }
  cdrom->data_len = DISC_DATA_WINDOW_SIZE;
  cdrom->data_pending = true;
  cdrom->data_pos = 0;
  cdrom->data_request = false;

  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x80);
  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 0x40) != 0,
        "drqsts for the whole sector");
  u32 word = bus_read32(&machine->bus, CDROM_REG_PARAMETER);
  check((u8)word == cdrom->data[0] && (u8)(word >> 8) == cdrom->data[1] &&
            (u8)(word >> 16) == cdrom->data[2] &&
            (u8)(word >> 24) == cdrom->data[3],
        "word read returns four successive bytes");
  check((u8)bus_read8(&machine->bus, CDROM_REG_PARAMETER) == cdrom->data[4],
        "word read advanced the cursor by four");
  for (u32 i = 5; i < DISC_DATA_WINDOW_SIZE; i++) {
    bus_read8(&machine->bus, CDROM_REG_PARAMETER);
  }
  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 0x40) == 0,
        "drqsts clears at the end of the whole sector");
  check((u8)bus_read8(&machine->bus, CDROM_REG_PARAMETER) ==
            cdrom->data[DISC_DATA_WINDOW_SIZE - 4],
        "2340 mode pad byte");

  arena_destroy(arena);
}
void test_cdrom_xa_filter() {
  Arena* arena = arena_create(64 << 20);
  u32 const sector_count = 8;
  u8* data = push_array(arena, u8, sector_count * DISC_SECTOR_SIZE);
  for (u32 i = 0; i < sector_count; i++) {
    u8* sector = data + i * DISC_SECTOR_SIZE;
    sector[15] = 2;
  }
  data[1 * DISC_SECTOR_SIZE + 16] = 0;    // file 0
  data[1 * DISC_SECTOR_SIZE + 17] = 0;    // channel 0
  data[1 * DISC_SECTOR_SIZE + 18] = 0x64; // audio + real-time
  data[2 * DISC_SECTOR_SIZE + 16] = 1;    // file 1
  data[2 * DISC_SECTOR_SIZE + 17] = 2;    // channel 2
  data[2 * DISC_SECTOR_SIZE + 18] = 0x64;

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = sector_count * DISC_SECTOR_SIZE;
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].end_lba = sector_count;
  disc.lead_out_lba = sector_count;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);
  Cdrom* cdrom = &machine->cdrom;

  // XA mode consumes real-time audio sectors without a host cause.
  cdrom_send_param(machine, 0x40);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);

  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 0,
        "data sector arrives");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_NONE && cdrom->position_lba == 2,
        "real-time XA sector is consumed");
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_NONE && cdrom->position_lba == 3,
        "second real-time XA sector is consumed");
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 3,
        "data after XA sectors arrives");
  cdrom_clear_cause(machine);

  // Filtering drops non-matching real-time sectors and keeps data.
  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_send_param(machine, 0x08);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_param(machine, 0x01);
  cdrom_send_param(machine, 0x02);
  cdrom_send_command(machine, CDROM_CMD_SETFILTER);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);

  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 0,
        "filter data sector");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_NONE, "filter mismatch is dropped");
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 2,
        "filter match is delivered");
  cdrom_clear_cause(machine);

  // Without XA mode or filtering, real-time sectors reach the host.
  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_send_param(machine, 0x00);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);

  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 0,
        "plain data sector");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 1,
        "real-time sector reaches the host without XA or filtering");

  arena_destroy(arena);
}
void test_cdrom_dma() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);
  Cdrom* cdrom = &machine->cdrom;

  for (u32 i = 0; i < DISC_USER_DATA_SIZE; i++) {
    cdrom->data[i] = (u8)(i ^ 0x5Au);
  }
  cdrom->data_len = DISC_USER_DATA_SIZE;
  cdrom->data_pending = true;
  cdrom->data_pos = 0;
  cdrom->data_request = false;

  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x80); // BFRD

  bus_write32(&machine->bus, DMA_BASE + DMA_DPCR_OFFSET,
              DMA_DPCR_RESET | 0x00008000u);
  bus_write32(&machine->bus, DMA_BASE + DMA_DICR_OFFSET, 0x00880000u);
  bus_write32(&machine->bus, dma_channel_addr(DMA_CHANNEL_CDROM, 0),
              0x00100000u); // D3_MADR
  bus_write32(&machine->bus, dma_channel_addr(DMA_CHANNEL_CDROM, 4),
              512u); // D3_BCR, manual words
  bus_write32(&machine->bus, dma_channel_addr(DMA_CHANNEL_CDROM, 8),
              0x11000000u); // start, device to RAM

  dma_run_pending(machine);
  for (u32 i = 0; i < DISC_USER_DATA_SIZE; i++) {
    check(machine->bus.ram[0x100000 + i] == (u8)(i ^ 0x5Au),
          "cdrom dma byte order");
  }
  check((machine->dma.channel[DMA_CHANNEL_CDROM].chcr & DMA_CHCR_START) == 0,
        "cdrom dma clears start");
  check(machine->dma.channel[DMA_CHANNEL_CDROM].madr == 0x00100000u,
        "cdrom burst dma leaves madr at the written address");
  check(machine->dma.channel[DMA_CHANNEL_CDROM].bcr == 512u,
        "cdrom burst dma leaves bcr at the written value");
  check((machine->dma.interrupt & (1u << (24 + DMA_CHANNEL_CDROM))) != 0,
        "cdrom dma raises the channel flag");
  check(!cdrom->data_request, "cdrom dma drains the window");

  // Starting with no prepared data completes and releases the channel.
  bus_write32(&machine->bus, dma_channel_addr(DMA_CHANNEL_CDROM, 0),
              0x00101000u);
  bus_write32(&machine->bus, dma_channel_addr(DMA_CHANNEL_CDROM, 4), 4u);
  bus_write32(&machine->bus, dma_channel_addr(DMA_CHANNEL_CDROM, 8),
              0x11000000u);
  dma_run_pending(machine);
  check((machine->dma.channel[DMA_CHANNEL_CDROM].chcr & DMA_CHCR_START) == 0,
        "empty cdrom dma releases the channel");
  check(machine->dma.cdrom_underflow_reported,
        "empty cdrom dma reports a diagnostic");

  arena_destroy(arena);
}
void test_cdrom_xa_decode() {
  Arena* arena = arena_create(64 << 20);
  u8* data = push_array(arena, u8, 8 * DISC_SECTOR_SIZE);
  mem_zero(data, (iz)(8 * DISC_SECTOR_SIZE));
  for (u32 s = 0; s < 8; s++) {
    u8* raw = data + (iz)s * DISC_SECTOR_SIZE;
    raw[12] = 0;
    raw[13] = 2;
    raw[14] = 0;
    raw[15] = 2;
    raw[16] = 1;
    raw[17] = 1;
    raw[18] = 0x64; // audio + real-time + form 2
    raw[19] = 0x01; // stereo, 37.8 kHz, 4-bit
    raw[20] = raw[16];
    raw[21] = raw[17];
    raw[22] = raw[18];
    raw[23] = raw[19];
    for (u32 portion = 0; portion < 18; portion++) {
      u8* p = raw + 24 + (iz)portion * 128;
      for (u32 i = 16; i < 128; i++) {
        p[i] = 0x11; // nibble 1 in both channels
      }
    }
  }

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = 8 * DISC_SECTOR_SIZE;
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].end_lba = 8;
  disc.lead_out_lba = 8;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_param(machine, 0x40); // XA-ADPCM on
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "xa read acknowledges");
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  cdrom_step(&machine->cdrom, CDROM_SECTOR_CYCLES);

  check(machine->cdrom.xa_active, "xa sector decodes");
  check((bus_read8(&machine->bus, CDROM_REG_INDEX) & 0x04) != 0,
        "xa sets ADPBUSY");
  check(machine->cdrom.cause == CDROM_CAUSE_NONE, "xa produces no data-ready");
  // The stream primes one sector of lag before the first sector plays.
  bool primed_silent = true;
  for (u32 i = 0; i < CDROM_XA_PRIME_FRAMES; i++) {
    s16 prime_left = 0;
    s16 prime_right = 0;
    cdrom_cdda_frame(&machine->cdrom, &prime_left, &prime_right);
    primed_silent = primed_silent && prime_left == 0 && prime_right == 0;
  }
  check(primed_silent, "xa stream primes silence before first sector");

  s16 left = 0;
  s16 right = 0;
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(left == 4096 && right == 4096, "xa first sample");

  arena_destroy(arena);
}

// Builds a machine reading a disc of stereo 37.8 kHz XA sectors (filter 0,
// header shift/filter 0) whose every data nibble is `nibbles[i]`, so sector i
// decodes to the constant sample nibbles[i] << 12. XA mode is on and a ReadN
// is running from LBA 0; sectors arrive one per CDROM_SECTOR_CYCLES step.
static Machine* xa_queue_machine(Arena* arena, u8 const* nibbles,
                                 u32 sector_count) {
  u8* data = push_array(arena, u8, (iz)sector_count * DISC_SECTOR_SIZE);
  mem_zero(data, (iz)sector_count * DISC_SECTOR_SIZE);
  for (u32 s = 0; s < sector_count; s++) {
    u8* raw = data + (iz)s * DISC_SECTOR_SIZE;
    raw[12] = 0;
    raw[13] = 2;
    raw[14] = (u8)s; // BCD frame, sectors stay below 10 here
    raw[15] = 2;
    raw[16] = 1;
    raw[17] = 1;
    raw[18] = 0x64; // audio + real-time + form 2
    raw[19] = 0x01; // stereo, 37.8 kHz, 4-bit
    raw[20] = raw[16];
    raw[21] = raw[17];
    raw[22] = raw[18];
    raw[23] = raw[19];
    u8 const nibble = (u8)(nibbles[s] | (nibbles[s] << 4));
    for (u32 portion = 0; portion < 18; portion++) {
      u8* p = raw + 24 + (iz)portion * 128;
      for (u32 i = 16; i < 128; i++) {
        p[i] = nibble;
      }
    }
  }

  Disc* disc = push_struct(arena, Disc);
  disc->present = true;
  disc->file_count = 1;
  disc->files[0].map.data = data;
  disc->files[0].map.size = (iz)sector_count * DISC_SECTOR_SIZE;
  disc->files[0].sector_size = DISC_SECTOR_SIZE;
  disc->track_count = 1;
  disc->tracks[0].number = 1;
  disc->tracks[0].mode = DiscTrackMode::Mode2;
  disc->tracks[0].end_lba = sector_count;
  disc->lead_out_lba = sector_count;

  MachineConfig config{
      .disc = disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_param(machine, 0x40); // XA-ADPCM on
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  return machine;
}

static s16 xa_consume_frame(Machine* machine) {
  s16 left = 0;
  s16 right = 0;
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(left == right, "xa frame channels match");
  return left;
}

// A full-rate stereo XA sector (2016 samples at 37.8 kHz) resamples to
// exactly 2352 output frames at 44.1 kHz.
static u32 const XA_TEST_SECTOR_FRAMES = 2352;

void test_cdrom_xa_burst_consumption() {
  u8 const nibbles[4] = {1, 2, 3, 4};

  // Burst: both sectors delivered before any frame is consumed.
  Arena* arena = arena_create(64 << 20);
  Machine* burst = xa_queue_machine(arena, nibbles, 4);
  cdrom_step(&burst->cdrom, CDROM_SECTOR_CYCLES);
  cdrom_step(&burst->cdrom, CDROM_SECTOR_CYCLES);
  check(burst->cdrom.xa_queue.count == 2,
        "two xa sectors queued before consumption");
  check(burst->cdrom.xa_prime == CDROM_XA_PRIME_FRAMES,
        "stream start primes one sector of lag");
  for (u32 i = 0; i < CDROM_XA_PRIME_FRAMES; i++) {
    check(xa_consume_frame(burst) == 0, "priming frames are silence");
  }

  u32 mismatches = 0;
  s16 boundary = 0;
  for (u32 i = 0; i < 2 * XA_TEST_SECTOR_FRAMES; i++) {
    s16 frame = xa_consume_frame(burst);
    if (i == XA_TEST_SECTOR_FRAMES) {
      boundary = frame;
    }
    s16 expected =
        (s16)((i < XA_TEST_SECTOR_FRAMES ? nibbles[0] : nibbles[1]) << 12);
    if (frame != expected) {
      mismatches++;
    }
  }
  check(mismatches == 0,
        "burst frames are sector 1 then sector 2 with no gap or skip");
  check(boundary == (s16)(nibbles[1] << 12),
        "sector boundary lands at frame 2352");
  arena_destroy(arena);

  // Interleaved: the same sectors consumed at delivery pace agree.
  Arena* arena2 = arena_create(64 << 20);
  Machine* paced = xa_queue_machine(arena2, nibbles, 4);
  mismatches = 0;
  for (u32 s = 0; s < 2; s++) {
    cdrom_step(&paced->cdrom, CDROM_SECTOR_CYCLES);
    // Priming happens once at stream start, not on later idle enqueues.
    u32 const prime_frames = s == 0 ? CDROM_XA_PRIME_FRAMES : 0;
    for (u32 i = 0; i < prime_frames; i++) {
      if (xa_consume_frame(paced) != 0) {
        mismatches++;
      }
    }
    for (u32 i = 0; i < XA_TEST_SECTOR_FRAMES; i++) {
      if (xa_consume_frame(paced) != (s16)(nibbles[s] << 12)) {
        mismatches++;
      }
    }
  }
  check(mismatches == 0, "paced consumption matches burst consumption");
  arena_destroy(arena2);
}

void test_cdrom_xa_queue_overflow() {
  u8 const nibbles[8] = {1, 2, 3, 4, 5, 6, 7, 1};
  Arena* arena = arena_create(64 << 20);
  Machine* machine = xa_queue_machine(arena, nibbles, 8);

  // Start sector 1 playing, then deliver five more sectors: the queue
  // (depth 4) drops the oldest queued sector (nibble 2) to fit nibble 6.
  cdrom_step(&machine->cdrom, CDROM_SECTOR_CYCLES);
  for (u32 i = 0; i < CDROM_XA_PRIME_FRAMES; i++) {
    check(xa_consume_frame(machine) == 0, "priming frames are silence");
  }
  check(xa_consume_frame(machine) == (s16)(nibbles[0] << 12),
        "first sector starts playing");
  for (u32 i = 0; i < 5; i++) {
    cdrom_step(&machine->cdrom, CDROM_SECTOR_CYCLES);
  }
  check(machine->cdrom.xa_queue.count == CDROM_XA_QUEUE_SECTORS,
        "queue stays at capacity");

  u32 mismatches = 0;
  u32 consumed = 1; // the frame consumed above to start sector 1
  while (consumed < XA_TEST_SECTOR_FRAMES) {
    if (xa_consume_frame(machine) != (s16)(nibbles[0] << 12)) {
      mismatches++;
    }
    consumed++;
  }
  check(mismatches == 0,
        "playing sector is not overwritten when the queue overflows");
  check(xa_consume_frame(machine) == (s16)(nibbles[2] << 12),
        "oldest queued sector was dropped, next surviving sector plays");

  arena_destroy(arena);
}

void test_cdrom_xa_queue_clear() {
  u8 const nibbles[4] = {1, 2, 3, 4};

  // Pause discards the queued sector.
  Arena* arena = arena_create(64 << 20);
  Machine* machine = xa_queue_machine(arena, nibbles, 4);
  cdrom_step(&machine->cdrom, CDROM_SECTOR_CYCLES);
  check(machine->cdrom.xa_queue.count == 1, "xa sector queued before pause");
  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_step(&machine->cdrom, 0);
  check(!machine->cdrom.xa_active && machine->cdrom.xa_queue.count == 0,
        "pause clears queued xa audio");
  bool silent = true;
  for (u32 i = 0; i < 4; i++) {
    silent = silent && xa_consume_frame(machine) == 0;
  }
  check(silent, "no pre-pause xa frames are supplied after pause");
  arena_destroy(arena);

  // A plain seek discards queued audio; the next read plays the new sector.
  Arena* arena2 = arena_create(64 << 20);
  Machine* seeker = xa_queue_machine(arena2, nibbles, 4);
  cdrom_step(&seeker->cdrom, CDROM_SECTOR_CYCLES);

  cdrom_send_setloc(seeker, 0x00, 0x02, 0x02);
  cdrom_promote(seeker);
  cdrom_clear_cause(seeker);
  cdrom_send_command(seeker, CDROM_CMD_SEEKL);
  machine_step(seeker);
  cdrom_clear_cause(seeker);
  cdrom_step(&seeker->cdrom, CDROM_SEEK_CYCLES);
  cdrom_promote(seeker);
  cdrom_clear_cause(seeker);
  check(seeker->cdrom.xa_queue.count == 0 && seeker->cdrom.xa_prime == 0,
        "seek completion clears queued xa audio and priming");

  cdrom_send_command(seeker, CDROM_CMD_READN);
  machine_step(seeker);
  cdrom_clear_cause(seeker);
  cdrom_step(&seeker->cdrom, CDROM_SEEK_CYCLES);
  cdrom_step(&seeker->cdrom, CDROM_SECTOR_CYCLES);
  for (u32 i = 0; i < CDROM_XA_PRIME_FRAMES; i++) {
    check(xa_consume_frame(seeker) == 0, "post-seek stream primes silence");
  }
  check(xa_consume_frame(seeker) == (s16)(nibbles[2] << 12),
        "post-seek read plays the sector at the seek target");

  arena_destroy(arena2);
}
