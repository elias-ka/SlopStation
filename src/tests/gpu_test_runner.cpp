#include "gpu.h"
#include "jit_mode.h"
#include "machine.h"
#include "parse.h"
#include "runner.h"
#include "sideload.h"
#include "str_format.h"
#include "test_harness.h"

// Reference images are decoded at most once per test; stb's allocator is kept
// out of the emulator core.
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#include "stb_image_write.h"

#include <cstdio>
#include <print>
#include <string_view>

inline constexpr u32 GPU_HARNESS_DEFAULT_BUDGET = 8'000'000;
inline constexpr iz GPU_MANIFEST_ENTRIES = 64;

struct GpuTestEntry {
  Str name;
  Str exe_path;
  Str reference_path;
  bool coverage;
};

struct GpuManifest {
  GpuTestEntry entries[GPU_MANIFEST_ENTRIES];
  iz count;
};

struct Options {
  CommonOptions common{
      .manifest = "roms/tests/gpu_tests.txt",
      .budget = GPU_HARNESS_DEFAULT_BUDGET,
  };
  bool region_set = false;
  u32 region_x = 0;
  u32 region_y = 0;
  u32 region_w = 0;
  u32 region_h = 0;
  Str dump_dir;
  JitMode jit = JitMode::Off;
};

struct CompareResult {
  bool ok;
  iz diff_count;
  iz tolerated;
  u32 first_x;
  u32 first_y;
};

// Coverage is a silhouette metric. A small budget absorbs isolated dark-end
// quantization and texture-border flips that a display-transformed reference
// cannot resolve.
inline constexpr u32 COVERAGE_NOISE_PERCENT = 1; // 0.1%
inline constexpr u32 COVERAGE_PERCENT_DENOMINATOR = 1000;

static void usage(char const* program) {
  std::println(
      "Usage: {} [--manifest <path>] [--budget <cycles>] [--region x,y,w,h] "
      "[--dump <dir>] [--jit off|on|auto] [test...]",
      program);
}

static bool gpu_manifest_load(GpuManifest* manifest, Str data) {
  return runner_manifest_load(
      data, manifest->entries, &manifest->count,
      [](Str const* fields, iz count, GpuTestEntry* entry) {
        if (count < 3 || count > 4) {
          return false;
        }
        *entry = {
            .name = fields[0],
            .exe_path = fields[1],
            .reference_path = fields[2],
            .coverage = false,
        };
        if (count == 4) {
          if (fields[3] == "coverage") {
            entry->coverage = true;
          } else if (fields[3] != "exact") {
            return false;
          }
        }
        return entry->name.len && entry->exe_path.len &&
               entry->reference_path.len;
      });
}

static bool parse_region(char const* text, Options* options) {
  Str rest = str_from_cstr(text);
  u32 values[4] = {};
  for (u32 i = 0; i < 4; i++) {
    Cut cut = str_cut(rest, ',');
    if ((i < 3 && !cut.ok) || (i == 3 && cut.ok)) {
      return false;
    }
    if (!parse_u32(cut.head, &values[i])) {
      return false;
    }
    rest = cut.tail;
  }
  options->region_set = true;
  options->region_x = values[0];
  options->region_y = values[1];
  options->region_w = values[2];
  options->region_h = values[3];
  return true;
}

static RunnerArgExtra gpu_extra_arg(int argc, char** argv, int* index,
                                    void* ctx) {
  Options* options = (Options*)ctx;
  std::string_view arg = argv[*index];
  if (arg == "--region") {
    if (*index + 1 >= argc || !parse_region(argv[++(*index)], options)) {
      std::println(stderr, "invalid --region, expected x,y,w,h");
      return RunnerArgExtra::Error;
    }
    return RunnerArgExtra::Handled;
  }
  if (arg == "--dump") {
    if (*index + 1 >= argc) {
      std::println(stderr, "--dump requires a directory");
      return RunnerArgExtra::Error;
    }
    options->dump_dir = str_from_cstr(argv[++(*index)]);
    return RunnerArgExtra::Handled;
  }
  return RunnerArgExtra::Unhandled;
}

// The reference PNGs are 15-bit colors expanded to 8-bit channels. Reducing a
// channel with >>3 recovers the framebuffer value, regardless of whether the
// generator used <<3 or (<<3)|(>>2) for the expansion.
static void derive_image(Gpu const* gpu, u32 width, u32 height, u8* rgba) {
  GpuDisplayArea area = gpu_display_area(gpu);
  area.enabled = true;

  for (u32 y = 0; y < height; y++) {
    for (u32 x = 0; x < width; x++) {
      u32 pixel = gpu_display_pixel(gpu, area, x, y);
      u8* p = rgba + ((iz)y * (iz)width + x) * 4;
      p[0] = (u8)(pixel >> 16);
      p[1] = (u8)(pixel >> 8);
      p[2] = (u8)pixel;
      p[3] = 255;
    }
  }
}

static void derive_vram_image(Gpu const* gpu, u8* rgba) {
  derive_image(gpu, GPU_VRAM_WIDTH, GPU_VRAM_HEIGHT, rgba);
}

// Coverage treats any non-zero pixel as drawn. The very dark end of a gradient
// can still flip under the reference's display transform, so coverage is a
// silhouette check, not a dither-pattern check.
static inline bool pixel_drawn(u8 const* p) {
  return (p[0] | p[1] | p[2]) != 0;
}

static bool coverage_pixel(u8 const* image, u32 width, u32 height, s32 x,
                           s32 y) {
  if (x < 0 || y < 0 || x >= (s32)width || y >= (s32)height) {
    return false;
  }
  return pixel_drawn(image + ((iz)y * (iz)width + x) * 4);
}

static bool coverage_boundary(u8 const* image, u32 width, u32 height, s32 x,
                              s32 y, bool drawn) {
  bool left = coverage_pixel(image, width, height, x - 1, y);
  bool right = coverage_pixel(image, width, height, x + 1, y);
  bool up = coverage_pixel(image, width, height, x, y - 1);
  bool down = coverage_pixel(image, width, height, x, y + 1);
  if (drawn) {
    return !(left && right && up && down);
  }
  return left || right || up || down;
}

static bool exact_pixel_equal(u8 const* a, u8 const* b) {
  return (a[0] >> 3) == (b[0] >> 3) && (a[1] >> 3) == (b[1] >> 3) &&
         (a[2] >> 3) == (b[2] >> 3);
}

static CompareResult compare_images(u8 const* derived, u32 width, u32 height,
                                    u8 const* reference, u32 x, u32 y, u32 w,
                                    u32 h, bool coverage) {
  CompareResult result{
      .ok = true,
      .diff_count = 0,
      .tolerated = 0,
      .first_x = 0,
      .first_y = 0,
  };
  for (u32 row = 0; row < h; row++) {
    for (u32 col = 0; col < w; col++) {
      u32 px = x + col;
      u32 py = y + row;
      iz offset = ((iz)py * (iz)width + px) * 4;
      u8 const* a = derived + offset;
      u8 const* b = reference + offset;
      bool same;
      if (coverage) {
        bool drawn_a = pixel_drawn(a);
        bool drawn_b = pixel_drawn(b);
        same = drawn_a == drawn_b;
        if (!same) {
          bool edge_a = coverage_boundary(derived, width, height, (s32)px,
                                          (s32)py, drawn_a);
          bool edge_b = coverage_boundary(reference, width, height, (s32)px,
                                          (s32)py, drawn_b);
          if (edge_a && edge_b) {
            same = true;
            result.tolerated++;
          }
        }
      } else {
        same = exact_pixel_equal(a, b);
      }
      if (!same) {
        if (result.ok) {
          result.first_x = px;
          result.first_y = py;
        }
        result.ok = false;
        result.diff_count++;
      }
    }
  }

  if (coverage) {
    iz budget = (iz)(((s64)w * (s64)h * (s64)COVERAGE_NOISE_PERCENT) /
                     (s64)COVERAGE_PERCENT_DENOMINATOR);
    result.ok = result.diff_count <= budget;
  }
  return result;
}

static void dump_image(Arena* arena, Str dir, Str name, u8 const* rgba,
                       u32 width, u32 height) {
  Str file = str_concat(arena, name, str_from_cstr(".png"));
  Str path = str_join(arena, dir, file);
  char* cpath = str_to_cstr(arena, path);
  if (!stbi_write_png(cpath, (int)width, (int)height, 4, rgba,
                      (int)(width * 4))) {
    std::println(stderr, "could not write dump: {}", std::string_view(cpath));
  }
}

// Runs one manifest entry end to end, prints its result line, and reports
// whether it passed.
static bool run_entry(Options const& options, Str base,
                      GpuTestEntry const& entry, Machine* machine,
                      Arena* scratch) {
  Arena* persistent = machine->persistent;

  std::print("[{}] ", entry.name);

  arena_clear(scratch);

  Str exe_path = str_join(persistent, base, entry.exe_path);
  Str ref_path = str_join(persistent, base, entry.reference_path);

  if (!file_exists(exe_path)) {
    std::println("FAIL (missing exe: {})", exe_path);
    return false;
  }
  if (!file_exists(ref_path)) {
    std::println("FAIL (missing reference: {})", ref_path);
    return false;
  }

  Str data;
  if (!file_read(persistent, exe_path, &data)) {
    std::println("FAIL (read error)");
    return false;
  }

  machine_reset(machine);
  SlopExe exe{};
  if (!slop_exe_load(machine, data, &exe)) {
    std::println("FAIL (load error)");
    return false;
  }

  runner_run_machine_budget(machine, options.common.budget);

  int ref_width = 0;
  int ref_height = 0;
  int channels = 0;
  u8* reference = stbi_load(str_to_cstr(persistent, ref_path), &ref_width,
                            &ref_height, &channels, 4);
  if (!reference) {
    std::println("FAIL (reference image decode error)");
    return false;
  }
  DEFER({ stbi_image_free(reference); });

  u32 width = (u32)ref_width;
  u32 height = (u32)ref_height;
  u32 region_x = 0;
  u32 region_y = 0;
  u32 region_w = width;
  u32 region_h = height;
  if (options.region_set) {
    region_x = options.region_x;
    region_y = options.region_y;
    region_w = options.region_w;
    region_h = options.region_h;
  }

  if (region_w == 0 || region_h == 0 || region_x >= width ||
      region_y >= height || region_w > width - region_x ||
      region_h > height - region_y) {
    std::println("FAIL (region outside reference {}x{})", width, height);
    return false;
  }

  u8* derived = push_array(scratch, u8, (iz)width * (iz)height * 4);
  derive_image(&machine->gpu, width, height, derived);

  if (options.dump_dir.len > 0) {
    u8* vram_rgba = push_array(scratch, u8, GPU_VRAM_PIXELS * 4);
    derive_vram_image(&machine->gpu, vram_rgba);
    Str vram_name = str_concat(persistent, entry.name, str_from_cstr("-vram"));
    dump_image(persistent, options.dump_dir, vram_name, vram_rgba,
               GPU_VRAM_WIDTH, GPU_VRAM_HEIGHT);
  }

  CompareResult cmp =
      compare_images(derived, width, height, reference, region_x, region_y,
                     region_w, region_h, entry.coverage);

  if (cmp.ok) {
    if (cmp.tolerated > 0 || cmp.diff_count > 0) {
      std::println(
          "PASS ({} edge pixels tolerated, {} noise pixels tolerated)",
          cmp.tolerated, cmp.diff_count);
    } else {
      std::println("PASS");
    }
    return true;
  }

  std::println("FAIL ({} pixels differ, first at {}, {})", cmp.diff_count,
               cmp.first_x, cmp.first_y);
  if (options.dump_dir.len > 0) {
    dump_image(persistent, options.dump_dir, entry.name, derived, width,
               height);
  }
  return false;
}

int main(int argc, char** argv) {
  Options options;
  RunnerArgParser parser{
      .options = &options.common,
      .jit = &options.jit,
      .usage = usage,
      .extra = gpu_extra_arg,
      .extra_ctx = &options,
      .unknown_prints_usage = true,
  };
  RunnerArgResult parsed = runner_parse_args(argc, argv, &parser);
  if (parsed == RunnerArgResult::Help) {
    return 0;
  }
  if (parsed == RunnerArgResult::Error) {
    return 1;
  }

  Arena* persistent = arena_create(64 << 20);
  // Runner-owned work arena for decoded images; cleared between tests, never
  // handed to the machine.
  Arena* scratch = arena_create(16 << 20);
  DEFER({ arena_destroy(scratch); });
  DEFER({ arena_destroy(persistent); });

  Str manifest_path = str_from_cstr(options.common.manifest);
  Str manifest_data;
  if (!file_read(persistent, manifest_path, &manifest_data)) {
    std::println(stderr, "could not read manifest: {}", options.common.manifest);
    return 1;
  }

  GpuManifest manifest{};
  if (!gpu_manifest_load(&manifest, manifest_data)) {
    std::println(stderr, "invalid manifest");
    return 1;
  }

  Str base = path_dir(manifest_path);
  Machine* machine = machine_create(persistent, MachineConfig{});

  if (!runner_enable_jit(machine, options.jit)) {
    return 1;
  }

  iz ran = 0;
  iz passed = 0;
  iz failed = 0;

  for (iz i = 0; i < manifest.count; i++) {
    GpuTestEntry const& entry = manifest.entries[i];
    if (!runner_name_selected(entry.name, &options.common.names)) {
      continue;
    }

    ran++;
    if (run_entry(options, base, entry, machine, scratch)) {
      passed++;
    } else {
      failed++;
    }
  }

  runner_print_summary(ran, passed, failed);

  if (ran == 0) {
    return 1;
  }
  return failed == 0 ? 0 : 1;
}
