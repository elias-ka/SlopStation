#include "base.h"
#include "raster.h"
#include "test_support.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>

void test_raster_differential() {
  Arena* arena = arena_create(16 << 20);
  iz const vram_bytes = (iz)GPU_VRAM_PIXELS * (iz)sizeof(u16);
  iz const tag_bytes = (iz)GPU_VRAM_PIXELS * (iz)sizeof(u16);
  u16* ref_vram = push_array(arena, u16, GPU_VRAM_PIXELS);
  u16* cand_vram = push_array(arena, u16, GPU_VRAM_PIXELS);
  u16* ref_tags = push_array(arena, u16, GPU_VRAM_PIXELS);
  u16* cand_tags = push_array(arena, u16, GPU_VRAM_PIXELS);
  u32 rng = 0xC0FFEEu;
  for (iz i = 0; i < GPU_VRAM_PIXELS; i++) {
    u32 v = next_random32(&rng);
    // Keep a meaningful mix of transparent, alpha-tagged, and opaque texels.
    if ((v & 3u) == 0) {
      v = 0;
    }
    ref_vram[i] = (u16)v;
    ref_tags[i] = (u16)(i * 7u);
  }
  mem_copy(cand_vram, ref_vram, vram_bytes);
  mem_copy(cand_tags, ref_tags, tag_bytes);

  auto check_same = [&](char const* phase, u32 iteration) {
    if (memcmp(ref_vram, cand_vram, (iz)vram_bytes) == 0 &&
        memcmp(ref_tags, cand_tags, (iz)tag_bytes) == 0) {
      return;
    }
    iz pixel = 0;
    for (iz i = 0; i < GPU_VRAM_PIXELS; i++) {
      if (ref_vram[i] != cand_vram[i]) {
        pixel = i;
        break;
      }
    }
    std::println(stderr,
                 "FAIL: raster differential {} iteration {} pixel {} "
                 "ref {:04x} cand {:04x}",
                 phase, iteration, pixel, ref_vram[pixel], cand_vram[pixel]);
    std::abort();
  };

  for (u32 iteration = 0; iteration < 240; iteration++) {
    RasterState base{};
    base.tpage.value = next_random32(&rng);
    base.tpage.dither = next_random32(&rng) & 1u;
    base.tex_window.value = 0;
    if ((next_random32(&rng) & 3u) == 0) {
      base.tex_window.value = next_random32(&rng) & 0xFFFFu;
    }
    base.offset_x = (s32)(next_random32(&rng) % 41u) - 20;
    base.offset_y = (s32)(next_random32(&rng) % 41u) - 20;
    base.area_left = 0;
    base.area_top = 0;
    base.area_right = (s32)(next_random32(&rng) % 320u) + 1;
    base.area_bottom = (s32)(next_random32(&rng) % 280u) + 1;
    base.mask_set = (u8)(next_random32(&rng) & 1u);
    base.mask_check = (u8)(next_random32(&rng) & 1u);
    base.dfe = (u8)(next_random32(&rng) & 1u);
    base.interlace = (u8)(next_random32(&rng) & 3u);
    base.field_bit = (u8)(next_random32(&rng) & 1u);
    base.tag = (u16)next_random32(&rng);
    bool use_tags = (next_random32(&rng) & 1u) != 0;
    base.tags = use_tags ? ref_tags : nullptr;

    RasterPrim prim{};
    u32 kind = next_random32(&rng) % 10u;
    if (kind < 6) {
      prim.kind = PrimKind::Triangle;
      prim.count = 3;
    } else if (kind < 8) {
      prim.kind = PrimKind::Quad;
      prim.count = 4;
    } else {
      prim.kind = PrimKind::Rect;
      prim.count = 1;
    }
    prim.flags = (u16)(next_random32(&rng) & 0x3Fu);
    if (prim.kind == PrimKind::Rect) {
      prim.flags &= (u16)(PRIM_TEXTURED | PRIM_RAW | PRIM_SEMI | PRIM_FLIP_X |
                          PRIM_FLIP_Y);
      prim.size_x = (u16)(next_random32(&rng) % 64u);
      prim.size_y = (u16)(next_random32(&rng) % 64u);
    }
    prim.clut = (u16)next_random32(&rng);
    prim.tpage = (u16)next_random32(&rng);
    for (u32 i = 0; i < 4; i++) {
      prim.verts[i] = {
          (s32)(next_random32(&rng) % 360u) - 20,
          (s32)(next_random32(&rng) % 320u) - 20,
          (u8)next_random32(&rng),
          (u8)next_random32(&rng),
          (u8)next_random32(&rng),
          (u8)next_random32(&rng),
          (u8)next_random32(&rng),
      };
    }

    RasterState ref_state = base;
    ref_state.scalar_reference = 1;
    RasterState cand_state = base;
    cand_state.scalar_reference = 0;
    ref_state.tags = use_tags ? ref_tags : nullptr;
    cand_state.tags = use_tags ? cand_tags : nullptr;
    raster_draw(ref_vram, &ref_state, &prim);
    raster_draw(cand_vram, &cand_state, &prim);
    check_same("primitive", iteration);

    if ((iteration % 5u) == 0) {
      s32 x0 = (s32)(next_random32(&rng) % 400u) - 40;
      s32 y0 = (s32)(next_random32(&rng) % 320u) - 40;
      s32 x1 = x0 + (s32)(next_random32(&rng) % 401u) - 200;
      s32 y1 = y0 + (s32)(next_random32(&rng) % 301u) - 150;
      u32 c0 = next_random32(&rng);
      u32 c1 = next_random32(&rng);
      bool gouraud = (next_random32(&rng) & 1u) != 0;
      bool semi = (next_random32(&rng) & 1u) != 0;
      raster_draw_line(ref_vram, &ref_state, x0, y0, x1, y1, c0, c1, gouraud,
                       semi);
      raster_draw_line(cand_vram, &cand_state, x0, y0, x1, y1, c0, c1, gouraud,
                       semi);
      check_same("line", iteration);
    }
  }

  // Deterministic coverage of every specialized textured/Gouraud/semi/rect
  // path, including clipped edges, windows, dither phases, and source/
  // destination overlap. These run against the same scalar reference.
  RasterState structured{};
  structured.area_right = 319;
  structured.area_bottom = 239;
  auto draw_structured = [&](RasterPrim const& prim, RasterState const& state,
                             bool is_line, s32 x0 = 0, s32 y0 = 0, s32 x1 = 0,
                             s32 y1 = 0) {
    RasterState rs = state;
    RasterState cs = state;
    rs.scalar_reference = 1;
    cs.scalar_reference = 0;
    if (is_line) {
      raster_draw_line(ref_vram, &rs, x0, y0, x1, y1, 0x00123456u, 0x00C09878u,
                       true, true);
      raster_draw_line(cand_vram, &cs, x0, y0, x1, y1, 0x00123456u, 0x00C09878u,
                       true, true);
    } else {
      raster_draw(ref_vram, &rs, &prim);
      raster_draw(cand_vram, &cs, &prim);
    }
    check_same(is_line ? "structured line" : "structured primitive", 0);
  };

  for (u32 depth = 0; depth < 3; depth++) {
    for (u32 gouraud = 0; gouraud < 2; gouraud++) {
      for (u32 semi = 0; semi < 2; semi++) {
        for (u32 mode = 0; mode < 4; mode++) {
          RasterState st = structured;
          st.tpage.value = (depth << 7) | (mode << 5);
          st.tpage.dither = (u32)(gouraud ^ 1u);
          if ((depth + mode) & 1u) {
            st.tex_window.value = 0x00070003u; // mask x=3, mask y=0, offset
          }
          RasterPrim prim{};
          prim.kind = PrimKind::Triangle;
          prim.count = 3;
          prim.flags = (u16)(PRIM_TEXTURED | (gouraud ? PRIM_GOURAUD : 0) |
                             (semi ? PRIM_SEMI : 0));
          prim.clut = (u16)(256 << 6);
          prim.tpage = (u16)(mode << 5);
          prim.verts[0] = {-12, 4, 200, 100, 50, 0, 0};
          prim.verts[1] = {270, 4, 80, 220, 60, 255, 0};
          prim.verts[2] = {30, 248, 40, 180, 230, 0, 255};
          draw_structured(prim, st, false);
        }
      }
    }
  }
  for (u32 depth = 0; depth < 3; depth++) {
    for (u32 flip = 0; flip < 2; flip++) {
      RasterState st = structured;
      st.tpage.value = depth << 7;
      if (flip) {
        st.tex_window.value = 0x00030001u;
      }
      RasterPrim rect{};
      rect.kind = PrimKind::Rect;
      rect.count = 1;
      rect.flags =
          (u16)(PRIM_TEXTURED | (flip ? PRIM_SEMI : 0) |
                (flip ? PRIM_FLIP_X : 0) | (depth == 1 ? PRIM_RAW : 0));
      rect.clut = (u16)(256 << 6);
      rect.size_x = 73;
      rect.size_y = 41;
      rect.verts[0] = {-5, 7, 128, 128, 128, 3, 5};
      draw_structured(rect, st, false);
    }
  }
  RasterState dither_state = structured;
  dither_state.tpage.dither = 1;
  dither_state.mask_check = 1;
  dither_state.mask_set = 1;
  draw_structured(RasterPrim{}, dither_state, true, -15, 20, 300, 210);
  draw_structured(RasterPrim{}, dither_state, true, 300, 220, -10, -5);
  arena_destroy(arena);
}

void test_raster_arithmetic() {
  for (s32 den = 1; den <= 1024; den++) {
    for (s32 num = -2048; num <= 2048; num++) {
      s32 q;
      s32 rem;
      raster_test_floor_divmod(num, den, &q, &rem);
      s32 expected_q = num / den;
      s32 expected_rem = num % den;
      if (expected_rem < 0) {
        expected_rem += den;
        expected_q--;
      }
      check(q == expected_q && rem == expected_rem,
            "floor_divmod fast path matches reference");
    }
  }
  u32 rng = 0x1234567u;
  for (u32 i = 0; i < 20000; i++) {
    s32 den = (s32)(next_random32(&rng) % 1100000u) + 1;
    if ((next_random32(&rng) & 1u) != 0) {
      den = -den;
    }
    s64 range = (s64)1 << (next_random32(&rng) % 47u);
    u64 r = ((u64)next_random32(&rng) << 32) | (u64)next_random32(&rng);
    s64 num = (s64)(r % (u64)range) - (range >> 1);
    if ((next_random32(&rng) & 7u) == 0) {
      num = ((s64)(s32)next_random32(&rng)) * 256;
    }
    check(raster_test_exact_div(num, den) == num / (s64)den,
          "reciprocal division matches signed truncation");
  }
  for (u32 i = 0; i < 4000; i++) {
    s32 den = (s32)(next_random32(&rng) % 1000000u) + 1;
    s64 num = 0;
    switch (i & 3u) {
    case 0:
      num = (s64)(s32)next_random32(&rng);
      break;
    case 1:
      num = (s64)(s32)next_random32(&rng) * 511ll;
      break;
    case 2:
      num = (s64)((next_random32(&rng) & 0xFFFFFu) << 12) -
            (s64)((next_random32(&rng) & 0xFFFFFu) << 11);
      break;
    default:
      num = ((s64)next_random32(&rng) << 20) - ((s64)next_random32(&rng) << 19);
      break;
    }
    s32 q;
    s32 rem;
    raster_test_floor_divmod(num, den, &q, &rem);
    s64 expected_q = num / (s64)den;
    s64 expected_rem = num % (s64)den;
    if (expected_rem < 0) {
      expected_rem += den;
      expected_q--;
    }
    check(q == (s32)expected_q && rem == (s32)expected_rem,
          "floor_divmod matches 64-bit reference");
  }
  // Edge denominator magnitudes and extreme reachable gradients.
  s64 edge_nums[] = {0,
                     1,
                     -1,
                     255 * 256,
                     -255 * 256,
                     260000ll * 256,
                     -260000ll * 256,
                     (s64)1 << 46,
                     -((s64)1 << 46)};
  s32 edge_dens[] = {1, -1, 2, -2, 3, -3, 511, -511, 1048575, -1048575};
  for (s32 den : edge_dens) {
    for (s64 num : edge_nums) {
      check(raster_test_exact_div(num, den) == num / (s64)den,
            "reciprocal division matches edge inputs");
    }
  }
}
