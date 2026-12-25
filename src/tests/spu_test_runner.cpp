// SPU audio harness. Boots the BIOS, sideloads a PS-EXE, and captures the
// frames the SPU delivers instead of sending them to an audio device, so the
// tests need no host audio hardware and stay deterministic.

#include "base.h"
#include "jit_mode.h"
#include "machine.h"
#include "parse.h"
#include "runner.h"
#include "sideload.h"
#include "spu.h"
#include "str_format.h"
#include "test_harness.h"
#include "tty.h"

#include <cmath>
#include <cstdio>
#include <print>
#include <string_view>

namespace {

constexpr iz CAPTURE_SECONDS = 20;
constexpr iz CAPTURE_FRAMES = 44100 * CAPTURE_SECONDS;
constexpr iz CAPTURE_SAMPLES = CAPTURE_FRAMES * 2;

// A capture must be audible but must not be a wall of full-scale samples.
constexpr f64 MIN_RMS = 100.0;
constexpr f64 MAX_CLIPPED_RATIO = 0.01;
constexpr s32 CLIP_SAMPLE_THRESHOLD = 32767;
// The alternating stereo check requires one channel to dominate the other.
constexpr f64 PAN_DOMINANCE_RATIO = 2.0;

// WAV parameters: 44.1 kHz signed 16-bit stereo.
constexpr u32 WAV_SAMPLE_RATE = 44100;
constexpr u16 WAV_CHANNEL_COUNT = 2;
constexpr u16 WAV_BITS_PER_SAMPLE = 16;
constexpr u16 WAV_BLOCK_ALIGN = WAV_CHANNEL_COUNT * (WAV_BITS_PER_SAMPLE / 8);
constexpr u32 WAV_FORMAT_PCM = 1;
constexpr u32 WAV_RIFF_HEADER_BYTES = 36;

struct Capture {
  s16* samples;
  iz len{}; // interleaved left/right sample count
  iz capacity;
  bool overflow{};
};

void capture_push(void* ctx, s16 const* frames, u32 frame_count) {
  Capture* capture = (Capture*)ctx;
  iz count = (iz)frame_count * 2;
  if (capture->len + count > capture->capacity) {
    capture->overflow = true;
    count = capture->capacity - capture->len;
    if (count < 0) {
      count = 0;
    }
  }
  mem_copy(capture->samples + capture->len, frames, count * (iz)sizeof(s16));
  capture->len += count;
}

struct AudioStats {
  iz frames;
  f64 rms;
  s32 peak;
  iz clipped;
};
AudioStats capture_stats(Capture const* capture) {
  AudioStats stats{};
  stats.frames = capture->len / 2;
  s64 sum = 0;
  for (iz i = 0; i < capture->len; i++) {
    s32 sample = capture->samples[i];
    sum += (s64)sample * (s64)sample;
    s32 magnitude = sample < 0 ? -sample : sample;
    if (magnitude > stats.peak) {
      stats.peak = magnitude;
    }
    if (magnitude >= CLIP_SAMPLE_THRESHOLD) {
      stats.clipped++;
    }
  }
  stats.rms = capture->len > 0 ? std::sqrt((f64)sum / (f64)capture->len) : 0.0;
  return stats;
}

// Checks the alternating hard-panned output of spu/stereo: the first quarter of
// a four-second capture is left-panned and the third quarter is right-panned.
bool capture_is_alternating_stereo(Capture const* capture) {
  iz frames = capture->len / 2;
  iz quarter = frames / 4;
  if (quarter <= 0) {
    return false;
  }
  f64 left[2] = {};
  f64 right[2] = {};
  for (iz q = 0; q < 2; q++) {
    iz begin = (q == 0 ? 0 : 2) * quarter;
    for (iz i = begin; i < begin + quarter; i++) {
      s32 l = capture->samples[i * 2];
      s32 r = capture->samples[i * 2 + 1];
      left[q] += (f64)(l < 0 ? -l : l);
      right[q] += (f64)(r < 0 ? -r : r);
    }
  }
  return left[0] > right[0] * PAN_DOMINANCE_RATIO &&
         right[1] > left[1] * PAN_DOMINANCE_RATIO;
}

enum class AudioCheck : u8 {
  None,
  AlternatingStereo,
};

struct AudioTest {
  Str name;
  Str exe_path;
  u32 frames{};
  AudioCheck check{};
};

constexpr iz MANIFEST_ENTRIES = 32;

struct AudioManifest {
  AudioTest entries[MANIFEST_ENTRIES];
  iz count;
};

bool audio_manifest_load(AudioManifest* manifest, Str data) {
  manifest->count = 0;
  Str rest = data;
  while (true) {
    Str fields[8];
    iz count = runner_manifest_fields(&rest, fields, (iz)countof(fields));
    if (count == 0) {
      break;
    }
    if (count < 3 || count > 4 || manifest->count >= MANIFEST_ENTRIES) {
      return false;
    }

    AudioTest entry{
        .name = fields[0],
        .exe_path = fields[1],
    };
    if (!parse_u32(fields[2], &entry.frames)) {
      return false;
    }
    if (count == 4) {
      if (fields[3] == "stereo") {
        entry.check = AudioCheck::AlternatingStereo;
      } else if (fields[3].len != 0) {
        return false;
      }
    }
    if (!entry.name.len || !entry.exe_path.len || entry.frames == 0) {
      return false;
    }
    manifest->entries[manifest->count++] = entry;
  }
  return true;
}

void write_u32_le(std::FILE* file, u32 value) {
  u8 bytes[4] = {(u8)(value & 0xFFu), (u8)((value >> 8) & 0xFFu),
                 (u8)((value >> 16) & 0xFFu), (u8)((value >> 24) & 0xFFu)};
  std::fwrite(bytes, 1, sizeof(bytes), file);
}

void write_u16_le(std::FILE* file, u16 value) {
  u8 bytes[2] = {(u8)(value & 0xFFu), (u8)((value >> 8) & 0xFFu)};
  std::fwrite(bytes, 1, sizeof(bytes), file);
}

// 44.1 kHz signed 16-bit stereo, so a dump can be compared or listened to.
bool dump_wav(Arena* arena, Str dir, Str name, Capture const* capture) {
  ScratchGuard scratch{arena};
  Str path = str_concat(arena, str_concat(arena, dir, "/"), name);
  path = str_concat(arena, path, ".wav");
  char* cpath = str_to_cstr(arena, path);

  std::FILE* file = std::fopen(cpath, "wb");
  if (!file) {
    return false;
  }
  DEFER({ std::fclose(file); });
  u32 data_bytes = (u32)(capture->len * (iz)sizeof(s16));
  std::fwrite("RIFF", 1, 4, file);
  write_u32_le(file, WAV_RIFF_HEADER_BYTES + data_bytes);
  std::fwrite("WAVE", 1, 4, file);
  std::fwrite("fmt ", 1, 4, file);
  write_u32_le(file, 16);
  write_u16_le(file, WAV_FORMAT_PCM);
  write_u16_le(file, WAV_CHANNEL_COUNT);
  write_u32_le(file, WAV_SAMPLE_RATE);
  write_u32_le(file, WAV_SAMPLE_RATE * WAV_BLOCK_ALIGN);
  write_u16_le(file, WAV_BLOCK_ALIGN);
  write_u16_le(file, WAV_BITS_PER_SAMPLE);
  std::fwrite("data", 1, 4, file);
  write_u32_le(file, data_bytes);
  if (capture->len > 0) {
    std::fwrite(capture->samples, sizeof(s16), (uz)capture->len, file);
  }
  return true;
}

void usage(char const* program) {
  std::println(
      "Usage: {} --bios <path> [--manifest <path>] [--budget <cycles>] "
      "[--dump-wav <dir>] [--jit off|on|auto] [test...]",
      program);
  std::println("  --bios PATH       BIOS image used to boot the test PS-EXEs");
  std::println("  --manifest PATH   audio manifest (default "
               "roms/tests/spu_audio_tests.txt)");
  std::println(
      "  --budget N        emulated-cycle budget per test (default {})",
      SIDELOAD_BOOT_BUDGET);
  std::println(
      "  --dump-wav DIR    write each capture as a 44.1 kHz stereo WAV");
  std::println(
      "  --host-clock      drive the SPU from a synthetic 44.1 kHz consumer");
}

struct Options {
  char const* bios = nullptr;
  char const* manifest = "roms/tests/spu_audio_tests.txt";
  char const* dump_dir = nullptr;
  u32 budget = SIDELOAD_BOOT_BUDGET;
  bool host_clock = false;
  JitMode jit = JitMode::Off;
  NameList names;
};

// Wall-clock cost of a run, split so the boot cost does not hide the
// emulation rate of the captured audio.
struct TestTiming {
  f64 emulated_seconds;
  f64 boot_seconds;
  f64 capture_seconds;
};

using Clock = u64;

f64 seconds_since(Clock start) {
  return (f64)(os_time_ns() - start) / 1'000'000'000.0;
}

bool run_test(TestHarness* harness, Capture* capture, AudioTest const* entry,
              Str manifest_base, char const* dump_dir, TestTiming* timing,
              bool host_clock) {
  Machine* machine = harness->machine;

  std::print("[{}] ", entry->name);

  Str exe_path = str_join(harness->arena, manifest_base, entry->exe_path);
  if (!file_exists(exe_path)) {
    std::println("MISSING exe: {}", exe_path);
    return false;
  }

  capture->len = 0;
  capture->overflow = false;
  tty_reset(&harness->tty);
  machine_reset(machine);
  machine_set_spu_clock(machine, SpuClock::Cycle);

  Clock boot_start = os_time_ns();
  if (!harness_boot_bios(harness)) {
    std::println("FAIL (BIOS did not reach hook)");
    return false;
  }

  Str exe_data;
  if (!file_read(harness->arena, exe_path, &exe_data)) {
    std::println("FAIL (could not read EXE)");
    return false;
  }
  SlopExe exe;
  if (!slop_exe_load(machine, exe_data, &exe)) {
    std::println("FAIL (invalid PS-EXE)");
    return false;
  }

  // The BIOS boot already produces frames; start the capture at the handoff
  // so only the sideloaded program's audio is measured.
  capture->len = 0;
  timing->boot_seconds = seconds_since(boot_start);

  // Capture a fixed amount of audio instead of waiting for a TTY marker:
  // these demos loop forever and report nothing through the BIOS console.
  if (host_clock) {
    machine_set_spu_clock(machine, SpuClock::Host);
  }

  Clock capture_start = os_time_ns();
  iz target = (iz)entry->frames * 2;
  u64 start = machine->cpu.cycles_total;
  u32 delivered = 0;
  while (machine->cpu.cycles_total - start < harness->cycle_budget) {
    u64 remaining = harness->cycle_budget - (machine->cpu.cycles_total - start);
    machine_run(machine, remaining < 4096 ? remaining : 4096, false);
    if (host_clock) {
      // The synthetic device consumes one frame per 768 emulated cycles,
      // so production follows time rather than the field cadence.
      u32 consumed =
          (u32)((machine->cpu.cycles_total - start) / SPU_SAMPLE_CYCLES);
      if (consumed > delivered) {
        machine_audio_sync(machine, consumed - delivered);
        delivered = consumed;
      }
    }
    if (capture->len >= target) {
      break;
    }
    if (machine_watch_contains(machine, machine->cpu.pc)) {
      machine_ack_watch(machine);
    }
  }
  spu_flush(&machine->spu);
  timing->capture_seconds = seconds_since(capture_start);
  timing->emulated_seconds = (f64)entry->frames / 44100.0;

  AudioStats stats = capture_stats(capture);
  bool ok = true;
  if (stats.frames < (iz)entry->frames) {
    std::println("FAIL (captured {} of {} frames)", stats.frames,
                 (iz)entry->frames);
    ok = false;
  } else if (stats.rms < MIN_RMS) {
    std::println("FAIL (silent capture, rms {:.1f})", stats.rms);
    ok = false;
  } else if ((f64)stats.clipped > (f64)capture->len * MAX_CLIPPED_RATIO) {
    std::println("FAIL ({} clipped samples of {})", stats.clipped,
                 capture->len);
    ok = false;
  }
  if (ok && entry->check == AudioCheck::AlternatingStereo &&
      !capture_is_alternating_stereo(capture)) {
    std::println("FAIL (left/right panning does not alternate)");
    ok = false;
  }

  if (dump_dir) {
    if (!dump_wav(harness->arena, str_from_cstr(dump_dir), entry->name,
                  capture)) {
      std::println("FAIL (could not write WAV)");
      ok = false;
    }
  }

  if (ok) {
    f64 rate = timing->capture_seconds > 0.0
                   ? timing->emulated_seconds / timing->capture_seconds
                   : 0.0;
    std::println(
        "PASS (frames={} rms={:.1f} peak={} clipped={} emulated={:.3f}s "
        "boot={:.2f}s capture={:.2f}s rate={:.2f}x clock={})",
        stats.frames, stats.rms, stats.peak, stats.clipped,
        timing->emulated_seconds, timing->boot_seconds, timing->capture_seconds,
        rate, host_clock ? "host" : "cycle");
  }
  if (!ok && harness->tty.len > 0) {
    std::println(stderr, "  tty: {}", tty_str(&harness->tty));
  }
  return ok;
}

} // namespace

int main(int argc, char** argv) {
  Options options;

  for (int i = 1; i < argc; i++) {
    std::string_view arg = argv[i];
    if (arg == "--bios") {
      if (i + 1 >= argc) {
        std::println(stderr, "--bios requires a path");
        return 1;
      }
      options.bios = argv[++i];
    } else if (arg == "--manifest") {
      if (i + 1 >= argc) {
        std::println(stderr, "--manifest requires a path");
        return 1;
      }
      options.manifest = argv[++i];
    } else if (arg == "--budget") {
      if (i + 1 >= argc) {
        std::println(stderr,
                     "invalid --budget value, expected a non-negative integer");
        return 1;
      }
      if (!runner_parse_budget(str_from_cstr(argv[++i]), &options.budget)) {
        return 1;
      }
    } else if (arg == "--dump-wav") {
      if (i + 1 >= argc) {
        std::println(stderr, "--dump-wav requires a directory");
        return 1;
      }
      options.dump_dir = argv[++i];
    } else if (arg == "--host-clock") {
      options.host_clock = true;
    } else if (arg == "--jit") {
      if (i + 1 >= argc) {
        std::println(stderr, "--jit requires a mode (off, on, or auto)");
        return 1;
      }
      if (!runner_parse_jit_mode(str_from_cstr(argv[++i]), &options.jit)) {
        return 1;
      }
    } else if (arg == "--help" || arg == "-h") {
      usage(argv[0]);
      return 0;
    } else if (arg.starts_with("--")) {
      std::println(stderr, "unknown option: {}", arg);
      return 1;
    } else if (!runner_name_add(&options.names, str_from_cstr(argv[i]))) {
      std::println(stderr, "too many test names");
      return 1;
    }
  }

  if (!options.bios) {
    std::println(stderr, "missing --bios");
    usage(argv[0]);
    return 1;
  }

  Arena* persistent = arena_create(64 << 20);
  DEFER({ arena_destroy(persistent); });

  Str bios_data;
  if (!file_read(persistent, str_from_cstr(options.bios), &bios_data)) {
    std::println(stderr, "could not read BIOS: {}", options.bios);
    return 1;
  }
  if (bios_data.len != (iz)BUS_BIOS_SIZE) {
    std::println(stderr, "invalid BIOS size: expected {}, got {}",
                 (iz)BUS_BIOS_SIZE, bios_data.len);
    return 1;
  }

  Capture capture{
      .samples = push_array(persistent, s16, CAPTURE_SAMPLES),
      .capacity = CAPTURE_SAMPLES,
  };

  SpuAudioSink sink{
      .push = capture_push,
      .ctx = &capture,
  };

  MachineConfig config{
      .bios = (u8 const*)bios_data.data,
      .bios_len = bios_data.len,
      .audio_sink = &sink,
  };
  Machine* machine = machine_create(persistent, config);

  if (!runner_enable_jit(machine, options.jit)) {
    return 1;
  }

  Str manifest_data;
  if (!file_read(persistent, str_from_cstr(options.manifest), &manifest_data)) {
    std::println(stderr, "could not read manifest: {}", options.manifest);
    return 1;
  }
  AudioManifest manifest{};
  if (!audio_manifest_load(&manifest, manifest_data)) {
    std::println(stderr, "invalid manifest: {}", options.manifest);
    return 1;
  }
  Str manifest_base = path_dir(str_from_cstr(options.manifest));

  TestHarness harness{
      .arena = persistent,
      .machine = machine,
      .cycle_budget = options.budget,
  };

  iz ran = 0;
  iz passed = 0;
  iz failed = 0;
  f64 emulated_total = 0.0;
  f64 capture_total = 0.0;

  for (iz i = 0; i < manifest.count; i++) {
    AudioTest* entry = &manifest.entries[i];
    if (!runner_name_selected(entry->name, &options.names)) {
      continue;
    }
    ran++;
    TestTiming timing{};
    if (run_test(&harness, &capture, entry, manifest_base, options.dump_dir,
                 &timing, options.host_clock)) {
      passed++;
      emulated_total += timing.emulated_seconds;
      capture_total += timing.capture_seconds;
    } else {
      failed++;
    }
  }

  runner_print_summary(ran, passed, failed);
  if (capture_total > 0.0) {
    std::println("throughput: {:.3f} s emulated in {:.3f} s of capture, "
                 "{:.2f}x real time",
                 emulated_total, capture_total, emulated_total / capture_total);
  }
  if (ran == 0) {
    return 1;
  }
  return failed == 0 ? 0 : 1;
}
