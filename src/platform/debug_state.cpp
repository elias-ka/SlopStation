#include "debug_state.h"

#include "machine.h"

#include <cstdio>

// Generated from the device structs by tools/gen_debug_state.py. The table
// uses offsetof/sizeof expressions compiled by the target compiler.
#include "debug_state_schema.inc"

inline constexpr u32 DEBUG_MIRROR_STRIDE = DEBUG_SUBSYSTEM_STRIDE;
inline constexpr u32 DEBUG_STATE_ALL =
    ((u32)1 << (u32)DebugSubsystem::Count) - 1u;

struct DebugState {
  Machine* machine;
  Arena* arena;
  u8* mirrors;
  u8* card_fallback;
  u32 dirty_mask;
  DebugSnapshot snapshots[DEBUG_SNAPSHOT_SLOTS];
};

static_assert(sizeof(Machine) <= DEBUG_MIRROR_STRIDE,
              "Machine state exceeds its debug region");
static_assert(sizeof(Bus) <= DEBUG_MIRROR_STRIDE,
              "Bus state exceeds its debug region");
static_assert(sizeof(CodeCache) <= DEBUG_MIRROR_STRIDE,
              "Cache state exceeds its debug region");
static_assert(sizeof(Cpu) <= DEBUG_MIRROR_STRIDE,
              "CPU state exceeds its debug region");
static_assert(sizeof(Gpu) <= DEBUG_MIRROR_STRIDE,
              "GPU state exceeds its debug region");
static_assert(sizeof(Timers) <= DEBUG_MIRROR_STRIDE,
              "Timer state exceeds its debug region");
static_assert(sizeof(Dma) <= DEBUG_MIRROR_STRIDE,
              "DMA state exceeds its debug region");
static_assert(sizeof(Interrupts) <= DEBUG_MIRROR_STRIDE,
              "Interrupt state exceeds its debug region");
static_assert(sizeof(Spu) <= DEBUG_MIRROR_STRIDE,
              "SPU state exceeds its debug region");
static_assert(sizeof(Cdrom) <= DEBUG_MIRROR_STRIDE,
              "CD-ROM state exceeds its debug region");
static_assert(sizeof(Mdec) <= DEBUG_MIRROR_STRIDE,
              "MDEC state exceeds its debug region");
static_assert(sizeof(Sio0) <= DEBUG_MIRROR_STRIDE,
              "SIO0 state exceeds its debug region");
static_assert(sizeof(Disc) <= DEBUG_MIRROR_STRIDE,
              "Disc state exceeds its debug region");
static_assert(sizeof(Gte) <= DEBUG_MIRROR_STRIDE,
              "GTE state exceeds its debug region");

static constexpr DebugRegionInfo DEBUG_REGIONS[] = {
    {"machine", 0xE0000000u, sizeof(Machine), DebugSubsystem::Machine, false},
    {"bus", 0xE0010000u, sizeof(Bus), DebugSubsystem::Bus, false},
    {"cpu", 0xE0020000u, sizeof(Cpu), DebugSubsystem::Cpu, false},
    {"gpu", 0xE0030000u, sizeof(Gpu), DebugSubsystem::Gpu, false},
    {"timers", 0xE0040000u, sizeof(Timers), DebugSubsystem::Timers, false},
    {"dma", 0xE0050000u, sizeof(Dma), DebugSubsystem::Dma, false},
    {"interrupts", 0xE0060000u, sizeof(Interrupts), DebugSubsystem::Interrupts,
     false},
    {"spu", 0xE0070000u, sizeof(Spu), DebugSubsystem::Spu, false},
    {"cdrom", 0xE0080000u, sizeof(Cdrom), DebugSubsystem::Cdrom, false},
    {"mdec", 0xE0090000u, sizeof(Mdec), DebugSubsystem::Mdec, false},
    {"sio0", 0xE00A0000u, sizeof(Sio0), DebugSubsystem::Sio0, false},
    {"disc", 0xE00B0000u, sizeof(Disc), DebugSubsystem::Disc, false},
    {"gte", 0xE00C0000u, sizeof(Gte), DebugSubsystem::Gte, false},
    {"cache", 0xE00D0000u, sizeof(CodeCache), DebugSubsystem::Cache, false},
    {"vram", 0xF0000000u, GPU_VRAM_WIDTH * GPU_VRAM_HEIGHT * 2u,
     DebugSubsystem::Count, true, DebugBuffer::Vram},
    {"spu_ram", 0xF1000000u, SPU_RAM_SIZE, DebugSubsystem::Count, true,
     DebugBuffer::SpuRam},
    {"card0", 0xF2000000u, MEMORY_CARD_SIZE, DebugSubsystem::Count, true,
     DebugBuffer::Card0},
    {"card1", 0xF2020000u, MEMORY_CARD_SIZE, DebugSubsystem::Count, true,
     DebugBuffer::Card1},
    {"mdec_in", 0xF3000000u, MDEC_INPUT_WORDS * 4u, DebugSubsystem::Count,
     true, DebugBuffer::MdecIn},
    {"mdec_out", 0xF4000000u, MDEC_OUTPUT_BYTES, DebugSubsystem::Count, true,
     DebugBuffer::MdecOut},
};

static u8 const* live_base(Machine* machine, DebugSubsystem subsystem) {
  switch (subsystem) {
  case DebugSubsystem::Machine:
    return (u8 const*)machine;
  case DebugSubsystem::Bus:
    return (u8 const*)&machine->bus;
  case DebugSubsystem::Cache:
    return (u8 const*)&machine->cache;
  case DebugSubsystem::Cpu:
    return (u8 const*)&machine->cpu;
  case DebugSubsystem::Gpu:
    return (u8 const*)&machine->gpu;
  case DebugSubsystem::Timers:
    return (u8 const*)&machine->timers;
  case DebugSubsystem::Dma:
    return (u8 const*)&machine->dma;
  case DebugSubsystem::Interrupts:
    return (u8 const*)&machine->interrupts;
  case DebugSubsystem::Spu:
    return (u8 const*)&machine->spu;
  case DebugSubsystem::Cdrom:
    return (u8 const*)&machine->cdrom;
  case DebugSubsystem::Mdec:
    return (u8 const*)&machine->mdec;
  case DebugSubsystem::Sio0:
    return (u8 const*)&machine->sio0;
  case DebugSubsystem::Disc:
    return (u8 const*)&machine->cdrom.disc;
  case DebugSubsystem::Gte:
    return (u8 const*)&machine->cpu.gte;
  default:
    return nullptr;
  }
}

static DebugStructDesc const* struct_for_subsystem(DebugSubsystem subsystem) {
  for (u32 i = 0; i < (u32)countof(debug_all_structs); i++) {
    if (debug_all_structs[i]->subsystem == subsystem) {
      return debug_all_structs[i];
    }
  }
  return nullptr;
}

static void copy_struct(u8 const* src, u8* dst, DebugStructDesc const* desc) {
  DCHECK(desc);
  for (u32 i = 0; i < desc->field_count; i++) {
    DebugFieldDesc const* field = &desc->fields[i];
    u8 const* field_src = src + field->offset;
    u8* field_dst = dst + field->offset;
    switch (field->kind) {
    case DebugFieldKind::Scalar:
      mem_copy(field_dst, field_src, (iz)field->size);
      break;
    case DebugFieldKind::Array:
      mem_copy(field_dst, field_src, (iz)(field->size * field->count));
      break;
    case DebugFieldKind::Struct:
      copy_struct(field_src, field_dst, field->element);
      break;
    case DebugFieldKind::ArrayOfStruct:
      for (u32 element = 0; element < field->count; element++) {
        copy_struct(field_src + element * field->size,
                    field_dst + element * field->size, field->element);
      }
      break;
    case DebugFieldKind::Child:
    case DebugFieldKind::Excluded:
      break;
    }
  }
}

static void build_mirror(DebugState* state, DebugSubsystem subsystem) {
  u32 index = (u32)subsystem;
  DebugStructDesc const* desc = struct_for_subsystem(subsystem);
  CHECK(desc);
  u8* dst = state->mirrors + index * DEBUG_MIRROR_STRIDE;
  mem_zero(dst, DEBUG_MIRROR_STRIDE);
  copy_struct(live_base(state->machine, subsystem), dst, desc);
  state->dirty_mask &= ~((u32)1 << index);
}

static DebugRegionInfo const* region_for_subsystem(DebugSubsystem subsystem) {
  for (u32 i = 0; i < (u32)countof(DEBUG_REGIONS); i++) {
    if (DEBUG_REGIONS[i].subsystem == subsystem) {
      return &DEBUG_REGIONS[i];
    }
  }
  return nullptr;
}

u8* debug_state_region_buffer(DebugState* state,
                              DebugRegionInfo const& region) {
  CHECK(state);
  Machine* machine = state->machine;
  switch (region.buffer) {
  case DebugBuffer::Vram:
    return (u8*)machine->gpu.vram;
  case DebugBuffer::SpuRam:
    return machine->spu.ram;
  case DebugBuffer::Card0:
    return machine->sio0.port[0].card.data;
  case DebugBuffer::Card1:
    return machine->sio0.port[1].card.data;
  case DebugBuffer::MdecIn:
    return (u8*)machine->mdec.input;
  case DebugBuffer::MdecOut:
    return machine->mdec.output;
  case DebugBuffer::None:
  default:
    return nullptr;
  }
}

static u8 const* buffer_pointer(DebugState* state,
                                DebugRegionInfo const& region) {
  u8* data = debug_state_region_buffer(state, region);
  if (data != nullptr) {
    return data;
  }
  if (region.buffer == DebugBuffer::Card0 ||
      region.buffer == DebugBuffer::Card1) {
    return state->card_fallback;
  }
  return nullptr;
}

DebugState* debug_state_create(Arena* arena, Machine* machine) {
  CHECK(arena);
  CHECK(machine);
  DebugState* state = push_struct(arena, DebugState);
  state->machine = machine;
  state->arena = arena;
  state->mirrors =
      push_array(arena, u8, (iz)DebugSubsystem::Count * DEBUG_MIRROR_STRIDE);
  state->card_fallback = push_array(arena, u8, MEMORY_CARD_SIZE);
  state->dirty_mask = DEBUG_STATE_ALL;
  return state;
}

void debug_state_invalidate(DebugState* state) {
  DCHECK(state);
  state->dirty_mask = DEBUG_STATE_ALL;
}

void debug_state_invalidate_subsystem(DebugState* state,
                                      DebugSubsystem subsystem) {
  DCHECK(state);
  if ((u32)subsystem < (u32)DebugSubsystem::Count) {
    state->dirty_mask |= (u32)1 << (u32)subsystem;
  }
}

u32 debug_state_region_count() { return (u32)countof(DEBUG_REGIONS); }

DebugRegionInfo const& debug_state_region(u32 index) {
  CHECK(index < (u32)countof(DEBUG_REGIONS));
  return DEBUG_REGIONS[index];
}

bool debug_state_region_lookup(u32 address, DebugRegionInfo const** region,
                               u32* offset) {
  for (u32 i = 0; i < (u32)countof(DEBUG_REGIONS); i++) {
    DebugRegionInfo const& candidate = DEBUG_REGIONS[i];
    if (address >= candidate.base &&
        address - candidate.base < candidate.size) {
      if (region) {
        *region = &candidate;
      }
      if (offset) {
        *offset = address - candidate.base;
      }
      return true;
    }
  }
  return false;
}

bool debug_state_read(DebugState* state, DebugSubsystem subsystem, u32 offset,
                      u32 len, void* dst) {
  CHECK(state);
  CHECK(dst || len == 0);
  if ((u32)subsystem >= (u32)DebugSubsystem::Count) {
    return false;
  }
  DebugRegionInfo const* region = region_for_subsystem(subsystem);
  if (!region || offset > region->size || len > region->size - offset) {
    return false;
  }
  if ((state->dirty_mask & ((u32)1 << (u32)subsystem)) != 0) {
    build_mirror(state, subsystem);
  }
  mem_copy(dst, state->mirrors + (u32)subsystem * DEBUG_MIRROR_STRIDE + offset,
           (iz)len);
  return true;
}

bool debug_state_read_address(DebugState* state, u32 address, u32 len,
                              void* dst) {
  CHECK(state);
  CHECK(dst || len == 0);

  for (u32 i = 0; i < (u32)countof(DEBUG_REGIONS); i++) {
    DebugRegionInfo const& region = DEBUG_REGIONS[i];
    if (address < region.base || address - region.base >= region.size) {
      continue;
    }
    u32 offset = address - region.base;
    if (len > region.size - offset) {
      return false;
    }
    if (!region.is_buffer) {
      return debug_state_read(state, region.subsystem, offset, len, dst);
    }
    u8 const* data = buffer_pointer(state, region);
    if (!data) {
      return false;
    }
    mem_copy(dst, data + offset, (iz)len);
    return true;
  }
  return false;
}

struct DebugPathSegment {
  Str name;
  u32 indices[2];
  u8 index_count;
};

struct DebugResolved {
  DebugSubsystem subsystem;
  DebugStructDesc const* desc;
  u32 base;
  DebugFieldDesc const* field;
  u32 field_offset;
  u32 element_index;
  bool array_element;
};

static bool parse_path(Str path, DebugPathSegment* segments, u32 capacity,
                       u32* count) {
  u32 segment_count = 0;
  while (path.len > 0) {
    if (segment_count >= capacity) {
      return false;
    }
    DebugPathSegment& segment = segments[segment_count];
    segment = {};
    iz name_len = 0;
    while (name_len < path.len && path.data[name_len] != '.' &&
           path.data[name_len] != '[') {
      name_len++;
    }
    if (name_len == 0) {
      return false;
    }
    segment.name = str_take_head(path, name_len);
    path = str_cut_head(path, name_len);

    while (path.len > 0 && path.data[0] == '[') {
      if (segment.index_count >= 2) {
        return false;
      }
      path = str_cut_head(path, 1);
      u32 index = 0;
      iz digits = 0;
      while (digits < path.len && path.data[digits] >= '0' &&
             path.data[digits] <= '9') {
        u32 digit = (u32)(path.data[digits] - '0');
        index = index * 10u + digit;
        digits++;
      }
      if (digits == 0 || digits >= path.len || path.data[digits] != ']') {
        return false;
      }
      segment.indices[segment.index_count++] = index;
      path = str_cut_head(path, digits + 1);
    }

    segment_count++;
    if (path.len == 0) {
      break;
    }
    if (path.data[0] != '.') {
      return false;
    }
    path = str_cut_head(path, 1);
    if (path.len == 0) {
      return false;
    }
  }
  *count = segment_count;
  return segment_count > 0;
}

static u32 flat_index(DebugPathSegment const& segment,
                      DebugFieldDesc const* field, bool* ok) {
  *ok = false;
  if (segment.index_count != field->rank || field->rank == 0) {
    return 0;
  }
  u32 index = 0;
  u32 stride = 1;
  for (iz i = (iz)segment.index_count - 1; i >= 0; i--) {
    if (segment.indices[i] >= field->dims[i]) {
      return 0;
    }
    index += segment.indices[i] * stride;
    stride *= field->dims[i];
  }
  if (index >= field->count) {
    return 0;
  }
  *ok = true;
  return index;
}

static DebugFieldDesc const* find_field(DebugStructDesc const* desc, Str name) {
  for (u32 i = 0; i < desc->field_count; i++) {
    if (str_from_cstr(desc->fields[i].name) == name) {
      return &desc->fields[i];
    }
  }
  return nullptr;
}

static bool resolve_path(Str path, DebugResolved* out) {
  DebugPathSegment segments[8] = {};
  u32 segment_count = 0;
  if (!parse_path(path, segments, (u32)countof(segments), &segment_count)) {
    return false;
  }
  DebugSubsystem subsystem = DebugSubsystem::Count;
  if (!debug_subsystem_from_name(segments[0].name, &subsystem)) {
    return false;
  }
  DebugStructDesc const* desc = struct_for_subsystem(subsystem);
  if (!desc) {
    return false;
  }

  DebugResolved resolved = {};
  resolved.subsystem = subsystem;
  resolved.desc = desc;
  resolved.base = 0;
  resolved.field = nullptr;
  resolved.field_offset = 0;
  resolved.element_index = DEBUG_FIELD_NO_INDEX;
  resolved.array_element = false;

  for (u32 i = 1; i < segment_count; i++) {
    DebugFieldDesc const* field = find_field(desc, segments[i].name);
    if (!field) {
      return false;
    }
    u32 field_offset = resolved.base + field->offset;

    if (field->kind == DebugFieldKind::Child) {
      if (segments[i].index_count != 0) {
        return false;
      }
      subsystem = field->child;
      desc = struct_for_subsystem(subsystem);
      if (!desc) {
        return false;
      }
      resolved.subsystem = subsystem;
      resolved.desc = desc;
      resolved.base = 0;
      resolved.field = field;
      resolved.field_offset = field_offset;
      resolved.element_index = DEBUG_FIELD_NO_INDEX;
      resolved.array_element = false;
      continue;
    }

    if (field->kind == DebugFieldKind::Excluded) {
      if (segments[i].index_count != 0 || i + 1 != segment_count) {
        return false;
      }
      resolved.field = field;
      resolved.field_offset = field_offset;
      return (*out = resolved, true);
    }

    if (field->kind == DebugFieldKind::Scalar) {
      if (segments[i].index_count != 0 || i + 1 != segment_count) {
        return false;
      }
      resolved.field = field;
      resolved.field_offset = field_offset;
      return (*out = resolved, true);
    }

    if (field->kind == DebugFieldKind::Struct) {
      if (segments[i].index_count != 0) {
        return false;
      }
      if (i + 1 == segment_count) {
        resolved.desc = field->element;
        resolved.base = field_offset;
        resolved.field = field;
        resolved.field_offset = field_offset;
        return (*out = resolved, true);
      }
      desc = field->element;
      resolved.desc = desc;
      resolved.base = field_offset;
      continue;
    }

    if (field->kind == DebugFieldKind::ArrayOfStruct) {
      if (segments[i].index_count == 0) {
        if (i + 1 != segment_count) {
          return false;
        }
        resolved.field = field;
        resolved.field_offset = field_offset;
        resolved.element_index = DEBUG_FIELD_NO_INDEX;
        return (*out = resolved, true);
      }
      bool ok = false;
      u32 index = flat_index(segments[i], field, &ok);
      if (!ok) {
        return false;
      }
      field_offset += index * field->size;
      if (i + 1 == segment_count) {
        resolved.desc = field->element;
        resolved.base = field_offset;
        resolved.field = field;
        resolved.field_offset = field_offset;
        resolved.element_index = index;
        resolved.array_element = true;
        return (*out = resolved, true);
      }
      desc = field->element;
      resolved.desc = desc;
      resolved.base = field_offset;
      continue;
    }

    if (field->kind == DebugFieldKind::Array) {
      if (segments[i].index_count == 0) {
        if (i + 1 != segment_count) {
          return false;
        }
        resolved.field = field;
        resolved.field_offset = field_offset;
        return (*out = resolved, true);
      }
      bool ok = false;
      u32 index = flat_index(segments[i], field, &ok);
      if (!ok || i + 1 != segment_count) {
        return false;
      }
      resolved.field = field;
      resolved.field_offset = field_offset + index * field->size;
      resolved.element_index = index;
      resolved.array_element = true;
      return (*out = resolved, true);
    }
  }

  *out = resolved;
  return true;
}

static void set_path(DebugFieldView* view, Str text) {
  iz len = text.len < (iz)sizeof(view->path) - 1 ? text.len
                                                 : (iz)sizeof(view->path) - 1;
  if (len > 0) {
    mem_copy(view->path, text.data, len);
  }
  view->path[len] = 0;
  view->path_len = (u16)len;
}

static u32 field_data_size(DebugFieldDesc const* field, u32 index) {
  switch (field->kind) {
  case DebugFieldKind::Scalar:
    return field->size;
  case DebugFieldKind::Array:
    return index == DEBUG_FIELD_NO_INDEX ? field->size * field->count
                                         : field->size;
  case DebugFieldKind::Struct:
    return field->size;
  case DebugFieldKind::ArrayOfStruct:
    return index == DEBUG_FIELD_NO_INDEX ? field->size * field->count
                                         : field->size;
  case DebugFieldKind::Child:
  case DebugFieldKind::Excluded:
    return 0;
  }
  return 0;
}

static void fill_view(DebugState* state, DebugResolved const& resolved,
                      DebugFieldDesc const* field, u32 offset, u32 index,
                      bool array_element, Str path, DebugFieldView* view) {
  *view = {};
  set_path(view, path);
  view->subsystem = resolved.subsystem;
  view->type = field ? field->type : DebugValueType::Struct;
  view->kind = field ? field->kind : DebugFieldKind::Struct;
  view->category = field ? field->category : DebugFieldCategory::Guest;
  view->decoder = field ? field->decoder : DebugDecoder::None;
  view->exclusion = field ? field->exclusion : nullptr;
  view->offset = offset;
  view->size = field ? field->size : 0;
  view->count = field ? field->count : 0;
  view->index = index;
  view->data = nullptr;
  view->data_size = 0;
  view->child = field ? field->child : DebugSubsystem::Count;

  if (!field || field->kind == DebugFieldKind::Child ||
      field->kind == DebugFieldKind::Excluded) {
    return;
  }

  DCHECK(region_for_subsystem(resolved.subsystem) != nullptr);
  if ((state->dirty_mask & ((u32)1 << (u32)resolved.subsystem)) != 0) {
    build_mirror(state, resolved.subsystem);
  }
  view->data =
      state->mirrors + (u32)resolved.subsystem * DEBUG_MIRROR_STRIDE + offset;
  if (field->kind == DebugFieldKind::ArrayOfStruct && array_element) {
    view->kind = DebugFieldKind::Struct;
    view->count = 1;
  } else if (field->kind == DebugFieldKind::Array && array_element) {
    view->kind = DebugFieldKind::Scalar;
    view->count = 1;
  }
  view->data_size = field_data_size(field, index);
}

bool debug_state_get(DebugState* state, Str path, DebugFieldView* out) {
  CHECK(state);
  CHECK(out);
  DebugResolved resolved = {};
  if (!resolve_path(path, &resolved)) {
    return false;
  }
  if (!resolved.field) {
    return false;
  }
  fill_view(state, resolved, resolved.field, resolved.field_offset,
            resolved.element_index, resolved.array_element, path, out);
  return true;
}

struct PathBuffer {
  char data[DEBUG_FIELD_PATH_MAX];
  u16 len;
};

static void path_init(PathBuffer* path, Str prefix) {
  iz len = prefix.len < (iz)sizeof(path->data) - 1 ? prefix.len
                                                   : (iz)sizeof(path->data) - 1;
  if (len > 0) {
    mem_copy(path->data, prefix.data, len);
  }
  path->len = (u16)len;
}

static bool path_append(PathBuffer* path, Str suffix) {
  if (path->len + suffix.len >= (iz)sizeof(path->data)) {
    return false;
  }
  if (path->len > 0) {
    path->data[path->len++] = '.';
  }
  mem_copy(path->data + path->len, suffix.data, suffix.len);
  path->len += (u16)suffix.len;
  return true;
}

static bool path_append_index(PathBuffer* path, u32 index) {
  char digits[16] = {};
  iz count = 0;
  do {
    digits[count++] = (char)('0' + index % 10u);
    index /= 10u;
  } while (index != 0);
  if (path->len + (uz)count + 2 >= sizeof(path->data)) {
    return false;
  }
  path->data[path->len++] = '[';
  for (iz i = count - 1; i >= 0; i--) {
    path->data[path->len++] = digits[i];
  }
  path->data[path->len++] = ']';
  return true;
}

static void list_field(DebugState* state, DebugResolved const& resolved,
                       DebugStructDesc const* desc, u32 base, PathBuffer* path,
                       u32 depth, DebugFieldCategory category, u32 limit,
                       DebugFieldVisitor visitor, void* ctx);

static void list_struct(DebugState* state, DebugSubsystem subsystem,
                        DebugStructDesc const* desc, u32 base, PathBuffer* path,
                        u32 depth, DebugFieldCategory category, u32 limit,
                        DebugFieldVisitor visitor, void* ctx) {
  for (u32 i = 0; i < desc->field_count; i++) {
    DebugFieldDesc const* field = &desc->fields[i];
    if (category != DebugFieldCategory::Count && field->category != category) {
      continue;
    }
    PathBuffer child_path = *path;
    if (!path_append(&child_path, str_from_cstr(field->name))) {
      continue;
    }
    DebugResolved field_resolved = {};
    field_resolved.subsystem = subsystem;
    field_resolved.desc = desc;
    field_resolved.base = base;
    field_resolved.field = field;
    field_resolved.field_offset = base + field->offset;
    field_resolved.element_index = DEBUG_FIELD_NO_INDEX;
    DebugFieldView view = {};
    fill_view(state, field_resolved, field, field_resolved.field_offset,
              DEBUG_FIELD_NO_INDEX, false, {child_path.data, child_path.len},
              &view);
    visitor(ctx, view);

    if (depth <= 1) {
      continue;
    }

    if (field->kind == DebugFieldKind::Struct) {
      list_struct(state, subsystem, field->element, field_resolved.field_offset,
                  &child_path, depth - 1, category, limit, visitor, ctx);
    } else if (field->kind == DebugFieldKind::Child) {
      DebugStructDesc const* child_desc = struct_for_subsystem(field->child);
      if (child_desc) {
        list_struct(state, field->child, child_desc, 0, &child_path, depth - 1,
                    category, limit, visitor, ctx);
      }
    } else if (field->kind == DebugFieldKind::ArrayOfStruct && limit > 0) {
      u32 count = field->count < limit ? field->count : limit;
      for (u32 element = 0; element < count; element++) {
        PathBuffer element_path = child_path;
        if (!path_append_index(&element_path, element)) {
          break;
        }
        list_struct(state, subsystem, field->element,
                    field_resolved.field_offset + element * field->size,
                    &element_path, depth - 1, category, limit, visitor, ctx);
      }
    }
  }
}

static void list_field(DebugState* state, DebugResolved const& resolved,
                       DebugStructDesc const* desc, u32 base, PathBuffer* path,
                       u32 depth, DebugFieldCategory category, u32 limit,
                       DebugFieldVisitor visitor, void* ctx) {
  if (!resolved.field) {
    list_struct(state, resolved.subsystem, desc, base, path, depth, category,
                limit, visitor, ctx);
    return;
  }

  DebugFieldDesc const* field = resolved.field;
  if (field->kind == DebugFieldKind::Child) {
    DebugFieldView view = {};
    fill_view(state, resolved, field, resolved.field_offset,
              DEBUG_FIELD_NO_INDEX, false, {path->data, path->len}, &view);
    visitor(ctx, view);
    if (depth > 1) {
      DebugStructDesc const* child_desc = struct_for_subsystem(field->child);
      if (child_desc) {
        list_struct(state, field->child, child_desc, 0, path, depth - 1,
                    category, limit, visitor, ctx);
      }
    }
    return;
  }

  if (field->kind == DebugFieldKind::Struct) {
    list_struct(state, resolved.subsystem, field->element,
                resolved.field_offset, path, depth, category, limit, visitor,
                ctx);
    return;
  }

  if (field->kind == DebugFieldKind::ArrayOfStruct &&
      resolved.element_index != DEBUG_FIELD_NO_INDEX) {
    list_struct(state, resolved.subsystem, field->element,
                resolved.field_offset, path, depth, category, limit, visitor,
                ctx);
    return;
  }

  if (field->kind == DebugFieldKind::ArrayOfStruct &&
      resolved.element_index == DEBUG_FIELD_NO_INDEX) {
    DebugFieldView view = {};
    fill_view(state, resolved, field, resolved.field_offset,
              DEBUG_FIELD_NO_INDEX, false, {path->data, path->len}, &view);
    visitor(ctx, view);
    if (depth > 1 && limit > 0) {
      u32 count = field->count < limit ? field->count : limit;
      for (u32 element = 0; element < count; element++) {
        PathBuffer element_path = *path;
        if (!path_append_index(&element_path, element)) {
          break;
        }
        list_struct(state, resolved.subsystem, field->element,
                    resolved.field_offset + element * field->size,
                    &element_path, depth - 1, category, limit, visitor, ctx);
      }
    }
    return;
  }

  DebugFieldView view = {};
  fill_view(state, resolved, field, resolved.field_offset,
            resolved.element_index, resolved.array_element,
            {path->data, path->len}, &view);
  visitor(ctx, view);
}

void debug_state_list(DebugState* state, Str path, u32 depth,
                      DebugFieldCategory category, u32 limit,
                      DebugFieldVisitor visitor, void* ctx) {
  CHECK(state);
  CHECK(visitor);
  if (depth == 0) {
    depth = 1;
  }
  DebugResolved resolved = {};
  if (!resolve_path(path, &resolved)) {
    return;
  }
  PathBuffer prefix = {};
  path_init(&prefix, path);
  if (!resolved.field) {
    list_struct(state, resolved.subsystem, resolved.desc, resolved.base,
                &prefix, depth, category, limit, visitor, ctx);
    return;
  }
  if (resolved.field->kind == DebugFieldKind::Struct) {
    list_struct(state, resolved.subsystem, resolved.desc, resolved.base,
                &prefix, depth, category, limit, visitor, ctx);
    return;
  }
  list_field(state, resolved, resolved.desc, resolved.base, &prefix, depth,
             category, limit, visitor, ctx);
}

static void decode_emit(DebugDecodeVisitor visitor, void* ctx, char const* name,
                        char const* value) {
  visitor(ctx, str_from_cstr(name), str_from_cstr(value));
}

static void decode_hex(DebugDecodeVisitor visitor, void* ctx, char const* name,
                       u32 value) {
  char buffer[24];
  int len = std::snprintf(buffer, sizeof(buffer), "%X", value);
  visitor(ctx, str_from_cstr(name), {buffer, (iz)len});
}

static void decode_bit(DebugDecodeVisitor visitor, void* ctx, char const* name,
                       bool set) {
  decode_emit(visitor, ctx, name, set ? "1" : "0");
}

static void decode_masked(DebugDecodeVisitor visitor, void* ctx,
                          char const* name, u32 value, u32 shift, u32 width,
                          char const* const* names, u32 name_count) {
  u32 masked = (value >> shift) & ((1u << width) - 1u);
  if (masked < name_count) {
    decode_emit(visitor, ctx, name, names[masked]);
  } else {
    decode_hex(visitor, ctx, name, masked);
  }
}

static constexpr char const* GPU_DMA_DIRECTION_NAMES[] = {
    "off",
    "fifo",
    "cpu_to_vram",
    "vram_to_cpu",
};
static constexpr char const* TIMER_SYNC_NAMES[] = {
    "free_run",
    "reset_on_hblank",
    "reset_and_pause",
    "pause_then_free",
};
static constexpr char const* DMA_SYNC_NAMES[] = {
    "manual",
    "request",
    "linked_list",
    "reserved",
};
static constexpr char const* SPU_TRANSFER_NAMES[] = {
    "stop",
    "manual_write",
    "dma_write",
    "dma_read",
};
static constexpr char const* CD_CAUSE_NAMES[] = {
    "none", "data", "complete", "ack", "end", "error",
};
static constexpr char const* PAD_BUTTON_NAMES[] = {
    "select", "l3", "r3", "start", "up",       "right",  "down",  "left",
    "l2",     "r2", "l1", "r1",    "triangle", "circle", "cross", "square",
};
static constexpr char const* DMA_CHANNEL_ENABLE_NAMES[] = {
    "channel0_enable", "channel1_enable", "channel2_enable", "channel3_enable",
    "channel4_enable", "channel5_enable", "channel6_enable",
};
static constexpr char const* DMA_CHANNEL_FLAG_NAMES[] = {
    "channel0_flag", "channel1_flag", "channel2_flag", "channel3_flag",
    "channel4_flag", "channel5_flag", "channel6_flag",
};

bool debug_state_decode(DebugDecoder decoder, u32 value,
                        DebugDecodeVisitor visitor, void* ctx) {
  CHECK(visitor);
  switch (decoder) {
  case DebugDecoder::None:
    return false;
  case DebugDecoder::GpuStatus:
    decode_masked(visitor, ctx, "dma_direction", value, 29, 2,
                  GPU_DMA_DIRECTION_NAMES,
                  (u32)countof(GPU_DMA_DIRECTION_NAMES));
    decode_bit(visitor, ctx, "dma_ready", (value & (1u << 26)) != 0);
    decode_bit(visitor, ctx, "vram_ready", (value & (1u << 27)) != 0);
    decode_bit(visitor, ctx, "display_disabled", (value & (1u << 23)) != 0);
    decode_bit(visitor, ctx, "display_enabled", (value & (1u << 23)) == 0);
    decode_bit(visitor, ctx, "irq", (value & (1u << 24)) != 0);
    return true;
  case DebugDecoder::TimerMode:
    decode_masked(visitor, ctx, "sync_mode", value, 0, 2, TIMER_SYNC_NAMES,
                  (u32)countof(TIMER_SYNC_NAMES));
    decode_bit(visitor, ctx, "reset_on_target", (value & (1u << 3)) != 0);
    decode_bit(visitor, ctx, "irq_on_target", (value & (1u << 4)) != 0);
    decode_bit(visitor, ctx, "irq_on_overflow", (value & (1u << 5)) != 0);
    decode_bit(visitor, ctx, "repeat", (value & (1u << 6)) != 0);
    decode_bit(visitor, ctx, "level", (value & (1u << 7)) != 0);
    decode_bit(visitor, ctx, "external_clock", (value & (1u << 8)) != 0);
    decode_bit(visitor, ctx, "prescale", (value & (1u << 9)) != 0);
    decode_bit(visitor, ctx, "toggle", (value & (1u << 10)) != 0);
    decode_bit(visitor, ctx, "reached_target", (value & (1u << 11)) != 0);
    decode_bit(visitor, ctx, "overflow", (value & (1u << 12)) != 0);
    return true;
  case DebugDecoder::DmaChcr:
    decode_bit(visitor, ctx, "from_ram", (value & 1u) != 0);
    decode_bit(visitor, ctx, "decrement", (value & (1u << 1)) != 0);
    decode_masked(visitor, ctx, "sync_mode", value, 8, 2, DMA_SYNC_NAMES,
                  (u32)countof(DMA_SYNC_NAMES));
    decode_bit(visitor, ctx, "chopping", (value & (1u << 10)) != 0);
    decode_bit(visitor, ctx, "start", (value & (1u << 24)) != 0);
    decode_bit(visitor, ctx, "trigger", (value & (1u << 28)) != 0);
    return true;
  case DebugDecoder::DmaDpcr:
    for (u32 channel = 0; channel < (u32)countof(DMA_CHANNEL_ENABLE_NAMES);
         channel++) {
      decode_bit(visitor, ctx, DMA_CHANNEL_ENABLE_NAMES[channel],
                 (value & (1u << (channel * 4 + 3))) != 0);
    }
    return true;
  case DebugDecoder::DmaDicr:
    decode_bit(visitor, ctx, "bus_error", (value & (1u << 15)) != 0);
    decode_bit(visitor, ctx, "master_enable", (value & (1u << 23)) != 0);
    for (u32 channel = 0; channel < (u32)countof(DMA_CHANNEL_FLAG_NAMES);
         channel++) {
      decode_bit(visitor, ctx, DMA_CHANNEL_FLAG_NAMES[channel],
                 (value & (1u << (24 + channel))) != 0);
    }
    decode_bit(visitor, ctx, "master_flag", (value & (1u << 31)) != 0);
    return true;
  case DebugDecoder::SpuControl:
    decode_bit(visitor, ctx, "cd_audio_left", (value & 1u) != 0);
    decode_bit(visitor, ctx, "cd_audio_right", (value & (1u << 1)) != 0);
    decode_bit(visitor, ctx, "external_left", (value & (1u << 2)) != 0);
    decode_bit(visitor, ctx, "external_right", (value & (1u << 3)) != 0);
    decode_masked(visitor, ctx, "transfer_mode", value, 4, 2,
                  SPU_TRANSFER_NAMES, (u32)countof(SPU_TRANSFER_NAMES));
    decode_bit(visitor, ctx, "irq_enable", (value & (1u << 6)) != 0);
    decode_bit(visitor, ctx, "reverb_enable", (value & (1u << 7)) != 0);
    decode_hex(visitor, ctx, "noise_step", (value >> 8) & 3u);
    decode_hex(visitor, ctx, "noise_shift", (value >> 10) & 0xFu);
    decode_bit(visitor, ctx, "unmute", (value & (1u << 14)) != 0);
    decode_bit(visitor, ctx, "enable", (value & (1u << 15)) != 0);
    return true;
  case DebugDecoder::SpuStatus:
    decode_masked(visitor, ctx, "transfer_mode", value, 0, 2,
                  SPU_TRANSFER_NAMES, (u32)countof(SPU_TRANSFER_NAMES));
    decode_bit(visitor, ctx, "dma_read_request", (value & (1u << 9)) != 0);
    decode_bit(visitor, ctx, "busy", (value & (1u << 10)) != 0);
    return true;
  case DebugDecoder::SpuAdsr1:
    decode_bit(visitor, ctx, "attack_exponential", (value & (1u << 15)) != 0);
    decode_hex(visitor, ctx, "attack_shift", (value >> 10) & 0x1Fu);
    decode_hex(visitor, ctx, "attack_step", (value >> 8) & 0x3u);
    decode_hex(visitor, ctx, "decay_shift", (value >> 4) & 0x7u);
    decode_hex(visitor, ctx, "sustain_level", value & 0xFu);
    return true;
  case DebugDecoder::SpuAdsr2:
    decode_bit(visitor, ctx, "sustain_exponential", (value & (1u << 31)) != 0);
    decode_bit(visitor, ctx, "sustain_decrease", (value & (1u << 30)) != 0);
    decode_hex(visitor, ctx, "sustain_shift", (value >> 24) & 0x1Fu);
    decode_hex(visitor, ctx, "sustain_step", (value >> 22) & 0x3u);
    decode_bit(visitor, ctx, "release_exponential", (value & (1u << 21)) != 0);
    decode_hex(visitor, ctx, "release_shift", (value >> 16) & 0x1Fu);
    return true;
  case DebugDecoder::CdromStat:
    decode_bit(visitor, ctx, "error", (value & 1u) != 0);
    decode_bit(visitor, ctx, "motor_on", (value & (1u << 1)) != 0);
    decode_bit(visitor, ctx, "seek_error", (value & (1u << 2)) != 0);
    decode_bit(visitor, ctx, "id_error", (value & (1u << 3)) != 0);
    decode_bit(visitor, ctx, "shell_open", (value & (1u << 4)) != 0);
    decode_bit(visitor, ctx, "reading", (value & (1u << 5)) != 0);
    decode_bit(visitor, ctx, "seeking", (value & (1u << 6)) != 0);
    decode_bit(visitor, ctx, "playing", (value & (1u << 7)) != 0);
    return true;
  case DebugDecoder::CdromCause:
    decode_masked(visitor, ctx, "cause", value, 0, 3, CD_CAUSE_NAMES,
                  (u32)countof(CD_CAUSE_NAMES));
    return true;
  case DebugDecoder::CdromCommand:
    decode_emit(visitor, ctx, "command", cdrom_command_name((u8)value));
    return true;
  case DebugDecoder::CdromMode:
    decode_bit(visitor, ctx, "cdda", (value & 1u) != 0);
    decode_bit(visitor, ctx, "auto_disc_change", (value & (1u << 1)) != 0);
    decode_bit(visitor, ctx, "report", (value & (1u << 2)) != 0);
    decode_bit(visitor, ctx, "xa_filter", (value & (1u << 3)) != 0);
    decode_bit(visitor, ctx, "ignore_bit", (value & (1u << 4)) != 0);
    decode_bit(visitor, ctx, "read_sectors", (value & (1u << 5)) != 0);
    decode_bit(visitor, ctx, "sector_size_924", (value & (1u << 6)) != 0);
    decode_bit(visitor, ctx, "speed_1x", (value & (1u << 7)) != 0);
    decode_hex(visitor, ctx, "raw", value & 0xFFu);
    return true;
  case DebugDecoder::Sio0Stat:
    decode_bit(visitor, ctx, "tx_ready", (value & 1u) != 0);
    decode_bit(visitor, ctx, "rx_ready", (value & (1u << 1)) != 0);
    decode_bit(visitor, ctx, "tx_idle", (value & (1u << 2)) != 0);
    decode_bit(visitor, ctx, "dsr", (value & (1u << 7)) != 0);
    decode_bit(visitor, ctx, "irq", (value & (1u << 9)) != 0);
    return true;
  case DebugDecoder::Sio0Ctrl:
    decode_bit(visitor, ctx, "tx_enable", (value & 1u) != 0);
    decode_bit(visitor, ctx, "cs", (value & (1u << 1)) != 0);
    decode_bit(visitor, ctx, "rx_enable", (value & (1u << 2)) != 0);
    decode_bit(visitor, ctx, "ack", (value & (1u << 4)) != 0);
    decode_bit(visitor, ctx, "reset", (value & (1u << 6)) != 0);
    decode_bit(visitor, ctx, "port", (value & (1u << 13)) != 0);
    return true;
  case DebugDecoder::PadButtons:
    for (u32 bit = 0; bit < (u32)countof(PAD_BUTTON_NAMES); bit++) {
      decode_bit(visitor, ctx, PAD_BUTTON_NAMES[bit],
                 (value & (1u << bit)) == 0);
    }
    return true;
  case DebugDecoder::MemoryCardFlag:
    decode_bit(visitor, ctx, "directory", (value & 0x08u) != 0);
    decode_hex(visitor, ctx, "raw", value & 0xFFu);
    return true;
  }
  return false;
}

bool debug_state_snapshot_save(DebugState* state, u32 slot,
                               u32 subsystem_mask) {
  CHECK(state);
  if (slot >= DEBUG_SNAPSHOT_SLOTS) {
    return false;
  }
  u32 mask = subsystem_mask & DEBUG_STATE_ALL;
  u32 data_size = (u32)DebugSubsystem::Count * DEBUG_MIRROR_STRIDE;
  DebugSnapshot& snapshot = state->snapshots[slot];
  if (!snapshot.data) {
    snapshot.data = push_array(state->arena, u8, data_size);
  }
  u8* data = (u8*)snapshot.data;
  mem_zero(data, data_size);
  for (u32 subsystem = 0; subsystem < (u32)DebugSubsystem::Count; subsystem++) {
    if ((mask & ((u32)1 << subsystem)) == 0) {
      continue;
    }
    if ((state->dirty_mask & ((u32)1 << subsystem)) != 0) {
      build_mirror(state, (DebugSubsystem)subsystem);
    }
    mem_copy(data + subsystem * DEBUG_MIRROR_STRIDE,
             state->mirrors + subsystem * DEBUG_MIRROR_STRIDE,
             DEBUG_MIRROR_STRIDE);
  }
  snapshot.schema_version = DEBUG_STATE_SCHEMA_VERSION;
  snapshot.build_tag = DEBUG_STATE_BUILD_TAG;
  snapshot.subsystem_mask = mask;
  snapshot.data_size = data_size;
  return true;
}

DebugSnapshot const* debug_state_snapshot_get(DebugState* state, u32 slot) {
  CHECK(state);
  if (slot >= DEBUG_SNAPSHOT_SLOTS || !state->snapshots[slot].data) {
    return nullptr;
  }
  return &state->snapshots[slot];
}

static void emit_diff(DebugDiffVisitor visitor, void* ctx,
                      PathBuffer const& path, DebugSubsystem subsystem,
                      DebugValueType type, u32 offset, u32 size,
                      u8 const* before, u8 const* after) {
  DebugDiffView view = {};
  iz len = path.len < (iz)sizeof(view.path) - 1 ? path.len
                                                : (iz)sizeof(view.path) - 1;
  if (len > 0) {
    mem_copy(view.path, path.data, len);
  }
  view.path[len] = 0;
  view.path_len = (u16)len;
  view.subsystem = subsystem;
  view.type = type;
  view.offset = offset;
  view.size = size;
  view.count = 1;
  view.before = before;
  view.after = after;
  visitor(ctx, view);
}

static void diff_struct(u8 const* before, u8 const* after,
                        DebugSubsystem subsystem, DebugStructDesc const* desc,
                        u32 base, PathBuffer* path, DebugDiffVisitor visitor,
                        void* ctx) {
  for (u32 i = 0; i < desc->field_count; i++) {
    DebugFieldDesc const* field = &desc->fields[i];
    if (field->kind == DebugFieldKind::Child ||
        field->kind == DebugFieldKind::Excluded) {
      continue;
    }
    u32 field_base = base + field->offset;
    PathBuffer child_path = *path;
    if (!path_append(&child_path, str_from_cstr(field->name))) {
      continue;
    }
    if (field->kind == DebugFieldKind::Scalar) {
      u8 const* before_field = before + field_base;
      u8 const* after_field = after + field_base;
      if (std::memcmp(before_field, after_field, field->size) != 0) {
        emit_diff(visitor, ctx, child_path, subsystem, field->type, field_base,
                  field->size, before_field, after_field);
      }
    } else if (field->kind == DebugFieldKind::Array) {
      for (u32 element = 0; element < field->count; element++) {
        u32 element_base = field_base + element * field->size;
        u8 const* before_field = before + element_base;
        u8 const* after_field = after + element_base;
        if (std::memcmp(before_field, after_field, field->size) != 0) {
          PathBuffer element_path = child_path;
          if (!path_append_index(&element_path, element)) {
            break;
          }
          emit_diff(visitor, ctx, element_path, subsystem, field->type,
                    element_base, field->size, before_field, after_field);
        }
      }
    } else if (field->kind == DebugFieldKind::Struct) {
      diff_struct(before, after, subsystem, field->element, field_base,
                  &child_path, visitor, ctx);
    } else if (field->kind == DebugFieldKind::ArrayOfStruct) {
      for (u32 element = 0; element < field->count; element++) {
        PathBuffer element_path = child_path;
        if (!path_append_index(&element_path, element)) {
          break;
        }
        diff_struct(before, after, subsystem, field->element,
                    field_base + element * field->size, &element_path, visitor,
                    ctx);
      }
    }
  }
}

bool debug_state_diff(DebugSnapshot const* before, DebugSnapshot const* after,
                      DebugDiffVisitor visitor, void* ctx) {
  CHECK(visitor);
  if (!before || !after || !before->data || !after->data) {
    return false;
  }
  if (before->schema_version != after->schema_version ||
      before->build_tag != after->build_tag ||
      before->subsystem_mask != after->subsystem_mask ||
      before->data_size != after->data_size) {
    return false;
  }
  for (u32 subsystem = 0; subsystem < (u32)DebugSubsystem::Count; subsystem++) {
    if ((before->subsystem_mask & ((u32)1 << subsystem)) == 0) {
      continue;
    }
    DebugStructDesc const* desc =
        struct_for_subsystem((DebugSubsystem)subsystem);
    if (!desc) {
      continue;
    }
    u8 const* before_base = before->data + subsystem * DEBUG_MIRROR_STRIDE;
    u8 const* after_base = after->data + subsystem * DEBUG_MIRROR_STRIDE;
    PathBuffer prefix = {};
    path_init(&prefix, debug_subsystem_name((DebugSubsystem)subsystem));
    diff_struct(before_base, after_base, (DebugSubsystem)subsystem, desc, 0,
                &prefix, visitor, ctx);
  }
  return true;
}

Str debug_subsystem_name(DebugSubsystem subsystem) {
  switch (subsystem) {
  case DebugSubsystem::Machine:
    return "machine";
  case DebugSubsystem::Bus:
    return "bus";
  case DebugSubsystem::Cache:
    return "cache";
  case DebugSubsystem::Cpu:
    return "cpu";
  case DebugSubsystem::Gpu:
    return "gpu";
  case DebugSubsystem::Timers:
    return "timers";
  case DebugSubsystem::Dma:
    return "dma";
  case DebugSubsystem::Interrupts:
    return "interrupts";
  case DebugSubsystem::Spu:
    return "spu";
  case DebugSubsystem::Cdrom:
    return "cdrom";
  case DebugSubsystem::Mdec:
    return "mdec";
  case DebugSubsystem::Sio0:
    return "sio0";
  case DebugSubsystem::Disc:
    return "disc";
  case DebugSubsystem::Gte:
    return "gte";
  default:
    return "all";
  }
}

bool debug_subsystem_from_name(Str name, DebugSubsystem* out) {
  CHECK(out);
  if (name == "machine") {
    *out = DebugSubsystem::Machine;
    return true;
  }
  if (name == "bus") {
    *out = DebugSubsystem::Bus;
    return true;
  }
  if (name == "cache") {
    *out = DebugSubsystem::Cache;
    return true;
  }
  if (name == "cpu") {
    *out = DebugSubsystem::Cpu;
    return true;
  }
  if (name == "gpu") {
    *out = DebugSubsystem::Gpu;
    return true;
  }
  if (name == "timers") {
    *out = DebugSubsystem::Timers;
    return true;
  }
  if (name == "dma") {
    *out = DebugSubsystem::Dma;
    return true;
  }
  if (name == "interrupts" || name == "irq" || name == "interrupt") {
    *out = DebugSubsystem::Interrupts;
    return true;
  }
  if (name == "spu") {
    *out = DebugSubsystem::Spu;
    return true;
  }
  if (name == "cdrom" || name == "cd") {
    *out = DebugSubsystem::Cdrom;
    return true;
  }
  if (name == "mdec") {
    *out = DebugSubsystem::Mdec;
    return true;
  }
  if (name == "sio0") {
    *out = DebugSubsystem::Sio0;
    return true;
  }
  if (name == "disc") {
    *out = DebugSubsystem::Disc;
    return true;
  }
  if (name == "gte") {
    *out = DebugSubsystem::Gte;
    return true;
  }
  return false;
}

DebugStructDesc const*
debug_state_struct_for_subsystem(DebugSubsystem subsystem) {
  return struct_for_subsystem(subsystem);
}

u32 debug_state_struct_count() { return (u32)countof(debug_all_structs); }

DebugStructDesc const* debug_state_struct_at(u32 index) {
  CHECK(index < (u32)countof(debug_all_structs));
  return debug_all_structs[index];
}

u32 debug_state_schema_version() { return DEBUG_STATE_SCHEMA_VERSION; }

u32 debug_state_build_tag() { return DEBUG_STATE_BUILD_TAG; }
