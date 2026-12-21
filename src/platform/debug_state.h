#pragma once

#include "base.h"

struct Machine;

// Debug-only, read-only view of the machine's plain-data state. The generated
// schema lives in debug_state_schema.inc; this header only exposes the stable
// lookup and read API used by the debug front-ends.
enum class DebugSubsystem : u8 {
  Machine,
  Bus,
  Cache,
  Cpu,
  Gpu,
  Timers,
  Dma,
  Interrupts,
  Spu,
  Cdrom,
  Mdec,
  Sio0,
  Disc,
  Gte,
  Count,
};

enum class DebugFieldKind : u8 {
  Scalar,
  Array,
  Struct,
  ArrayOfStruct,
  Child,
  Excluded,
};

enum class DebugFieldCategory : u8 {
  Guest,
  Emulator,
  Host,
  Excluded,
  Count, // filter sentinel: all categories
};

enum class DebugValueType : u8 {
  U8,
  U16,
  U32,
  U64,
  I8,
  I16,
  I32,
  I64,
  Bool,
  Char,
  Enum,
  Pointer,
  Function,
  File,
  Struct,
};

enum class DebugDecoder : u8 {
  None,
  GpuStatus,
  TimerMode,
  DmaChcr,
  DmaDpcr,
  DmaDicr,
  SpuControl,
  SpuStatus,
  SpuAdsr1,
  SpuAdsr2,
  CdromStat,
  CdromCause,
  CdromCommand,
  CdromMode,
  Sio0Stat,
  Sio0Ctrl,
  PadButtons,
  MemoryCardFlag,
};

struct DebugStructDesc;

struct DebugFieldDesc {
  char const* name;
  DebugValueType type;
  DebugFieldKind kind;
  DebugFieldCategory category;
  DebugDecoder decoder;
  char const* exclusion;
  u32 offset;
  u32 size;  // element size for arrays; total size for a scalar or struct
  u32 count; // total elements; 1 for a scalar or struct
  u8 rank;   // array rank, 0 for a scalar/struct
  u32 dims[2];
  DebugStructDesc const* element;
  DebugSubsystem child;
};

struct DebugStructDesc {
  char const* name;
  DebugSubsystem subsystem; // Count for nested-only records
  DebugFieldDesc const* fields;
  u32 field_count;
  u32 size;
};

inline constexpr iz DEBUG_FIELD_PATH_MAX = 192;
inline constexpr u32 DEBUG_FIELD_NO_INDEX = 0xFFFFFFFFu;
inline constexpr u32 DEBUG_SUBSYSTEM_STRIDE = 0x10000;

// A field view. `path` is a fixed buffer so a returned value does not depend on
// a temporary allocation. `data` points into the read-only state mirror and is
// valid until the next invalidation or until the caller resumes the machine.
struct DebugFieldView {
  char path[DEBUG_FIELD_PATH_MAX];
  u16 path_len;
  DebugSubsystem subsystem;
  DebugValueType type;
  DebugFieldKind kind;
  DebugFieldCategory category;
  DebugDecoder decoder;
  char const* exclusion;
  u32 offset; // absolute offset in the subsystem's mirror
  u32 size;   // element size
  u32 count;  // element count for arrays, otherwise 1
  u32 index;  // selected array element, or DEBUG_FIELD_NO_INDEX
  u8 const* data;
  u32 data_size;
  DebugSubsystem child;
};

using DebugFieldVisitor = void (*)(void* ctx, DebugFieldView const& view);

enum class DebugBuffer : u8 {
  None,
  Vram,
  SpuRam,
  Card0,
  Card1,
  MdecIn,
  MdecOut,
};

struct DebugRegionInfo {
  char const* name;
  u32 base;
  u32 size;
  DebugSubsystem subsystem; // Count for buffer regions
  bool is_buffer;
  DebugBuffer buffer = DebugBuffer::None;
};

struct DebugState;

DebugState* debug_state_create(Arena* arena, Machine* machine);
void debug_state_invalidate(DebugState* state);
void debug_state_invalidate_subsystem(DebugState* state,
                                      DebugSubsystem subsystem);

// Region map. State blocks are read-only mirrors; buffer regions are the live
// VRAM/SPU/card/MDEC storage and are also read-only through this API.
u32 debug_state_region_count();
DebugRegionInfo const& debug_state_region(u32 index);
bool debug_state_region_lookup(u32 address, DebugRegionInfo const** region,
                               u32* offset);
// Live backing storage for a buffer region, or null when the region is not a
// buffer or its backing is absent (an ejected memory card).
u8* debug_state_region_buffer(DebugState* state,
                              DebugRegionInfo const& region);

bool debug_state_read(DebugState* state, DebugSubsystem subsystem, u32 offset,
                      u32 len, void* dst);
bool debug_state_read_address(DebugState* state, u32 address, u32 len,
                              void* dst);

// Field lookup and traversal. `path` is a subsystem name optionally followed by
// dot-separated fields and array indices, e.g. "gpu.status" or
// "spu.voice[3].pitch_reg". `debug_state_list` accepts a subsystem name or a
// struct path and walks `depth` levels, expanding arrays up to `limit`
// elements. `category` may be Count to include every category.
bool debug_state_get(DebugState* state, Str path, DebugFieldView* out);
void debug_state_list(DebugState* state, Str path, u32 depth,
                      DebugFieldCategory category, u32 limit,
                      DebugFieldVisitor visitor, void* ctx);

// Pure status decoders. The visitor receives one named item per decoded bit or
// subfield; the raw value is always still available in the field view.
using DebugDecodeVisitor = void (*)(void* ctx, Str name, Str value);
bool debug_state_decode(DebugDecoder decoder, u32 value,
                        DebugDecodeVisitor visitor, void* ctx);

inline constexpr u32 DEBUG_SNAPSHOT_SLOTS = 4;

struct DebugSnapshot {
  u32 schema_version;
  u32 build_tag;
  u32 subsystem_mask;
  u32 data_size;
  u8 const* data;
};

// Snapshots copy the state mirrors, not the large buffer regions. The store is
// bounded to DEBUG_SNAPSHOT_SLOTS per DebugState.
bool debug_state_snapshot_save(DebugState* state, u32 slot, u32 subsystem_mask);
DebugSnapshot const* debug_state_snapshot_get(DebugState* state, u32 slot);

struct DebugDiffView {
  char path[DEBUG_FIELD_PATH_MAX];
  u16 path_len;
  DebugSubsystem subsystem;
  DebugValueType type;
  u32 offset;
  u32 size;
  u32 count;
  u8 const* before;
  u8 const* after;
};

using DebugDiffVisitor = void (*)(void* ctx, DebugDiffView const& view);

// Returns false when the snapshots have different schema/build tags or masks.
bool debug_state_diff(DebugSnapshot const* before, DebugSnapshot const* after,
                      DebugDiffVisitor visitor, void* ctx);

Str debug_subsystem_name(DebugSubsystem subsystem);
bool debug_subsystem_from_name(Str name, DebugSubsystem* out);
DebugStructDesc const*
debug_state_struct_for_subsystem(DebugSubsystem subsystem);
u32 debug_state_struct_count();
DebugStructDesc const* debug_state_struct_at(u32 index);

u32 debug_state_schema_version();
u32 debug_state_build_tag();
