// Windowed-shell precompiled header.
//
// SDL and ImGui are only used by the app target and are expensive to parse;
// keep them out of core/pch.h so device translation units do not rebuild when
// the shell changes. The target also precompiles core/pch.h, so this file only
// adds the shell headers.
#pragma once

#include <SDL3/SDL.h>

#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <cmath>
#include <string>
#include <vector>
