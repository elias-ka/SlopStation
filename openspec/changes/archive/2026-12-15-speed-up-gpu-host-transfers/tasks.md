# Tasks

## 1. Transfer paths

- [x] 1.1 Add SSE2 masked VRAM-to-VRAM row copies and shared segment conflict handling
- [x] 1.2 Add linear fast cursors for contiguous uploads and readbacks
- [x] 1.3 Add batched `gpu_gp0_read_words` and route GPU-to-RAM DMA blocks through it
- [x] 1.4 Fix bulk upload pixel-tag stride
- [x] 1.5 Split transfer helpers into focused functions and clang-format changed files

## 2. Display scanout

- [x] 2.1 Vectorize 15bpp display rows with SSE2 and split at the VRAM row edge
- [x] 2.2 Convert 24bpp display rows in three-halfword pairs with wrapped fallback

## 3. Verification and evidence

- [x] 3.1 Verify randomized copy/upload/readback differential checks and display row equality
- [x] 3.2 Verify paired transfers benchmark shows ~12x+ masked copy and ~40x bulk readback
- [x] 3.3 Run GPU golden suite 19/19 and ctest 22/22
- [x] 3.4 Record design and measured results in the archived change

## Workflow follow-up

- Archived as internal optimization (`skip_specs: true`); no guest-visible behavior change.
