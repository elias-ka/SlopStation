#include "base.h"
#include "debug_state.h"
#include "machine.h"
#include "test_support.h"

#include <cstring>
#include <print>

inline constexpr u32 DEBUG_STATE_REGION_COUNT = 20;

void test_debug_state_regions() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  check(debug_state_region_count() == DEBUG_STATE_REGION_COUNT,
        "debug region count");
  bool seen[(u32)DebugSubsystem::Count] = {};
  u32 state_regions = 0;
  u32 buffer_regions = 0;

  for (u32 i = 0; i < debug_state_region_count(); i++) {
    DebugRegionInfo const& region = debug_state_region(i);
    check(region.name && region.name[0] != 0, "debug region name");
    check(region.size > 0, "debug region size");
    check((u64)region.base + region.size <= 0x100000000ull,
          "debug region range");

    for (u32 j = 0; j < i; j++) {
      DebugRegionInfo const& other = debug_state_region(j);
      bool disjoint = (u64)region.base + region.size <= other.base ||
                      (u64)other.base + other.size <= region.base;
      check(disjoint, "debug regions do not overlap");
    }

    DebugRegionInfo const* found = nullptr;
    u32 offset = 0;
    check(debug_state_region_lookup(region.base, &found, &offset),
          "region base lookup");
    check(found == &region && offset == 0, "region base identity");
    check(debug_state_region_lookup(region.base + region.size - 1, &found,
                                    &offset),
          "region last byte lookup");
    check(found == &region && offset == region.size - 1,
          "region last byte identity");

    if (region.is_buffer) {
      buffer_regions++;
    } else {
      check((u32)region.subsystem < (u32)DebugSubsystem::Count,
            "state region has a subsystem");
      check(!seen[(u32)region.subsystem], "state region is unique");
      seen[(u32)region.subsystem] = true;
      state_regions++;
      DebugStructDesc const* desc =
          debug_state_struct_for_subsystem(region.subsystem);
      check(desc != nullptr, "state region has a descriptor");
      check(desc->size == region.size, "descriptor and region sizes agree");
      check(desc->size <= 0x10000, "state region fits its block");
    }
  }

  check(state_regions == (u32)DebugSubsystem::Count,
        "every subsystem has a region");
  check(buffer_regions == 6, "six buffer regions");
  for (u32 i = 0; i < (u32)DebugSubsystem::Count; i++) {
    check(seen[i], "subsystem region present");
  }

  u32 first_word = 0;
  check(debug_state_read(state, DebugSubsystem::Gpu, 0, 4, &first_word),
        "region table supports state reads");
  u8 gpu_base[4] = {};
  check(debug_state_read_address(state, 0xE0030000u, 4, gpu_base),
        "gpu state base address read");

  arena_destroy(arena);
}

void test_debug_state_mirrors() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  machine->cpu.gpr[4] = 0xDEADBEEF;
  machine->cpu.pending_load.reg = 7;
  machine->cpu.pending_load.value = 0x12345678;
  machine->bus.ram_mirror_size = 0x200000;
  machine->bus.bios_mirror_enabled = true;
  machine->cache.block_count = 77;
  machine->cache.enabled = true;
  machine->device_cycles = 99;
  machine->device_hblank_ticks = 3;
  machine->io_regs[96] = 0x5A;
  machine->gpu.status = 0x14802000;
  machine->gpu.draw_area_left = -5;
  machine->gpu.gp0_params[2] = 0x12345678;
  machine->timers.channel[0].counter = 0x1234;
  machine->timers.channel[0].mode = 0x0045;
  machine->dma.channel[2].madr = 0x1F801000;
  machine->dma.control = 0x07654321;
  machine->interrupts.status = 0x00000401;
  machine->spu.regs[4] = 0xABCD;
  machine->spu.voice[3].pitch_reg = 0x1234;
  machine->spu.voice[3].sweep_left.step = -3;
  machine->spu.control = 0xC000;
  machine->cdrom.bank = 2;
  machine->cdrom.pending[0].cause = 5;
  machine->cdrom.param[3] = 0x77;
  machine->mdec.quant_y[5] = 0x4321;
  machine->mdec.depth = 2;
  machine->sio0.mode = 0x1234;
  machine->sio0.port[0].pad.state.buttons = 0xFFFE;
  machine->sio0.port[0].card.flag = 0x08;
  machine->sio0.port[0].card.buffer[3] = 0x5A;
  machine->cdrom.disc.track_count = 2;
  machine->cdrom.disc.tracks[1].start_lba = 0x1234;
  machine->cdrom.disc.tracks[1].mode = DiscTrackMode::Mode2;
  machine->cdrom.disc.title[0] = 'X';
  machine->cpu.gte.v[1].x = 0x1234;
  machine->cpu.gte.rgb[2].g = 0xAB;
  machine->cpu.gte.flag = 0x40000000;
  debug_state_invalidate(state);

  DebugFieldView view = {};

  check(debug_state_get(state, "cpu.gpr[4]", &view), "cpu gpr path");
  check(view.data && *(u32 const*)view.data == 0xDEADBEEF, "cpu gpr value");
  check(debug_state_get(state, "cpu.pending_load.reg", &view),
        "pending load path");
  check(view.data && *(u32 const*)view.data == 7, "pending load value");

  check(debug_state_get(state, "bus.ram_mirror_size", &view),
        "bus mirror path");
  check(view.data && *(u32 const*)view.data == 0x200000, "bus mirror value");
  check(debug_state_get(state, "bus.bios_mirror_enabled", &view),
        "bus bios mirror path");
  check(view.data && *(bool const*)view.data, "bus bios mirror value");

  check(debug_state_get(state, "cache.block_count", &view), "cache count path");
  check(view.data && *(u32 const*)view.data == 77, "cache count value");
  check(debug_state_get(state, "cache.enabled", &view), "cache enabled path");
  check(view.data && *(bool const*)view.data, "cache enabled value");

  check(debug_state_get(state, "machine.device_cycles", &view),
        "machine cycles path");
  check(view.data && *(u32 const*)view.data == 99, "machine cycles value");
  check(debug_state_get(state, "machine.io_regs[96]", &view),
        "machine io path");
  check(view.data && *view.data == 0x5A, "machine io value");

  check(debug_state_get(state, "gpu.status", &view), "gpu status path");
  check(view.data && *(u32 const*)view.data == 0x14802000, "gpu status value");
  check(debug_state_get(state, "gpu.draw_area_left", &view), "gpu draw path");
  check(view.data && *(s32 const*)view.data == -5, "gpu draw value");
  check(debug_state_get(state, "gpu.gp0_params[2]", &view), "gpu param path");
  check(view.data && *(u32 const*)view.data == 0x12345678, "gpu param value");

  check(debug_state_get(state, "timers.channel[0].counter", &view),
        "timer counter path");
  check(view.data && *(u16 const*)view.data == 0x1234, "timer counter value");
  check(debug_state_get(state, "timers.channel[0].mode", &view),
        "timer mode path");
  check(view.data && *(u16 const*)view.data == 0x0045, "timer mode value");

  check(debug_state_get(state, "dma.channel[2].madr", &view),
        "dma channel path");
  check(view.data && *(u32 const*)view.data == 0x1F801000, "dma channel value");
  check(debug_state_get(state, "dma.control", &view), "dma control path");
  check(view.data && *(u32 const*)view.data == 0x07654321, "dma control value");
  check(debug_state_get(state, "interrupts.status", &view), "interrupt path");
  check(view.data && *(u32 const*)view.data == 0x00000401, "interrupt value");

  check(debug_state_get(state, "spu.regs[4]", &view), "spu regs path");
  check(view.data && *(u16 const*)view.data == 0xABCD, "spu regs value");
  check(debug_state_get(state, "spu.voice[3].pitch_reg", &view),
        "spu voice path");
  check(view.data && *(u16 const*)view.data == 0x1234, "spu voice value");
  check(debug_state_get(state, "spu.voice[3].sweep_left.step", &view),
        "spu sweep path");
  check(view.data && *(s32 const*)view.data == -3, "spu sweep value");
  check(debug_state_get(state, "spu.control", &view), "spu control path");
  check(view.data && *(u16 const*)view.data == 0xC000, "spu control value");

  check(debug_state_get(state, "cdrom.bank", &view), "cdrom bank path");
  check(view.data && *view.data == 2, "cdrom bank value");
  check(debug_state_get(state, "cdrom.pending[0].cause", &view),
        "cdrom pending path");
  check(view.data && *view.data == 5, "cdrom pending value");
  check(debug_state_get(state, "cdrom.param[3]", &view), "cdrom param path");
  check(view.data && *view.data == 0x77, "cdrom param value");

  check(debug_state_get(state, "mdec.quant_y[5]", &view), "mdec quant path");
  check(view.data && *(u16 const*)view.data == 0x4321, "mdec quant value");
  check(debug_state_get(state, "mdec.depth", &view), "mdec depth path");
  check(view.data && *view.data == 2, "mdec depth value");

  check(debug_state_get(state, "sio0.mode", &view), "sio0 mode path");
  check(view.data && *(u16 const*)view.data == 0x1234, "sio0 mode value");
  check(debug_state_get(state, "sio0.port[0].pad.state.buttons", &view),
        "pad path");
  check(view.data && *(u16 const*)view.data == 0xFFFE, "pad value");
  check(debug_state_get(state, "sio0.port[0].card.flag", &view),
        "card flag path");
  check(view.data && *view.data == 0x08, "card flag value");
  check(debug_state_get(state, "sio0.port[0].card.buffer[3]", &view),
        "card buffer path");
  check(view.data && *view.data == 0x5A, "card buffer value");

  check(debug_state_get(state, "disc.track_count", &view),
        "disc track count path");
  check(view.data && *(iz const*)view.data == 2, "disc track count value");
  check(debug_state_get(state, "disc.tracks[1].start_lba", &view),
        "disc track path");
  check(view.data && *(u32 const*)view.data == 0x1234, "disc track value");
  check(debug_state_get(state, "disc.tracks[1].mode", &view), "disc mode path");
  check(view.data && *view.data == (u8)DiscTrackMode::Mode2, "disc mode value");
  check(debug_state_get(state, "disc.title[0]", &view), "disc title path");
  check(view.data && *(char const*)view.data == 'X', "disc title value");

  check(debug_state_get(state, "gte.v[1].x", &view), "gte vertex path");
  check(view.data && *(s16 const*)view.data == 0x1234, "gte vertex value");
  check(debug_state_get(state, "gte.rgb[2].c[1]", &view), "gte rgb path");
  check(view.data && *view.data == 0xAB, "gte rgb value");
  check(debug_state_get(state, "gte.flag", &view), "gte flag path");
  check(view.data && *(u32 const*)view.data == 0x40000000, "gte flag value");

  u64 pointer_value = ~(u64)0;
  check(debug_state_read(state, DebugSubsystem::Bus, offsetof(Bus, ram),
                         (u32)sizeof(void*), &pointer_value),
        "bus pointer read");
  check(pointer_value == 0, "bus pointer excluded");
  u64 child_value = ~(u64)0;
  check(debug_state_read(state, DebugSubsystem::Cpu, offsetof(Cpu, gte),
                         (u32)sizeof(u64), &child_value),
        "cpu child read");
  check(child_value == 0, "cpu child view excluded from parent mirror");

  arena_destroy(arena);
}

void test_debug_state_buffers() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  machine->gpu.vram[0] = 0x1234;
  machine->spu.ram[0] = 0x56;
  machine->sio0.port[0].card.data[0] = 0xAB;
  machine->mdec.input[0] = 0x11223344;
  machine->mdec.output[0] = 0x77;

  u16 pixel = 0;
  check(debug_state_read_address(state, 0xF0000000u, 2, &pixel), "vram read");
  check(pixel == 0x1234, "vram value");
  u8 sample = 0;
  check(debug_state_read_address(state, 0xF1000000u, 1, &sample),
        "spu ram read");
  check(sample == 0x56, "spu ram value");
  u8 card = 0;
  check(debug_state_read_address(state, 0xF2000000u, 1, &card), "card0 read");
  check(card == 0xAB, "card0 value");
  check(debug_state_read_address(state, 0xF2020000u, 1, &card), "card1 read");
  check(card == 0, "card1 empty slot reads zero");
  u32 mdec = 0;
  check(debug_state_read_address(state, 0xF3000000u, 4, &mdec),
        "mdec input read");
  check(mdec == 0x11223344, "mdec input value");
  check(debug_state_read_address(state, 0xF4000000u, 1, &sample),
        "mdec output read");
  check(sample == 0x77, "mdec output value");

  u32 expected_sizes[] = {0x100000, 0x80000, 0x20000,
                          0x20000,  0x40000, 0x100000};
  u32 buffer_size_index = 0;
  for (u32 i = 0; i < debug_state_region_count(); i++) {
    DebugRegionInfo const& region = debug_state_region(i);
    if (!region.is_buffer) {
      continue;
    }
    check(buffer_size_index < (u32)countof(expected_sizes),
          "buffer size index");
    check(region.size == expected_sizes[buffer_size_index],
          "buffer region size");
    buffer_size_index++;
  }
  check(buffer_size_index == (u32)countof(expected_sizes),
        "all buffer sizes checked");

  u8 too_large[8] = {};
  check(!debug_state_read_address(state, 0xF0000000u, 0x100001u, too_large),
        "oversized buffer read rejected");
  check(!debug_state_read_address(state, 0xE0000000u + sizeof(Machine), 4,
                                  too_large),
        "read beyond state region rejected");

  arena_destroy(arena);
}

void test_debug_state_dirty() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  u64 cycles = machine->cpu.cycles_total;
  u32 scanline = machine->gpu.scanline;
  u32 spu_accum = machine->spu.cycle_accum;
  u32 cd_position = machine->cdrom.position_lba;

  DebugState* state = debug_state_create(arena, machine);
  check(machine->cpu.cycles_total == cycles, "create does not advance cycles");
  check(machine->gpu.scanline == scanline, "create does not advance gpu");
  check(machine->spu.cycle_accum == spu_accum, "create does not advance spu");
  check(machine->cdrom.position_lba == cd_position,
        "create does not advance cdrom");

  machine->gpu.status = 0x10000000;
  DebugFieldView view = {};
  check(debug_state_get(state, "gpu.status", &view), "dirty initial read");
  check(view.data && *(u32 const*)view.data == 0x10000000,
        "dirty initial value");

  machine->gpu.status = 0x20000000;
  check(debug_state_get(state, "gpu.status", &view), "dirty cached read");
  check(view.data && *(u32 const*)view.data == 0x10000000,
        "mirror caches until invalidated");

  debug_state_invalidate_subsystem(state, DebugSubsystem::Gpu);
  check(debug_state_get(state, "gpu.status", &view), "dirty refreshed read");
  check(view.data && *(u32 const*)view.data == 0x20000000,
        "mirror refreshes after invalidate");
  check(debug_state_get(state, "gpu.status", &view), "dirty repeated read");
  check(view.data && *(u32 const*)view.data == 0x20000000,
        "repeated read is identical");

  debug_state_invalidate(state);
  check(debug_state_get(state, "gpu.status", &view), "dirty full invalidate");
  check(view.data && *(u32 const*)view.data == 0x20000000,
        "full invalidate refreshes");

  check(machine->cpu.cycles_total == cycles, "reads do not advance cycles");
  check(machine->gpu.scanline == scanline, "reads do not advance gpu");
  check(machine->spu.cycle_accum == spu_accum, "reads do not advance spu");
  check(machine->cdrom.position_lba == cd_position,
        "reads do not advance cdrom");

  arena_destroy(arena);
}

struct DecodeCapture {
  u32 count;
  bool saw_dma_ready;
  bool dma_ready;
  bool saw_display_enabled;
  bool display_enabled;
  bool saw_repeat;
  bool repeat;
  bool saw_select;
  bool select_pressed;
  bool saw_cross;
  bool cross_pressed;
  bool saw_directory;
  bool directory;
  bool saw_start;
  bool saw_trigger;
  bool saw_attack_exponential;
  bool saw_cd_error;
  bool saw_tx_enable;
};

static void capture_decode(void* ctx, Str name, Str value) {
  DecodeCapture* capture = (DecodeCapture*)ctx;
  capture->count++;
  if (name == "dma_ready") {
    capture->saw_dma_ready = true;
    capture->dma_ready = value == "1";
  } else if (name == "display_enabled") {
    capture->saw_display_enabled = true;
    capture->display_enabled = value == "1";
  } else if (name == "repeat") {
    capture->saw_repeat = true;
    capture->repeat = value == "1";
  } else if (name == "select") {
    capture->saw_select = true;
    capture->select_pressed = value == "1";
  } else if (name == "cross") {
    capture->saw_cross = true;
    capture->cross_pressed = value == "1";
  } else if (name == "directory") {
    capture->saw_directory = true;
    capture->directory = value == "1";
  } else if (name == "start") {
    capture->saw_start = true;
  } else if (name == "trigger") {
    capture->saw_trigger = true;
  } else if (name == "attack_exponential") {
    capture->saw_attack_exponential = value == "1";
  } else if (name == "cause") {
    capture->saw_cd_error = value == "error";
  } else if (name == "tx_enable") {
    capture->saw_tx_enable = value == "1";
  }
}

void test_debug_state_decode() {
  DecodeCapture gpu = {};
  check(debug_state_decode(DebugDecoder::GpuStatus, 0x4D802000, capture_decode,
                           &gpu),
        "gpu status decoded");
  check(gpu.count > 0 && gpu.saw_dma_ready && gpu.dma_ready, "gpu dma ready");
  check(gpu.saw_display_enabled && !gpu.display_enabled,
        "gpu display disabled");

  DecodeCapture timer = {};
  check(debug_state_decode(DebugDecoder::TimerMode, 0x0045, capture_decode,
                           &timer),
        "timer mode decoded");
  check(timer.saw_repeat && timer.repeat, "timer repeat bit");

  DecodeCapture pad = {};
  check(debug_state_decode(DebugDecoder::PadButtons, 0xFFFE, capture_decode,
                           &pad),
        "pad buttons decoded");
  check(pad.saw_select && pad.select_pressed, "select is pressed");
  check(pad.saw_cross && !pad.cross_pressed, "cross is released");

  DecodeCapture card = {};
  check(debug_state_decode(DebugDecoder::MemoryCardFlag, 0x08, capture_decode,
                           &card),
        "memory card flag decoded");
  check(card.saw_directory && card.directory, "memory card directory flag");

  DecodeCapture dma = {};
  check(debug_state_decode(DebugDecoder::DmaChcr, 0x11000000, capture_decode,
                           &dma),
        "dma chcr decoded");
  check(dma.saw_start && dma.saw_trigger, "dma start and trigger");

  DecodeCapture spu = {};
  check(
      debug_state_decode(DebugDecoder::SpuAdsr1, 0x8000, capture_decode, &spu),
      "spu adsr decoded");
  check(spu.saw_attack_exponential, "spu attack exponential");

  DecodeCapture cd = {};
  check(debug_state_decode(DebugDecoder::CdromCause, 5, capture_decode, &cd),
        "cdrom cause decoded");
  check(cd.saw_cd_error, "cdrom error cause");

  DecodeCapture sio = {};
  check(debug_state_decode(DebugDecoder::Sio0Ctrl, 1, capture_decode, &sio),
        "sio0 ctrl decoded");
  check(sio.saw_tx_enable, "sio0 tx enable");

  DecodeCapture sio_stat = {};
  check(debug_state_decode(DebugDecoder::Sio0Stat, 0x0203, capture_decode,
                           &sio_stat),
        "sio0 stat decoded");
  check(sio_stat.count > 0, "sio0 stat fields");

  DecodeCapture none = {};
  check(!debug_state_decode(DebugDecoder::None, 0, capture_decode, &none),
        "no decoder returns false");
}

void test_debug_state_exclusions() {
  u32 excluded = 0;
  bool saw_included_pointer = false;
  for (u32 i = 0; i < debug_state_struct_count(); i++) {
    DebugStructDesc const* desc = debug_state_struct_at(i);
    for (u32 field_index = 0; field_index < desc->field_count; field_index++) {
      DebugFieldDesc const* field = &desc->fields[field_index];
      if (field->kind == DebugFieldKind::Excluded) {
        check(field->exclusion && field->exclusion[0] != 0,
              "excluded field has a reason");
        check(field->category == DebugFieldCategory::Excluded,
              "excluded field category");
        excluded++;
      } else {
        check(field->exclusion == nullptr, "included field has no exclusion");
      }
      if (field->type == DebugValueType::Pointer ||
          field->type == DebugValueType::Function ||
          field->type == DebugValueType::File) {
        if (field->kind != DebugFieldKind::Excluded) {
          saw_included_pointer = true;
        }
      }
    }
  }
  check(excluded > 0, "exclusion manifest is not empty");
  check(!saw_included_pointer, "pointer and handle fields are excluded");
}

struct DiffCapture {
  u32 count;
  bool saw_gpu_status;
  bool saw_cpu_pc;
  bool saw_spu_pitch;
  bool saw_before_and_after;
};

static void capture_diff(void* ctx, DebugDiffView const& view) {
  DiffCapture* capture = (DiffCapture*)ctx;
  capture->count++;
  Str path{view.path, view.path_len};
  if (path == "gpu.status") {
    capture->saw_gpu_status = true;
  } else if (path == "cpu.pc") {
    capture->saw_cpu_pc = true;
  } else if (path == "spu.voice[3].pitch_reg") {
    capture->saw_spu_pitch = true;
  }
  if (view.before && view.after) {
    capture->saw_before_and_after = true;
  }
}

void test_debug_state_snapshots() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);
  u32 all = ((u32)1 << (u32)DebugSubsystem::Count) - 1u;

  machine->gpu.status = 0x11111111;
  machine->cpu.pc = 0x80010000;
  machine->spu.voice[3].pitch_reg = 0x1234;
  debug_state_invalidate(state);
  check(debug_state_snapshot_save(state, 0, all), "snapshot 0 saved");
  DebugSnapshot const* first = debug_state_snapshot_get(state, 0);
  check(first && first->schema_version == 1, "snapshot schema tag");
  check(first->build_tag == debug_state_build_tag(), "snapshot build tag");
  check(first->subsystem_mask == all, "snapshot mask");
  check(first->data_size == (u32)DebugSubsystem::Count * DEBUG_SUBSYSTEM_STRIDE,
        "snapshot data size");

  u32 const* snapshot_status =
      (u32 const*)(first->data +
                   (u32)DebugSubsystem::Gpu * DEBUG_SUBSYSTEM_STRIDE +
                   offsetof(Gpu, status));
  check(*snapshot_status == 0x11111111, "snapshot gpu status");
  u16 const* snapshot_pitch =
      (u16 const*)(first->data +
                   (u32)DebugSubsystem::Spu * DEBUG_SUBSYSTEM_STRIDE +
                   offsetof(Spu, voice) + 3 * sizeof(SpuVoice) +
                   offsetof(SpuVoice, pitch_reg));
  check(*snapshot_pitch == 0x1234, "snapshot spu voice");

  machine->gpu.status = 0x22222222;
  machine->cpu.pc = 0x80020000;
  debug_state_invalidate(state);
  check(debug_state_snapshot_save(state, 1, all), "snapshot 1 saved");
  DebugSnapshot const* second = debug_state_snapshot_get(state, 1);
  check(second != nullptr, "snapshot 1 present");

  DiffCapture diff = {};
  check(debug_state_diff(first, second, capture_diff, &diff), "snapshot diff");
  check(diff.saw_gpu_status && diff.saw_cpu_pc, "snapshot diff changed fields");
  check(!diff.saw_spu_pitch, "snapshot diff omits unchanged field");
  check(diff.saw_before_and_after, "snapshot diff carries values");

  DebugSnapshot fake = *second;
  fake.build_tag ^= 1u;
  check(!debug_state_diff(first, &fake, capture_diff, &diff),
        "mismatched tags rejected");
  check(!debug_state_snapshot_save(state, DEBUG_SNAPSHOT_SLOTS, all),
        "snapshot store is bounded");
  check(debug_state_snapshot_get(state, DEBUG_SNAPSHOT_SLOTS) == nullptr,
        "out-of-range snapshot is absent");

  arena_destroy(arena);
}

void test_debug_state_integration() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  machine->device_cycles = 11;
  machine->bus.bios_cycles = 33;
  machine->cache.block_count = 9;
  machine->cpu.pc = 0x00100000;
  machine->gpu.status = 0x12345678;
  machine->timers.channel[0].counter = 0x1111;
  machine->dma.channel[0].madr = 0x1F800000;
  machine->interrupts.mask = 0x00000003;
  machine->spu.voice[0].pitch_reg = 0x2222;
  machine->cdrom.position_lba = 0x3333;
  machine->mdec.output_bytes = 0x4444;
  machine->sio0.port[0].pad.state.buttons = 0xFFFE;
  machine->cdrom.disc.track_count = 1;
  machine->cpu.gte.flag = 0x5555;
  debug_state_invalidate(state);

  DebugFieldView view = {};
  struct Check {
    Str path;
    u64 expected;
    u32 size;
  } checks[] = {
      {"machine.device_cycles", 11, 4},
      {"bus.bios_cycles", 33, 1},
      {"cache.block_count", 9, 4},
      {"cpu.pc", 0x00100000, 4},
      {"gpu.status", 0x12345678, 4},
      {"timers.channel[0].counter", 0x1111, 2},
      {"dma.channel[0].madr", 0x1F800000, 4},
      {"interrupts.mask", 0x00000003, 4},
      {"spu.voice[0].pitch_reg", 0x2222, 2},
      {"cdrom.position_lba", 0x3333, 4},
      {"mdec.output_bytes", 0x4444, 8},
      {"sio0.port[0].pad.state.buttons", 0xFFFE, 2},
      {"disc.track_count", 1, 8},
      {"gte.flag", 0x5555, 4},
  };
  for (Check const& check_item : checks) {
    check(debug_state_get(state, check_item.path, &view),
          "integration field path");
    check(view.data != nullptr && view.size == check_item.size,
          "integration field size");
    u64 value = 0;
    std::memcpy(&value, view.data, view.size);
    check(value == check_item.expected, "integration field value");
  }

  bus_write32(&machine->bus, 0x00100000, 0);
  machine->cpu.pc = 0x00100000;
  machine->cpu.next_pc = 0x00100004;
  machine->cpu.current_pc = 0x00100000;
  machine->cpu.delay_next = false;
  machine->cpu.in_delay_slot = false;
  machine->cpu.pending_load.valid = false;
  machine->cpu.exception_taken = false;
  machine_step(machine);
  debug_state_invalidate(state);

  check(debug_state_get(state, "cpu.pc", &view), "stepped cpu pc path");
  check(view.data && *(u32 const*)view.data == 0x00100004,
        "stepped cpu pc value");
  check(debug_state_get(state, "cpu.cycles_total", &view),
        "stepped cycle path");
  check(view.data && *(u64 const*)view.data > 0, "stepped cycle value");
  check(debug_state_get(state, "spu.voice[0].pitch_reg", &view),
        "stepped spu path");
  check(view.data && *(u16 const*)view.data == 0x2222, "stepped spu value");

  arena_destroy(arena);
}

void test_debug_state_passive() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  machine->spu.fifo_count = 3;
  machine->spu.fifo[0] = 0x1111;
  machine->spu.transfer_address = 0x1234;
  machine->cdrom.data_pos = 7;
  machine->cdrom.pending_count = 2;
  machine->cdrom.sector_timer = 12345;
  machine->cdrom.cause = 5;
  debug_state_invalidate(state);

  DebugFieldView view = {};
  check(debug_state_get(state, "spu.fifo_count", &view), "spu fifo count path");
  check(view.data && *(u32 const*)view.data == 3, "spu fifo count value");
  check(debug_state_get(state, "spu.fifo[0]", &view), "spu fifo value path");
  check(view.data && *(u16 const*)view.data == 0x1111, "spu fifo value");
  check(debug_state_get(state, "cdrom.data_pos", &view), "cdrom data pos path");
  check(view.data && *(u16 const*)view.data == 7, "cdrom data pos value");
  check(debug_state_get(state, "cdrom.cause", &view), "cdrom cause path");
  check(view.data && *view.data == 5, "cdrom cause value");

  check(machine->spu.fifo_count == 3, "spu fifo count unchanged");
  check(machine->spu.fifo[0] == 0x1111, "spu fifo unchanged");
  check(machine->spu.transfer_address == 0x1234, "spu transfer unchanged");
  check(machine->cdrom.data_pos == 7, "cdrom data pos unchanged");
  check(machine->cdrom.pending_count == 2, "cdrom pending unchanged");
  check(machine->cdrom.sector_timer == 12345, "cdrom timer unchanged");
  check(machine->cdrom.cause == 5, "cdrom cause unchanged");

  arena_destroy(arena);
}

struct DebugFieldCounter {
  u32 count;
  u32 excluded;
  u32 children;
};

static void count_debug_field(void* ctx, DebugFieldView const& view) {
  DebugFieldCounter* counter = (DebugFieldCounter*)ctx;
  counter->count++;
  if (view.kind == DebugFieldKind::Excluded) {
    counter->excluded++;
  }
  if (view.kind == DebugFieldKind::Child) {
    counter->children++;
  }
}

void test_debug_state() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  machine->gpu.status = 0x14802000;
  machine->spu.voice[3].pitch_reg = 0x1234;
  machine->timers.channel[0].mode = 0x0045;
  machine->cpu.pc = 0x80010000;

  check(debug_state_schema_version() == 1, "debug schema version");
  check(debug_state_build_tag() != 0, "debug build tag");
  check(debug_state_region_count() == DEBUG_STATE_REGION_COUNT,
        "debug region count");
  check(debug_state_struct_count() > DEBUG_STATE_REGION_COUNT,
        "debug struct count");

  DebugFieldView view = {};
  check(debug_state_get(state, "gpu.status", &view), "gpu status path");
  check(view.kind == DebugFieldKind::Scalar, "gpu status kind");
  check(view.type == DebugValueType::U32, "gpu status type");
  check(view.offset == offsetof(Gpu, status), "gpu status offset");
  check(view.data && *(u32 const*)view.data == 0x14802000, "gpu status value");

  check(debug_state_get(state, "spu.voice[3].pitch_reg", &view),
        "spu voice path");
  check(view.offset == offsetof(Spu, voice) + 3 * sizeof(SpuVoice) +
                           offsetof(SpuVoice, pitch_reg),
        "spu voice offset");
  check(view.data && *(u16 const*)view.data == 0x1234, "spu voice value");

  check(debug_state_get(state, "timers.channel[0].mode", &view),
        "timer mode path");
  check(view.data && *(u16 const*)view.data == 0x0045, "timer mode value");

  check(debug_state_get(state, "machine.cpu.pc", &view), "machine cpu pc path");
  check(view.subsystem == DebugSubsystem::Cpu, "machine cpu pc subsystem");
  check(view.data && *(u32 const*)view.data == 0x80010000,
        "machine cpu pc value");

  check(debug_state_get(state, "gte.sxy[1][1]", &view), "gte rank two path");
  check(view.offset == offsetof(Gte, sxy) + 3 * sizeof(s16),
        "gte rank two offset");

  check(!debug_state_get(state, "gpu.nope", &view), "invalid field rejected");
  check(!debug_state_get(state, "spu.voice[24]", &view),
        "invalid index rejected");
  check(!debug_state_get(state, "nope.gpu", &view),
        "invalid subsystem rejected");

  check(debug_state_get(state, "gpu.vram", &view), "excluded field path");
  check(view.kind == DebugFieldKind::Excluded && view.data == nullptr,
        "excluded field has no data");
  check(view.exclusion && std::strcmp(view.exclusion, "host pointer") == 0,
        "excluded field reason");

  DebugFieldCounter gpu_fields = {};
  debug_state_list(state, "gpu", 1, DebugFieldCategory::Count, 0,
                   count_debug_field, &gpu_fields);
  check(gpu_fields.count > 10, "gpu fields listed");
  check(gpu_fields.excluded > 0, "gpu exclusions listed");

  DebugFieldCounter guest_cpu = {};
  debug_state_list(state, "cpu", 1, DebugFieldCategory::Guest, 0,
                   count_debug_field, &guest_cpu);
  DebugFieldCounter all_cpu = {};
  debug_state_list(state, "cpu", 1, DebugFieldCategory::Count, 0,
                   count_debug_field, &all_cpu);
  check(guest_cpu.count > 0, "guest cpu fields listed");
  check(all_cpu.count > guest_cpu.count, "guest filter omits cpu internals");

  DebugFieldCounter voices = {};
  debug_state_list(state, "spu.voice", 2, DebugFieldCategory::Count, 2,
                   count_debug_field, &voices);
  check(voices.count > 2, "voice array expands within the limit");

  DebugRegionInfo const* region = nullptr;
  u32 region_offset = 0;
  check(debug_state_region_lookup(0xE0030000u + offsetof(Gpu, status), &region,
                                  &region_offset),
        "state region lookup");
  check(region && region->subsystem == DebugSubsystem::Gpu &&
            region_offset == offsetof(Gpu, status),
        "state region identifies gpu status");

  u32 status = 0;
  check(debug_state_read_address(state, 0xE0030000u + offsetof(Gpu, status), 4,
                                 &status),
        "state read by address");
  check(status == 0x14802000, "state read by address value");

  machine->gpu.vram[0] = 0xBEEF;
  u16 pixel = 0;
  check(debug_state_read_address(state, 0xF0000000u, 2, &pixel), "vram read");
  check(pixel == 0xBEEF, "vram read value");

  machine->gpu.status = 0x11111111;
  debug_state_invalidate_subsystem(state, DebugSubsystem::Gpu);
  check(debug_state_get(state, "gpu.status", &view),
        "gpu status after invalidate");
  check(view.data && *(u32 const*)view.data == 0x11111111,
        "gpu status refreshed");

  arena_destroy(arena);
}
