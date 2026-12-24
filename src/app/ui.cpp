#include "ui.h"

#include <cstdio>
#include <imgui.h>

struct Ui {
  bool about_open;
  bool settings_open;
  int settings_page; // active Settings category, 0 = Video
  int window_size_current =
      -1; // last Window Size dropdown choice, display-only state
};

static constexpr f32 UI_FONT_SIZE = 16.0f;
static constexpr f32 UI_DEFAULT_FONT_SIZE = 13.0f;
static constexpr f32 DIALOG_TITLE_SCALE = 1.6f;
static constexpr f32 DIALOG_CLOSE_WIDTH = 90.0f;
static constexpr f32 ABOUT_ACTION_COLUMN_WIDTH = 150.0f;
static constexpr f32 ABOUT_WRAP_WIDTH = 320.0f;
static constexpr f32 TOGGLE_PILL_WIDTH = 34.0f;
static constexpr f32 TOGGLE_PILL_HEIGHT = 18.0f;
static constexpr f32 ROW_CONTROL_WIDTH = 150.0f;
static constexpr u32 WINDOW_SCALE_MAX = 8;
static constexpr u32 DEFAULT_WINDOW_SCALE = 2;
static constexpr u32 UI_CONTROLLER_PORT_COUNT = 2;
static constexpr iz PATH_ELLIPSIS_LEN = 3;

static ImFont* ui_try_fonts(char const* const* paths, iz count, f32 size) {
  for (iz i = 0; i < count; i++) {
    if (!file_exists(str_from_cstr(paths[i]))) {
      continue;
    }
    if (ImFont* font =
            ImGui::GetIO().Fonts->AddFontFromFileTTF(paths[i], size)) {
      return font;
    }
  }
  return nullptr;
}

static ImFont* g_semibold_font = nullptr;

// Lucide icons merged into the interface font. Codepoints come from
// lucide-static 1.96.0 font/lucide.css (ISC license).
static char const* const ICON_LUCIDE_VOLUME_2 = "\xEE\x86\xAB";
static char const* const ICON_LUCIDE_VOLUME_X = "\xEE\x86\xAC";
static char const* const ICON_LUCIDE_X = "\xEE\x86\xB2";

void ui_load_fonts(Arena* arena, f32 scale) {
  if (scale < 1.0f) {
    scale = 1.0f;
  }
  // Style metrics and the font base size both follow the display scale, so a
  // 4K window gets proportionally larger text rather than 16 px on a huge
  // desktop.
  ImGui::GetStyle().ScaleAllSizes(scale);
  ImGui::GetStyle().FontScaleMain = scale;

  // Interface: the bundled Inter, then a system sans, then ImGui's default.
  static char const* const ui_fallbacks[] = {
#ifdef _WIN32
      "C:/Windows/Fonts/segoeui.ttf",
#else
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
      "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
#endif
  };

  ImFont* ui_font = nullptr;
  Str directory;
  if (arena && os_executable_dir(arena, &directory)) {
    Str bundled =
        str_join(arena, directory, str_from_cstr("fonts/Inter-Regular.ttf"));
    if (file_exists(bundled)) {
      ui_font = ImGui::GetIO().Fonts->AddFontFromFileTTF(
          str_to_cstr(arena, bundled), UI_FONT_SIZE);
    }
  }
  if (!ui_font) {
    ui_font = ui_try_fonts(ui_fallbacks,
                           (iz)(sizeof(ui_fallbacks) / sizeof(ui_fallbacks[0])),
                           UI_FONT_SIZE);
  }
  if (!ui_font) {
    ImFontConfig config{};
    config.SizePixels = UI_DEFAULT_FONT_SIZE;
    (void)ImGui::GetIO().Fonts->AddFontDefault(&config);
  }

  bool const have_directory = directory.len > 0;
  // Merge the bundled Lucide icon font into the interface face so icon
  // buttons can render a glyph from the same ImGui text pipeline.
  if (have_directory) {
    Str icons =
        str_join(arena, directory, str_from_cstr("fonts/Lucide.ttf"));
    if (file_exists(icons)) {
      static ImWchar const icon_ranges[] = {0xE000, 0xF8FF, 0};
      ImFontConfig config{};
      config.MergeMode = true;
      config.GlyphRanges = icon_ranges;
      (void)ImGui::GetIO().Fonts->AddFontFromFileTTF(
          str_to_cstr(arena, icons), UI_FONT_SIZE, &config, icon_ranges);
    }
  }

  // SemiBold is used for the dialog headings. It is optional: without the
  // file, titles fall back to the interface face.
  g_semibold_font = nullptr;
  if (have_directory) {
    Str semibold =
        str_join(arena, directory, str_from_cstr("fonts/Inter-SemiBold.ttf"));
    if (file_exists(semibold)) {
      g_semibold_font = ImGui::GetIO().Fonts->AddFontFromFileTTF(
          str_to_cstr(arena, semibold), UI_FONT_SIZE);
    }
  }
}

Ui* ui_create(Arena* arena) { return push_struct(arena, Ui); }

void ui_destroy(Ui*) {}

void ui_apply_style() {
  ImGuiStyle& style = ImGui::GetStyle();

  // Plain charcoal surfaces with a saturated blue accent, closer to a modern
  // tool panel than to ImGui's default theme.
  ImVec4* c = style.Colors;
  // Neutral charcoal surfaces: every channel of a grey is identical, so the
  // only colour in the theme is the accent.
  c[ImGuiCol_Text] = ImVec4(0.90f, 0.90f, 0.90f, 1.00f);
  c[ImGuiCol_TextDisabled] = ImVec4(0.50f, 0.50f, 0.50f, 1.00f);
  c[ImGuiCol_WindowBg] = ImVec4(0.09f, 0.09f, 0.09f, 1.00f);
  c[ImGuiCol_ChildBg] = ImVec4(0.075f, 0.075f, 0.075f, 1.00f);
  c[ImGuiCol_PopupBg] = ImVec4(0.12f, 0.12f, 0.12f, 0.98f);
  c[ImGuiCol_Border] = ImVec4(0.21f, 0.21f, 0.21f, 0.85f);
  c[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
  c[ImGuiCol_FrameBg] = ImVec4(0.15f, 0.15f, 0.15f, 1.00f);
  c[ImGuiCol_FrameBgHovered] = ImVec4(0.195f, 0.195f, 0.195f, 1.00f);
  c[ImGuiCol_FrameBgActive] = ImVec4(0.24f, 0.24f, 0.24f, 1.00f);
  c[ImGuiCol_TitleBg] = ImVec4(0.095f, 0.095f, 0.095f, 1.00f);
  c[ImGuiCol_TitleBgActive] = ImVec4(0.12f, 0.12f, 0.12f, 1.00f);
  c[ImGuiCol_TitleBgCollapsed] = ImVec4(0.095f, 0.095f, 0.095f, 1.00f);
  c[ImGuiCol_MenuBarBg] = ImVec4(0.105f, 0.105f, 0.105f, 1.00f);
  c[ImGuiCol_ScrollbarBg] = ImVec4(0.075f, 0.075f, 0.075f, 1.00f);
  c[ImGuiCol_ScrollbarGrab] = ImVec4(0.28f, 0.28f, 0.28f, 1.00f);
  c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.34f, 0.34f, 0.34f, 1.00f);
  c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.40f, 0.40f, 0.40f, 1.00f);
  c[ImGuiCol_CheckMark] = ImVec4(0.050f, 0.510f, 0.950f, 1.00f);
  c[ImGuiCol_SliderGrab] = ImVec4(0.000f, 0.439f, 0.878f, 1.00f);
  c[ImGuiCol_SliderGrabActive] = ImVec4(0.160f, 0.580f, 1.00f, 1.00f);
  c[ImGuiCol_Button] = ImVec4(0.175f, 0.175f, 0.175f, 1.00f);
  c[ImGuiCol_ButtonHovered] = ImVec4(0.22f, 0.22f, 0.22f, 1.00f);
  c[ImGuiCol_ButtonActive] = ImVec4(0.27f, 0.27f, 0.27f, 1.00f);
  c[ImGuiCol_Header] = ImVec4(0.22f, 0.22f, 0.22f, 1.00f);
  c[ImGuiCol_HeaderHovered] = ImVec4(0.26f, 0.26f, 0.26f, 1.00f);
  c[ImGuiCol_HeaderActive] = ImVec4(0.30f, 0.30f, 0.30f, 1.00f);
  c[ImGuiCol_Separator] = ImVec4(0.21f, 0.21f, 0.21f, 1.00f);
  c[ImGuiCol_SeparatorHovered] = ImVec4(0.000f, 0.439f, 0.878f, 1.00f);
  c[ImGuiCol_SeparatorActive] = ImVec4(0.160f, 0.580f, 1.00f, 1.00f);
  c[ImGuiCol_ResizeGrip] = ImVec4(0.30f, 0.30f, 0.30f, 0.60f);
  c[ImGuiCol_ResizeGripHovered] = ImVec4(0.000f, 0.439f, 0.878f, 0.80f);
  c[ImGuiCol_ResizeGripActive] = ImVec4(0.160f, 0.580f, 1.00f, 0.90f);
  c[ImGuiCol_TableHeaderBg] = ImVec4(0.14f, 0.14f, 0.14f, 1.00f);
  c[ImGuiCol_TableBorderStrong] = ImVec4(0.21f, 0.21f, 0.21f, 1.00f);
  c[ImGuiCol_TableBorderLight] = ImVec4(0.185f, 0.185f, 0.185f, 1.00f);
  c[ImGuiCol_TableRowBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
  c[ImGuiCol_TableRowBgAlt] = ImVec4(1.00f, 1.00f, 1.00f, 0.02f);
  c[ImGuiCol_TextLink] = ImVec4(0.220f, 0.650f, 1.00f, 1.00f);
  c[ImGuiCol_TextSelectedBg] = ImVec4(0.000f, 0.439f, 0.878f, 0.35f);
  c[ImGuiCol_NavCursor] = ImVec4(0.000f, 0.439f, 0.878f, 1.00f);
  c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.45f);

  // Subtle 2 px corners everywhere: enough to soften edges without the
  // pill-shaped look of the old theme.
  style.WindowRounding = 2.0f;
  style.ChildRounding = 2.0f;
  style.FrameRounding = 2.0f;
  style.PopupRounding = 2.0f;
  style.ScrollbarRounding = 2.0f;
  style.GrabRounding = 2.0f;
  style.TabRounding = 2.0f;
  // Hover highlights in menus and lists sit inside their row instead of
  // filling it edge to edge.
  style.MenuItemRounding = 2.0f;
  style.SelectableRounding = 2.0f;
  style.WindowBorderSize = 1.0f;
  style.FrameBorderSize = 0.0f;
  style.PopupBorderSize = 1.0f;
  style.WindowPadding = ImVec2(12.0f, 10.0f);
  style.FramePadding = ImVec2(8.0f, 4.0f);
  style.ItemSpacing = ImVec2(8.0f, 8.0f);
  style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
  style.CellPadding = ImVec2(6.0f, 4.0f);
}

static void text(Str s, char const* fallback) {
  if (s.len > 0) {
    ImGui::TextUnformatted(s.data, s.data + s.len);
  } else {
    ImGui::TextUnformatted(fallback);
  }
}

static bool media_ready(UiMedia const& media) {
  return media.bios.len > 0 && (media.disc.len > 0 || media.exe.len > 0);
}

static ImWchar first_codepoint(char const* text) {
  u8 const* p = (u8 const*)text;
  if (!p || p[0] == 0) {
    return 0;
  }
  if (p[0] < 0x80) {
    return p[0];
  }
  if ((p[0] & 0xE0) == 0xC0 && p[1]) {
    return (ImWchar)(((p[0] & 0x1F) << 6) | (p[1] & 0x3F));
  }
  if ((p[0] & 0xF0) == 0xE0 && p[1] && p[2]) {
    return (ImWchar)(((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) |
                     (p[2] & 0x3F));
  }
  return 0;
}

static f32 round_to_pixel(f32 value) { return (f32)(int)(value + 0.5f); }

// A square icon button: a hidden-label Button keeps hover/active/nav behavior
// while the Lucide glyph is centered from the merged icon font. Lucide icons
// are designed in a centered em square, so align that em center rather than
// the glyph's padded raster bounds.
static bool icon_button(char const* id, char const* icon, ImVec2 size,
                        ImU32 color) {
  ImGui::PushID(id);
  bool pressed = ImGui::Button("##icon", size);
  ImGui::PopID();
  ImVec2 min = ImGui::GetItemRectMin();
  ImVec2 max = ImGui::GetItemRectMax();
  ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);

  ImFontBaked* baked = ImGui::GetFontBaked();
  ImFontGlyph* glyph =
      baked ? baked->FindGlyph(first_codepoint(icon)) : nullptr;
  ImVec2 pos;
  if (glyph && glyph->Visible) {
    f32 half = glyph->AdvanceX * 0.5f;
    f32 ascent = (f32)(int)(baked->Ascent + 0.5f);
    pos = ImVec2(center.x - half, center.y - (ascent - half));
  } else {
    ImVec2 icon_size = ImGui::CalcTextSize(icon);
    pos = ImVec2(center.x - icon_size.x * 0.5f,
                 center.y - icon_size.y * 0.5f);
  }
  // AddText truncates positions; round to the nearest pixel so centering does
  // not bias the glyph up/left by up to one pixel.
  pos.x = round_to_pixel(pos.x);
  pos.y = round_to_pixel(pos.y);
  ImGui::GetWindowDrawList()->AddText(pos, color, icon);
  return pressed;
}

static f32 status_bar_height() {
  return ImGui::GetFrameHeight() + ImGui::GetStyle().WindowPadding.y;
}

static f32 ui_style_scale() {
  f32 scale = ImGui::GetStyle().FontScaleMain;
  return scale < 1.0f ? 1.0f : scale;
}

static void dialog_close_button() {
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                       ImGui::GetContentRegionAvail().x - DIALOG_CLOSE_WIDTH);
  if (ImGui::Button("Close", ImVec2(DIALOG_CLOSE_WIDTH, 0.0f))) {
    ImGui::CloseCurrentPopup();
  }
}

// One launcher row: label, current value, and a Select button, plus a red
// remove (X) button once a value is attached. Each row pushes its label as an
// ID so the three rows do not share widget IDs.
static void media_row(char const* label, Str value, bool* open, bool* remove) {
  ImGui::PushID(label);
  ImGui::TableNextRow();
  ImGui::TableNextColumn();
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(label);
  ImGui::TableNextColumn();
  text(value, "(none)");
  ImGui::TableNextColumn();
  *open = ImGui::Button("Select...");
  if (value.len > 0) {
    ImGui::SameLine();
    ImU32 remove_color =
        ImGui::GetColorU32(ImVec4(0.94f, 0.36f, 0.38f, 1.0f));
    *remove = icon_button("remove", ICON_LUCIDE_X,
                          ImVec2(ImGui::GetFrameHeight(), 0.0f),
                          remove_color);
  }
  ImGui::PopID();
}

// A pill toggle: a fully rounded track with a circular knob. `on` moves the
// knob to the right and switches the track to the accent colour.
static void draw_pill(ImDrawList* draw, ImVec2 pos, f32 width, f32 height,
                      bool on, bool enabled) {
  f32 radius = height * 0.5f;
  ImU32 track;
  if (!enabled) {
    track = on ? IM_COL32(24, 58, 104, 150) : IM_COL32(56, 56, 58, 150);
  } else if (on) {
    track = IM_COL32(0, 112, 224, 255);
  } else {
    track = IM_COL32(72, 72, 74, 255);
  }
  draw->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height), track,
                      radius);

  f32 knob_radius = radius - 2.0f;
  f32 knob_x = on ? pos.x + width - radius : pos.x + radius;
  ImU32 knob =
      enabled ? IM_COL32(245, 245, 247, 255) : IM_COL32(175, 175, 178, 200);
  draw->AddCircleFilled(ImVec2(knob_x, pos.y + radius), knob_radius, knob);
}

// A settings row with a label on the left and a pill switch on the right. Only
// the pill itself toggles the value; the label is plain text.
static bool toggle_item(char const* label, bool* value, bool locked) {
  bool changed = false;
  ImGui::PushID(label);

  f32 available = ImGui::GetContentRegionAvail().x;
  f32 height = ImGui::GetTextLineHeight() + 6.0f;
  // Request at least the label plus the pill, so an auto-sized popup menu
  // widens to fit the row instead of letting the pill draw over the label.
  // In a wider window the pill right-aligns via `available` below.
  f32 row_width = ImGui::CalcTextSize(label).x + TOGGLE_PILL_WIDTH + 24.0f;
  ImVec2 start = ImGui::GetCursorScreenPos();

  // The label and the controlled right edge line up with begin_control_row's
  // text and widget columns.
  ImDrawList* draw = ImGui::GetWindowDrawList();
  f32 text_y = start.y + (height - ImGui::GetTextLineHeight()) * 0.5f;
  draw->AddText(
      ImVec2(start.x, text_y),
      ImGui::GetColorU32(locked ? ImGuiCol_TextDisabled : ImGuiCol_Text),
      label);

  ImVec2 pill(start.x + available - TOGGLE_PILL_WIDTH,
              start.y + (height - TOGGLE_PILL_HEIGHT) * 0.5f);
  ImGui::SetCursorScreenPos(pill);
  if (locked) {
    ImGui::BeginDisabled();
  }
  if (ImGui::InvisibleButton("##pill",
                             ImVec2(TOGGLE_PILL_WIDTH, TOGGLE_PILL_HEIGHT))) {
    *value = !*value;
    changed = true;
  }
  if (!locked && ImGui::IsItemHovered()) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  }
  if (locked) {
    ImGui::EndDisabled();
  }
  draw_pill(draw, pill, TOGGLE_PILL_WIDTH, TOGGLE_PILL_HEIGHT, *value,
            !locked);

  ImGui::SetCursorScreenPos(start);
  ImGui::Dummy(ImVec2(row_width, height));
  ImGui::PopID();
  return changed;
}

// A settings row with its label on the left and the control on the right, the
// same shape as the pill toggles. ImGui's own Combo()/SliderInt() put the label
// after the widget, which looks wrong in these rows.
static void begin_control_row_width(char const* label, f32 width) {
  ImGui::PushID(label);
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(label);
  ImGui::SameLine();
  float offset = ImGui::GetContentRegionAvail().x - width;
  if (offset > 0.0f) {
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset);
  }
}

static void begin_control_row(char const* label) {
  begin_control_row_width(label, ROW_CONTROL_WIDTH);
}

static void end_control_row() { ImGui::PopID(); }

static bool combo_row(char const* label, int* current, char const* const* items,
                      int count, bool locked) {
  begin_control_row(label);
  ImGui::SetNextItemWidth(ROW_CONTROL_WIDTH);
  if (locked) {
    ImGui::BeginDisabled();
  }
  bool changed = ImGui::Combo("##value", current, items, count);
  if (locked) {
    ImGui::EndDisabled();
  }
  end_control_row();
  return changed;
}

static bool slider_row(char const* label, int* value, int minimum, int maximum,
                       char const* format) {
  begin_control_row(label);
  ImGui::SetNextItemWidth(ROW_CONTROL_WIDTH);
  bool changed = ImGui::SliderInt("##value", value, minimum, maximum, format);
  end_control_row();
  return changed;
}

static bool volume_item(u32* volume) {
  int value = (int)*volume;
  bool changed = slider_row("Volume", &value, 0, 100, "%d%%");
  if (changed) {
    *volume = (u32)value;
  }
  return changed;
}

static bool region_item(ConsoleRegion* region, bool* region_set, bool locked) {
  static char const* const items[] = {"Auto", "America", "Europe", "Japan"};
  int current = 0;
  if (*region_set) {
    current = 1 + (int)*region;
  }
  bool changed = combo_row("Region", &current, items, (int)countof(items),
                           locked);
  if (changed) {
    *region_set = current != 0;
    if (current > 0) {
      *region = (ConsoleRegion)(current - 1);
    }
  }
  return changed;
}

static bool jit_item(JitMode* mode, bool locked) {
  static char const* const items[] = {"Off", "On", "Auto"};
  int current = 2;
  if (*mode == JitMode::Off) {
    current = 0;
  } else if (*mode == JitMode::On) {
    current = 1;
  }
  bool changed = combo_row("JIT", &current, items, (int)countof(items), locked);
  if (changed) {
    *mode = current == 0 ? JitMode::Off
                         : (current == 1 ? JitMode::On : JitMode::Auto);
  }
  return changed;
}

static bool fastmem_item(FastmemMode* mode, bool locked) {
  static char const* const items[] = {"Off", "On", "Auto"};
  int current = 2;
  if (*mode == FastmemMode::Off) {
    current = 0;
  } else if (*mode == FastmemMode::On) {
    current = 1;
  }
  bool changed = combo_row("Fastmem", &current, items, (int)countof(items),
                           locked);
  if (changed) {
    *mode = current == 0 ? FastmemMode::Off
                         : (current == 1 ? FastmemMode::On : FastmemMode::Auto);
  }
  return changed;
}

// The Window Size dropdown, shaped like the Region/JIT rows below it in the
// menus. Unlike those it edits no setting: `current` is display-only state
// (seeded from the startup scale) and a change writes the one-shot resize
// request instead.
static void window_size_item(int* current, s32* request) {
  static char const* const items[] = {"Fit desktop", "1x", "2x", "3x", "4x",
                                      "5x",          "6x", "7x", "8x"};
  static_assert(countof(items) == WINDOW_SCALE_MAX + 1);
  if (combo_row("Window Size", current, items, (int)countof(items), false)) {
    *request = *current;
  }
}

static void about_key_row(char const* action, char const* keys) {
  ImGui::TableNextRow();
  ImGui::TableNextColumn();
  ImGui::TextUnformatted(action);
  ImGui::TableNextColumn();
  ImGui::TextDisabled("%s", keys);
}

static void draw_about(Ui* ui) {
  if (ui->about_open) {
    ImGui::OpenPopup("About SlopStation");
    ui->about_open = false;
  }
  // No ImGui title bar: the heading is drawn at a larger size instead, which
  // is the only way to size a popup title independently of its body.
  if (!ImGui::BeginPopupModal("About SlopStation", nullptr,
                              ImGuiWindowFlags_AlwaysAutoResize |
                                  ImGuiWindowFlags_NoTitleBar)) {
    return;
  }

  f32 base_size = ImGui::GetStyle().FontSizeBase;
  ImGui::PushFont(g_semibold_font, base_size * DIALOG_TITLE_SCALE);
  ImGui::TextUnformatted("SlopStation");
  ImGui::PopFont();
  ImGui::TextDisabled("PlayStation 1 emulator");

  ImGui::Spacing();
  ImGui::SeparatorText("Controls");
  if (ImGui::BeginTable("about-keys", 2, ImGuiTableFlags_SizingFixedFit)) {
    ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed,
                            ABOUT_ACTION_COLUMN_WIDTH);
    ImGui::TableSetupColumn("Keys");
    about_key_row("D-pad", "Arrow keys");
    about_key_row("Cross / Square", "X / Z");
    about_key_row("Circle / Triangle", "C / V");
    about_key_row("Start / Select", "Return / Backspace");
    about_key_row("L1 / R1", "Q / E");
    about_key_row("L2 / R2", "1 / 3");
    about_key_row("Fullscreen", "F11");
    about_key_row("Window size", "Ctrl + / Ctrl -");
    ImGui::EndTable();
  }

  ImGui::Spacing();
  ImGui::SeparatorText("Media");
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ABOUT_WRAP_WIDTH);
  ImGui::TextUnformatted(
      "Disc, BIOS and PS-EXE files can be dropped onto the window");
  ImGui::PopTextWrapPos();

  ImGui::Spacing();
  ImGui::Separator();
  ImGui::TextLinkOpenURL("github.com/elias-ka/SlopStation",
                         "https://github.com/elias-ka/SlopStation");

  ImGui::Spacing();
  dialog_close_button();
  ImGui::EndPopup();
}

// Writes a display label for a path into a stack buffer: the tail of the path,
// at most `max_chars` chars cut at a separator, prefixed with "..." when
// truncated. Full paths run to ~110 chars, which made the Recent menu wider
// than the space beside its parent menu, so ImGui opened it below instead of
// to the side. Callers show the full path in a hover tooltip.
static void path_short_label(Str path, char* out, iz out_capacity,
                             iz max_chars) {
  if (!out || out_capacity <= 0) {
    return;
  }
  out[0] = '\0';
  if (!path.data || path.len <= 0) {
    return;
  }
  iz start = 0;
  bool const truncated = path.len > max_chars;
  if (truncated) {
    start = path.len - max_chars;
    while (start < path.len && path.data[start] != '\\' &&
           path.data[start] != '/') {
      start++;
    }
    if (start >= path.len) {
      start = path.len - (max_chars - PATH_ELLIPSIS_LEN);
    }
  }
  iz written = 0;
  if (truncated) {
    for (iz i = 0; i < PATH_ELLIPSIS_LEN && written < out_capacity - 1; i++) {
      out[written++] = '.';
    }
  }
  iz copy = path.len - start;
  iz const room = out_capacity - 1 - written;
  if (copy > room) {
    copy = room;
  }
  if (copy > 0) {
    mem_copy(out + written, path.data + start, copy);
  }
  out[written + copy] = '\0';
}

static void draw_launcher(UiModel const& model, UiCommand* command) {
  UiMedia const& media = model.media;
  ImGuiViewport* viewport = ImGui::GetMainViewport();
  f32 launcher_height = viewport->WorkSize.y - status_bar_height();
  if (launcher_height < 1.0f) {
    launcher_height = 1.0f;
  }
  ImGui::SetNextWindowPos(viewport->WorkPos);
  ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x, launcher_height));

  ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus;
  if (!ImGui::Begin("SlopStation##launcher", nullptr, flags)) {
    ImGui::End();
    return;
  }

  if (ImGui::BeginTable("media", 3,
                        ImGuiTableFlags_SizingStretchProp |
                            ImGuiTableFlags_RowBg)) {
    ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthFixed, 110.0f);
    ImGui::TableSetupColumn("Path", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 140.0f);
    media_row("BIOS", media.bios, &command->open_bios, &command->remove_bios);
    media_row("Disc", media.disc, &command->open_disc, &command->remove_disc);
    media_row("Executable", media.exe, &command->open_exe,
              &command->remove_exe);
    ImGui::EndTable();
  }

  BiosFileList const* local_bios = model.local_bios;
  if (local_bios && local_bios->count > 0) {
    ImGui::Spacing();
    ImGui::SeparatorText("BIOS beside executable");
    for (u32 i = 0; i < local_bios->count; i++) {
      BiosFile const& entry = local_bios->entries[i];
      ImGui::PushID((int)i);
      char label[1024];
      std::snprintf(label, sizeof(label), "%.*s", (int)entry.name.len,
                    entry.name.data);
      bool selected = str_compare(media.bios, entry.path) == 0;
      if (ImGui::Selectable(label, selected)) {
        command->choose_local_bios = (s32)i;
      }
      if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%.*s", (int)entry.path.len, entry.path.data);
      }
      ImGui::PopID();
    }
  }

  if (media.status.len > 0) {
    ImGui::Spacing();
    ImGui::TextUnformatted(media.status.data,
                           media.status.data + media.status.len);
  }

  RecentMedia const* recent = model.recent;
  if (recent && recent->count > 0) {
    ImGui::Spacing();
    ImGui::SeparatorText("Recent");
    for (u32 i = 0; i < recent->count; i++) {
      ImGui::PushID((int)i);
      char label[64];
      path_short_label(recent->paths[i], label, (iz)sizeof(label), 48);
      if (ImGui::Selectable(label, false, 0, ImVec2(0.0f, 0.0f))) {
        command->open_recent = (s32)i;
      }
      if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%.*s", (int)recent->paths[i].len,
                          recent->paths[i].data);
      }
      ImGui::PopID();
    }
  }

  ImGui::Spacing();
  ImGui::Separator();
  ImGui::Spacing();

  bool ready = media_ready(media);
  if (!ready) {
    ImGui::BeginDisabled();
  }
  command->boot = ImGui::Button("Boot", ImVec2(120.0f, 0.0f));
  if (!ready) {
    ImGui::EndDisabled();
  }

  ImGui::End();
}

static void draw_status_bar(UiModel const& model, UiCommand* command) {
  Options* options = model.options;
  ImGuiViewport* viewport = ImGui::GetMainViewport();
  ImGuiStyle const& style = ImGui::GetStyle();
  f32 height = status_bar_height();
  ImGui::SetNextWindowPos(
      ImVec2(viewport->Pos.x, viewport->Pos.y + viewport->Size.y - height));
  ImGui::SetNextWindowSize(ImVec2(viewport->Size.x, height));
  ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
  ImGui::PushStyleVar(
      ImGuiStyleVar_WindowPadding,
      ImVec2(style.WindowPadding.x, style.WindowPadding.y * 0.5f));
  if (ImGui::Begin("##status-bar", nullptr, flags)) {
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%.1f fps", model.stats.fps);
    ImGui::SameLine();
    ImGui::TextDisabled("%.1f ms/frame", model.stats.frame_ms);
    ImGui::SameLine();
    ImGui::TextDisabled("audio %.0f ms", model.stats.audio_ms);

    f32 scale = ui_style_scale();
    f32 spacing = style.ItemSpacing.x;
    f32 button_size = ImGui::GetFrameHeight();
    f32 slider_width = 130.0f * scale;
    ImGui::SameLine();
    f32 available = ImGui::GetContentRegionAvail().x;
    f32 group_width = button_size + spacing + slider_width;
    if (available > group_width) {
      ImGui::SetCursorPosX(ImGui::GetCursorPosX() + available - group_width);
    } else if (available > button_size + spacing + 40.0f * scale) {
      slider_width = available - button_size - spacing;
    } else {
      slider_width = 40.0f * scale;
    }
    char const* icon =
        options->no_audio ? ICON_LUCIDE_VOLUME_X : ICON_LUCIDE_VOLUME_2;
    bool toggled = icon_button(
        "mute", icon, ImVec2(button_size, button_size),
        ImGui::GetColorU32(options->no_audio ? ImGuiCol_TextDisabled
                                             : ImGuiCol_Text));
    if (toggled) {
      options->no_audio = !options->no_audio;
      command->settings_changed = true;
    }
    ImGui::SameLine();
    int volume = (int)options->volume;
    ImGui::SetNextItemWidth(slider_width);
    if (ImGui::SliderInt("##status-volume", &volume, 0, 100, "%d%%")) {
      options->volume = (u32)volume;
      command->settings_changed = true;
    }
  }
  ImGui::End();
  ImGui::PopStyleVar();
}

static void request_controller_assign(UiCommand* command, u32 port,
                                      u32 device, bool detach) {
  command->controller_assign = true;
  command->controller_assign_port = (s32)port;
  command->controller_assign_device = device;
  command->controller_assign_detach = detach;
}

static void controller_port_row(UiControllers const* controllers, u32 port,
                                AppState state, UiCommand* command) {
  UiControllerPort const& port_state = controllers->ports[port];
  ImGui::PushID((int)port);
  char row_label[16];
  std::snprintf(row_label, sizeof(row_label), "Port %u", port + 1);

  char preview[128];
  if (port_state.has_device && port_state.name.len > 0) {
    std::snprintf(preview, sizeof(preview), "%.*s", (int)port_state.name.len,
                  port_state.name.data);
  } else {
    std::snprintf(preview, sizeof(preview), "None");
  }
  f32 combo_width = 220.0f;
  begin_control_row_width(row_label, combo_width);
  ImGui::SetNextItemWidth(combo_width);
  if (ImGui::BeginCombo("##assigned_controller", preview)) {
    if (ImGui::Selectable("None", !port_state.has_device)) {
      if (port_state.has_device) {
        request_controller_assign(command, port, 0, true);
      }
    }
    for (u32 i = 0; i < controllers->device_count; i++) {
      UiControllerDevice const& device = controllers->devices[i];
      bool selected = device.port == (s32)port;
      char suffix[24];
      if (device.port >= 0) {
        std::snprintf(suffix, sizeof(suffix), " (Port %d)", device.port + 1);
      } else {
        suffix[0] = '\0';
      }
      char label[176];
      std::snprintf(label, sizeof(label), "%.*s%s##controller_device_%u",
                    (int)device.name.len, device.name.data, suffix,
                    device.device);
      if (ImGui::Selectable(label, selected)) {
        request_controller_assign(command, port, device.device, false);
      }
    }
    ImGui::EndCombo();
  }
  end_control_row();

  char const* analog_label = port_state.mode_locked ? "Analog (locked)"
                                                     : "Analog";
  bool analog = port_state.analog;
  bool analog_disabled = !port_state.has_device || state != AppState::Running;
  if (toggle_item(analog_label, &analog, analog_disabled)) {
    command->controller_analog_request = true;
    command->controller_analog_port = (s32)port;
  }
  ImGui::PopID();
}

enum SettingsPage {
  SETTINGS_PAGE_VIDEO,
  SETTINGS_PAGE_AUDIO,
  SETTINGS_PAGE_EMULATION,
  SETTINGS_PAGE_MEMORY_CARDS,
  SETTINGS_PAGE_CONTROLLERS,
  SETTINGS_PAGE_COUNT,
};

static char const* const settings_page_names[SETTINGS_PAGE_COUNT] = {
    "Video", "Audio", "Emulation", "Memory Cards", "Controllers"};

static_assert(countof(settings_page_names) == SETTINGS_PAGE_COUNT);

// A toggle labelled by its enabled state but stored as an inverted `no_*`
// option.
static bool toggle_disabled_item(char const* label, bool* disabled,
                                 bool locked) {
  bool enabled = !*disabled;
  if (!toggle_item(label, &enabled, locked)) {
    return false;
  }
  *disabled = !enabled;
  return true;
}

static void settings_locked_note(bool locked) {
  if (locked) {
    ImGui::TextDisabled("Changes on this page apply on next boot.");
    ImGui::Spacing();
  }
}

static void settings_card_row(char const* label, Str path, bool* open) {
  ImGui::PushID(label);
  ImGui::TableNextRow();
  ImGui::TableNextColumn();
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(label);
  ImGui::TableNextColumn();
  ImGui::AlignTextToFramePadding();
  if (path.len > 0) {
    char short_path[64];
    path_short_label(path, short_path, (iz)sizeof(short_path), 32);
    ImGui::TextUnformatted(short_path);
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("%.*s", (int)path.len, path.data);
    }
  } else {
    ImGui::TextDisabled("(none)");
  }
  ImGui::TableNextColumn();
  *open = ImGui::Button("Select...");
  ImGui::PopID();
}

static void draw_settings_page(Ui* ui, UiModel const& model,
                               UiCommand* command) {
  Options* options = model.options;
  bool locked = model.settings_locked;
  switch ((SettingsPage)ui->settings_page) {
  case SETTINGS_PAGE_VIDEO:
    window_size_item(&ui->window_size_current,
                     &command->window_scale_request);
    command->settings_changed |=
        toggle_item("Fullscreen", &options->fullscreen, false);
    command->settings_changed |=
        toggle_item("VSync", &options->vsync, false);
    break;
  case SETTINGS_PAGE_AUDIO: {
    command->settings_changed |=
        toggle_disabled_item("Enabled", &options->no_audio, false);
    command->settings_changed |= volume_item(&options->volume);
    break;
  }
  case SETTINGS_PAGE_EMULATION:
    settings_locked_note(locked);
    command->settings_changed |=
        region_item(&options->region, &options->region_set, locked);
    command->settings_changed |= jit_item(&options->jit, locked);
    command->settings_changed |= fastmem_item(&options->fastmem, locked);
    command->settings_changed |=
        toggle_item("Fast boot", &options->fast_boot, locked);
    command->settings_changed |=
        toggle_disabled_item("Block cache", &options->no_cache, locked);
    break;
  case SETTINGS_PAGE_MEMORY_CARDS:
    settings_locked_note(locked);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding,
                        ImVec2(0.0f, ImGui::GetStyle().CellPadding.y));
    if (ImGui::BeginTable("settings-cards", 3,
                          ImGuiTableFlags_SizingStretchProp |
                              ImGuiTableFlags_RowBg)) {
      ImGui::TableSetupColumn("Slot", ImGuiTableColumnFlags_WidthFixed,
                              80.0f);
      ImGui::TableSetupColumn("Image", ImGuiTableColumnFlags_WidthStretch);
      ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 90.0f);
      settings_card_row("Card 1", options->card0, &command->open_card0);
      settings_card_row("Card 2", options->card1, &command->open_card1);
      ImGui::EndTable();
    }
    ImGui::PopStyleVar();
    break;
  case SETTINGS_PAGE_CONTROLLERS: {
    UiControllers const* controllers = model.controllers;
    if (!controllers) {
      ImGui::TextDisabled("Controller state unavailable");
      break;
    }
    for (u32 port = 0; port < UI_CONTROLLER_PORT_COUNT; port++) {
      if (port > 0) {
        ImGui::Separator();
      }
      controller_port_row(controllers, port, model.state, command);
    }
    ImGui::Spacing();
    ImGui::SeparatorText("Connected controllers");
    if (controllers->device_count == 0) {
      ImGui::TextDisabled("No controllers connected");
    } else if (ImGui::BeginTable("settings-connected", 2,
                                 ImGuiTableFlags_SizingStretchProp)) {
      ImGui::TableSetupColumn("Controller", ImGuiTableColumnFlags_WidthStretch);
      ImGui::TableSetupColumn("Assignment", ImGuiTableColumnFlags_WidthFixed,
                              100.0f);
      for (u32 i = 0; i < controllers->device_count; i++) {
        UiControllerDevice const& device = controllers->devices[i];
        ImGui::PushID((int)i);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        text(device.name, "(unnamed)");
        if (ImGui::IsItemHovered() && device.name.len > 0) {
          ImGui::SetTooltip("%.*s", (int)device.name.len, device.name.data);
        }
        ImGui::TableNextColumn();
        if (device.port >= 0) {
          ImGui::TextDisabled("Port %d", device.port + 1);
        } else {
          ImGui::TextDisabled("Unassigned");
        }
        ImGui::PopID();
      }
      ImGui::EndTable();
    }
    ImGui::Spacing();
    command->settings_changed |=
        toggle_item("Rumble", &options->rumble_enabled, false);
    break;
  }
  case SETTINGS_PAGE_COUNT:
    break;
  }
}

static void draw_settings(Ui* ui, UiModel const& model, UiCommand* command) {
  if (ui->settings_open) {
    ImGui::OpenPopup("Settings##dialog");
    ui->settings_open = false;
  }
  ImGuiViewport* viewport = ImGui::GetMainViewport();
  ImGui::SetNextWindowPos(
      ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
             viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
      ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
  f32 scale = ui_style_scale();
  ImGui::SetNextWindowSize(ImVec2(720.0f * scale, 460.0f * scale),
                           ImGuiCond_Appearing);
  if (!ImGui::BeginPopupModal("Settings##dialog", nullptr,
                              ImGuiWindowFlags_NoTitleBar |
                                  ImGuiWindowFlags_NoResize |
                                  ImGuiWindowFlags_NoSavedSettings)) {
    return;
  }

  f32 base_size = ImGui::GetStyle().FontSizeBase;
  ImGui::PushFont(g_semibold_font, base_size * DIALOG_TITLE_SCALE);
  ImGui::TextUnformatted("Settings");
  ImGui::PopFont();
  ImGui::Spacing();

  f32 footer_height =
      ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y * 2.0f;
  f32 body_height = ImGui::GetContentRegionAvail().y - footer_height;
  if (body_height < 120.0f) {
    body_height = 120.0f;
  }
  f32 nav_width = 170.0f * scale;
  f32 gap = ImGui::GetStyle().ItemSpacing.x;
  f32 content_width = ImGui::GetContentRegionAvail().x - nav_width - gap;
  if (content_width < 200.0f) {
    content_width = 200.0f;
  }

  if (ImGui::BeginChild("##settings-nav", ImVec2(nav_width, body_height),
                        ImGuiChildFlags_Borders)) {
    for (int i = 0; i < SETTINGS_PAGE_COUNT; i++) {
      bool active = ui->settings_page == i;
      if (active) {
        ImGui::PushStyleColor(ImGuiCol_Header,
                              ImVec4(0.02f, 0.34f, 0.66f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered,
                              ImVec4(0.04f, 0.41f, 0.77f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_HeaderActive,
                              ImVec4(0.08f, 0.48f, 0.88f, 1.0f));
      }
      if (ImGui::Selectable(settings_page_names[i], active)) {
        ui->settings_page = i;
      }
      if (active) {
        ImGui::PopStyleColor(3);
      }
    }
  }
  ImGui::EndChild();
  ImGui::SameLine();
  if (ImGui::BeginChild("##settings-content",
                        ImVec2(content_width, body_height),
                        ImGuiChildFlags_Borders)) {
    draw_settings_page(ui, model, command);
  }
  ImGui::EndChild();

  ImGui::Spacing();
  ImGui::TextDisabled("Changes are saved automatically");
  ImGui::SameLine();
  dialog_close_button();
  ImGui::EndPopup();
}

static void step_window_scale(Ui* ui, UiModel const& model,
                              UiCommand* command, s32 delta) {
  u32 current = model.window_scale_current > 0 ? model.window_scale_current : 1;
  u32 limit = model.window_scale_limit > 0 ? model.window_scale_limit
                                           : WINDOW_SCALE_MAX;
  if (limit > WINDOW_SCALE_MAX) {
    limit = WINDOW_SCALE_MAX;
  }
  if (current > limit) {
    current = limit;
  }
  s64 next = (s64)current + delta;
  if (next < 1) {
    next = 1;
  }
  if (next > (s64)limit) {
    next = (s64)limit;
  }
  ui->window_size_current = (int)next;
  if ((u32)next != current) {
    command->window_scale_request = (s32)next;
  }
}

void ui_frame(Ui* ui, UiModel const& model, UiCommand* command) {
  Options* options = model.options;

  if (ui->window_size_current < 0) {
    int initial = options ? (int)options->scale : (int)DEFAULT_WINDOW_SCALE;
    ui->window_size_current =
        initial < 0 ? 0 : (initial > (int)WINDOW_SCALE_MAX ? (int)WINDOW_SCALE_MAX
                                                           : initial);
  }

  if (ImGui::IsKeyPressed(ImGuiKey_F11, false)) {
    options->fullscreen = !options->fullscreen;
    command->settings_changed = true;
  }
  if (ImGui::GetIO().KeyCtrl) {
    if (ImGui::IsKeyPressed(ImGuiKey_Equal, false) ||
        ImGui::IsKeyPressed(ImGuiKey_KeypadAdd, false)) {
      step_window_scale(ui, model, command, 1);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Minus, false) ||
        ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract, false)) {
      step_window_scale(ui, model, command, -1);
    }
  }

  if (ImGui::BeginMainMenuBar()) {
    if (ImGui::BeginMenu("SlopStation")) {
      if (model.state == AppState::Launcher) {
        if (ImGui::MenuItem("Boot", nullptr, false, media_ready(model.media))) {
          command->boot = true;
        }
      } else {
        if (model.state == AppState::Paused) {
          if (ImGui::MenuItem("Resume")) {
            command->resume = true;
          }
        } else if (ImGui::MenuItem("Pause")) {
          command->pause = true;
        }
        if (ImGui::MenuItem("Reset")) {
          command->reset = true;
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Open Disc...")) {
          command->open_disc = true;
        }
        if (ImGui::MenuItem("Return to Launcher")) {
          command->return_to_launcher = true;
        }
      }
      ImGui::Separator();
      if (ImGui::MenuItem("Settings...")) {
        ui->settings_open = true;
      }
      ImGui::Separator();
      if (ImGui::MenuItem("Quit")) {
        command->quit = true;
      }
      ImGui::EndMenu();
    }

    if (ImGui::BeginMenu("Help")) {
      if (ImGui::MenuItem("About SlopStation")) {
        ui->about_open = true;
      }
      ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
  }

  if (model.state == AppState::Launcher) {
    draw_launcher(model, command);
  }
  draw_status_bar(model, command);
  draw_settings(ui, model, command);
  draw_about(ui);
}
