#include "base.h"
#include "machine.h"
#include "test_support.h"

#include <cstdlib>
#include <cstring>
#include <print>

void test_mdec_registers() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  check(bus_read32(&machine->bus, MDEC_BASE + 4) == 0x80040000u,
        "mdec reset status");

  bus_write32(&machine->bus, MDEC_BASE, (1u << 29) | (2u << 27) | 6u);
  u32 status = bus_read32(&machine->bus, MDEC_BASE + 4);
  check(((status >> 25) & 3u) == 2u, "mdec depth reflected");
  check((status & 0xFFFFu) == 5u, "mdec remaining words");
  check((status & (1u << 29)) != 0, "mdec busy");

  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, MDEC_BASE, 0);
  }
  // The decode drains over guest cycles after the last parameter word.
  check((bus_read32(&machine->bus, MDEC_BASE + 4) & (1u << 29)) != 0,
        "mdec busy while draining");
  mdec_test_drain(machine);
  status = bus_read32(&machine->bus, MDEC_BASE + 4);
  check((status & (1u << 29)) == 0, "mdec not busy after the drain");

  arena_destroy(arena);
}

void test_mdec_flat_macroblock() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  mdec_load_tables(machine);

  u32 stream[6] = {
      0xFE000000u, 0xFE000000u, 0xFE0001FFu,
      0xFE0001FFu, 0xFE0001FFu, 0xFE0001FFu,
  };
  bus_write32(&machine->bus, MDEC_BASE, (1u << 29) | (2u << 27) | 6u);
  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, MDEC_BASE, stream[i]);
  }
  mdec_test_drain(machine);

  u32 status = bus_read32(&machine->bus, MDEC_BASE + 4);
  check((status & (1u << 31)) == 0, "mdec output available");

  u32 words[192];
  for (u32 i = 0; i < 192; i++) {
    words[i] = bus_read32(&machine->bus, MDEC_BASE);
  }
  u32 nonwhite = 0;
  for (u32 i = 0; i < 192; i++) {
    if (words[i] != 0xFFFFFFFFu) {
      nonwhite++;
    }
  }
  check(nonwhite == 0, "mdec flat 24bpp white");
  check((bus_read32(&machine->bus, MDEC_BASE + 4) & (1u << 31)) != 0,
        "mdec output empty after read");

  // 15bpp, unsigned, bit 15 set: each 16-bit pixel is FFFFh.
  bus_write32(&machine->bus, MDEC_BASE,
              (1u << 29) | (3u << 27) | (1u << 25) | 6u);
  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, MDEC_BASE, stream[i]);
  }
  mdec_test_drain(machine);
  bool white15 = true;
  u32 first15 = bus_read32(&machine->bus, MDEC_BASE);
  if (first15 != 0xFFFFFFFFu) {
    white15 = false;
  }
  for (u32 i = 1; i < 128; i++) {
    if (bus_read32(&machine->bus, MDEC_BASE) != 0xFFFFFFFFu) {
      white15 = false;
    }
  }
  check(white15, "mdec flat 15bpp white");

  // Chromatic flat macroblock: Cr DC only (256), Cb and Y zero. The result
  // is reddish (R high, B mid, G low), which pins the channel order: a
  // BGR packing would put the largest byte first instead of last.
  u32 const chroma_stream[6] = {
      0xFE000100u, 0xFE000000u, 0xFE000000u,
      0xFE000000u, 0xFE000000u, 0xFE000000u,
  };
  bus_write32(&machine->bus, MDEC_BASE, (1u << 29) | (2u << 27) | 6u);
  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, MDEC_BASE, chroma_stream[i]);
  }
  mdec_test_drain(machine);
  u32 const word24 = bus_read32(&machine->bus, MDEC_BASE);
  u32 const byte0 = word24 & 0xFFu;
  u32 const byte1 = (word24 >> 8) & 0xFFu;
  u32 const byte2 = (word24 >> 16) & 0xFFu;
  check(byte0 > byte2 && byte2 > byte1, "mdec 24bpp output order is RGB");

  bus_write32(&machine->bus, MDEC_BASE,
              (1u << 29) | (3u << 27) | (1u << 25) | 6u);
  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, MDEC_BASE, chroma_stream[i]);
  }
  mdec_test_drain(machine);
  u32 const pixel15 = bus_read32(&machine->bus, MDEC_BASE) & 0xFFFFu;
  check((pixel15 & 0x1Fu) > ((pixel15 >> 10) & 0x1Fu) &&
            (pixel15 & 0x8000u) != 0,
        "mdec 15bpp output order is RGB");

  arena_destroy(arena);
}
void test_mdec_golden_output() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  mdec_load_tables(machine);

  // Two macroblocks: a flat one and one with AC content in the luma blocks.
  // Chroma stays DC-only so a transform difference shows up as a matching
  // RGB difference, which lets the fast path be compared within one LSB.
  MdecTestStream stream{};
  mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  for (u32 i = 0; i < 4; i++) {
    mdec_test_block(&stream, 64, nullptr, nullptr, 0);
  }
  u32 const y1_indices[1] = {5};
  s32 const y1_values[1] = {48};
  u32 const y2_indices[2] = {3, 12};
  s32 const y2_values[2] = {24, -20};
  u32 const y3_indices[1] = {9};
  s32 const y3_values[1] = {-40};
  u32 const y4_indices[2] = {7, 20};
  s32 const y4_values[2] = {12, 8};
  mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  mdec_test_block(&stream, 32, y1_indices, y1_values, 1);
  mdec_test_block(&stream, -32, y2_indices, y2_values, 2);
  mdec_test_block(&stream, 16, y3_indices, y3_values, 1);
  mdec_test_block(&stream, 8, y4_indices, y4_values, 2);

  u8 direct24[2 * 192 * 4];
  u8 direct15[2 * 128 * 4];
  u8 fast24[2 * 192 * 4];

  // Direct matrix transform: the golden output pins the refactor.
  machine->mdec.scale_standard = false;
  mdec_test_run(machine, &stream, 2);
  mdec_test_read(machine, 2 * 192, direct24);
  check(mdec_test_hash(direct24, sizeof(direct24)) == 0x76F61D2Bu,
        "mdec 24bpp golden output");
  mdec_test_run(machine, &stream, 3);
  mdec_test_read(machine, 2 * 128, direct15);
  check(mdec_test_hash(direct15, sizeof(direct15)) == 0xF8909459u,
        "mdec 15bpp golden output");

  // Fast transform must agree within two LSB per channel.
  machine->mdec.scale_standard = true;
  mdec_test_run(machine, &stream, 2);
  mdec_test_read(machine, 2 * 192, fast24);
  u32 constexpr channel_byte[4] = {1, 1, 1, 0}; // 24bpp is R,G,B per pixel
  u32 worst = 0;
  for (u32 i = 0; i < sizeof(direct24); i++) {
    if (channel_byte[i % 4] == 0) {
      continue;
    }
    u32 const diff = (u32)std::abs((int)fast24[i] - (int)direct24[i]);
    if (diff > worst) {
      worst = diff;
    }
  }
  check(worst <= 2, "mdec fast idct within two LSB of the direct transform");

  arena_destroy(arena);
}

void test_mdec_incremental_decode() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  mdec_load_tables(machine);

  // Two flat macroblocks: distinct luma makes partial output observable.
  MdecTestStream stream{};
  for (u32 mb = 0; mb < 2; mb++) {
    mdec_test_block(&stream, 0, nullptr, nullptr, 0);
    mdec_test_block(&stream, 0, nullptr, nullptr, 0);
    for (u32 y = 0; y < 4; y++) {
      mdec_test_block(&stream, mb == 0 ? 0 : 16, nullptr, nullptr, 0);
    }
  }

  u32 words = (stream.count + 1u) / 2u;
  bus_write32(&machine->bus, MDEC_BASE,
              (1u << 29) | (2u << 27) | (1u << 25) | words);
  for (u32 i = 0; i < words; i++) {
    u32 lo = stream.halfwords[i * 2u];
    u32 hi =
        (i * 2u + 1u < stream.count) ? stream.halfwords[i * 2u + 1u] : 0xFE00u;
    bus_write32(&machine->bus, MDEC_BASE, lo | (hi << 16));
  }

  // The stream is complete, but no macroblock has decoded yet.
  u32 status = bus_read32(&machine->bus, MDEC_BASE + 4);
  check((status & (1u << 29)) != 0, "mdec busy after the last input word");
  check((status & (1u << 31)) != 0, "mdec output empty before decode cycles");
  check(machine->mdec.decoding, "mdec decode is draining");

  // One macroblock's worth of cycles produces the first macroblock only.
  mdec_step(&machine->mdec, MDEC_MB_CYCLES);
  status = bus_read32(&machine->bus, MDEC_BASE + 4);
  check((status & (1u << 31)) == 0, "mdec output available while still busy");
  check((status & (1u << 29)) != 0, "mdec still busy after one macroblock");
  u32 const first_pixel = bus_read32(&machine->bus, MDEC_BASE);
  check((first_pixel & 0xFFu) == 128u,
        "first macroblock pixel decodes immediately");

  // Draining the rest clears busy.
  mdec_test_drain(machine);
  check((bus_read32(&machine->bus, MDEC_BASE + 4) & (1u << 29)) == 0,
        "mdec not busy after the full drain");

  arena_destroy(arena);
}

void test_mdec_dma_out_waits() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  mdec_load_tables(machine);

  // One flat macroblock whose first pixel is 128 (luma DC zero).
  MdecTestStream stream{};
  for (u32 block = 0; block < 6; block++) {
    mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  }
  u32 words = (stream.count + 1u) / 2u;
  bus_write32(&machine->bus, MDEC_BASE,
              (1u << 29) | (2u << 27) | (1u << 25) | words);
  for (u32 i = 0; i < words; i++) {
    u32 lo = stream.halfwords[i * 2u];
    u32 hi =
        (i * 2u + 1u < stream.count) ? stream.halfwords[i * 2u + 1u] : 0xFE00u;
    bus_write32(&machine->bus, MDEC_BASE, lo | (hi << 16));
  }

  u32 const out_addr = 0x00100000;
  for (u32 i = 0; i < 192; i++) {
    bus_write32(&machine->bus, out_addr + i * 4u, 0xDEADBEEFu);
  }

  bus_write32(&machine->bus, DMA_BASE + DMA_DPCR_OFFSET, 0x7FFFFFFFu);
  u32 const chcr_addr =
      DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE + 8u;
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE, out_addr);
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE + 4u,
              (1u << 16) | 192u);
  bus_write32(&machine->bus, chcr_addr, (1u << 24) | (1u << 9));

  // Nothing is decoded yet, so the transfer must wait rather than move zeros.
  dma_run_pending(machine);
  check(bus_read32(&machine->bus, out_addr) == 0xDEADBEEFu,
        "mdec dma out waits for decoded output");
  check((bus_read32(&machine->bus, chcr_addr) & (1u << 24)) != 0,
        "mdec dma out stays started while waiting");

  // Advance decode and the DMA retry until the transfer completes.
  for (u32 i = 0;
       i < 64 && (machine->mdec.decoding || machine->dma.mdec_wait_active);
       i++) {
    mdec_step(&machine->mdec, MDEC_MB_CYCLES);
    dma_tick(machine, MDEC_MB_CYCLES);
  }
  check((bus_read32(&machine->bus, chcr_addr) & (1u << 24)) == 0,
        "mdec dma out completes after decoding");
  check((bus_read32(&machine->bus, out_addr) & 0xFFu) == 128u,
        "mdec dma out transfers decoded pixels");

  arena_destroy(arena);
}

void test_mdec_dma() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  mdec_load_tables(machine);

  u32 const stream_addr = 0x00100000;
  u32 const output_addr = 0x00101000;
  u32 stream[6] = {
      0xFE000000u, 0xFE000000u, 0xFE0001FFu,
      0xFE0001FFu, 0xFE0001FFu, 0xFE0001FFu,
  };
  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, stream_addr + i * 4, stream[i]);
    bus_write32(&machine->bus, output_addr + i * 4, 0);
  }

  // Enable every channel in DPCR.
  bus_write32(&machine->bus, DMA_BASE + DMA_DPCR_OFFSET, 0x7FFFFFFFu);

  bus_write32(&machine->bus, MDEC_BASE, (1u << 29) | (2u << 27) | 6u);

  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_IN * DMA_CHANNEL_STRIDE, stream_addr);
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_IN * DMA_CHANNEL_STRIDE + 4,
              (1u << 16) | 6u);
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_IN * DMA_CHANNEL_STRIDE + 8,
              (1u << 24) | (1u << 9) | 1u);
  dma_run_pending(machine);
  mdec_test_drain(machine);

  check((bus_read32(&machine->bus, MDEC_BASE + 4) & (1u << 31)) == 0,
        "mdec dma in produced output");
  check((bus_read32(&machine->bus,
                    DMA_BASE + DMA_CHANNEL_MDEC_IN * DMA_CHANNEL_STRIDE) ==
         stream_addr + 6u * 4u),
        "mdec dma in advanced madr");
  check((bus_read32(&machine->bus,
                    DMA_BASE + DMA_CHANNEL_MDEC_IN * DMA_CHANNEL_STRIDE + 4) &
         0xFFFF0000u) == 0,
        "mdec dma in consumed the block count");

  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE,
              output_addr);
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE + 4,
              (1u << 16) | 192u);
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE + 8,
              (1u << 24) | (1u << 9));
  dma_run_pending(machine);

  bool white = true;
  for (u32 i = 0; i < 192; i++) {
    if (bus_read32(&machine->bus, output_addr + i * 4) != 0xFFFFFFFFu) {
      white = false;
    }
  }
  check(white, "mdec dma out wrote the frame");
  check((bus_read32(&machine->bus, DMA_BASE + DMA_DPCR_OFFSET) & (1u << 3)) !=
            0,
        "mdec in channel enabled");

  arena_destroy(arena);
}
