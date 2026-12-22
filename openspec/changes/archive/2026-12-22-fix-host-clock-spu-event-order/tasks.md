# Tasks

## 1. Chunked host-clock audio

- [x] 1.1 Expose `gpu_next_field_cycles` and add `machine_audio_advance`/`machine_audio_flush` with SPU IRQ publication; keep `machine_audio_sync` as advance + flush
- [x] 1.2 Add `HostAudioPacer` in `session_run`: split `machine_run` into CPU-progress chunks while host audio is requested, advance proportionally, and flush at field end

## 2. Regression and verification

- [x] 2.1 Reproduce Crash Bandicoot host-clock spin attack in a synthetic host-clock disc run: baseline collapses KON/KOF and loses the spin burst; fixed audio matches the cycle-clock spin burst
- [x] 2.2 Build and run `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure` (23/23), GPU golden manifest (19/19), and SPU audio cycle/host-clock manifests
- [x] 2.3 Update `platform/host-audio` spec for CPU-progress audio production and ordering, and record verification
