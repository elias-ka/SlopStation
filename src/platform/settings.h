#pragma once

#include "base.h"
#include "options.h"

// Media the shell remembers across runs, newest first. Views are arena-owned.
inline constexpr u32 SETTINGS_RECENT_LIMIT = 8;

struct RecentMedia {
  Str paths[SETTINGS_RECENT_LIMIT];
  u32 count;
};

// Loads `slopstation.ini` over `options` and `recent`.
//
// A missing file is not an error. A bad value keeps its default and appends a
// line to `warnings`, which the launcher shows; `warnings` is rebuilt in
// `arena`. Explicit command-line options are applied after this call and win.
void settings_load(Arena* arena, Str path, Options* options,
                   RecentMedia* recent, Str* warnings);

// Rewrites the file through `<path>.tmp` and replaces the original in one step.
// `error` receives a short reason on failure.
[[nodiscard]] bool settings_save(Arena* arena, Str path, Options const& options,
                                 RecentMedia const& recent, Str* error);

// Records `path` as the newest recent entry, removing an earlier duplicate and
// dropping the oldest past the cap.
void settings_recent_add(Arena* arena, RecentMedia* recent, Str path);

// `<executable dir>/slopstation.ini`. Empty when the directory cannot be
// determined.
Str settings_default_path(Arena* arena);
