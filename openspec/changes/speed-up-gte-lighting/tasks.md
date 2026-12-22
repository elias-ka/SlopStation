# Tasks

## 1. Baseline and GTE differential harness

- [ ] 1.1 Record baseline `slopstation_bench --path gte` rates/checksum and add cases for NCT/NCDT/NCCT/NCDS/NCCS/MVMVA as needed
- [ ] 1.2 Add randomized GTE state/command differential coverage comparing scalar reference fields and flags across `sf`/`lm`, overflow boundaries, far-color, and all matrix/vector selects

## 2. Vectorize three-vector lighting/color stages

- [ ] 2.1 Implement bounded SSE2 three-vector light-matrix and color-matrix helpers with conservative term bounds and scalar fallback; differential-test against `gte_apply_light`/`gte_apply_color_matrix`
- [ ] 2.2 Add SSE2 primary-color and depth-cue stages with exact intermediate saturation/flag handling; verify NCS/NCDS/NCCT/NCDT state and color FIFO order against the scalar path
- [ ] 2.3 Wire NCT/NCDT/NCCT and shared single-vector lighting commands to the fast helpers and confirm `slopstation_bench --path gte` checksum is unchanged

## 3. MVMVA and remaining measured paths

- [ ] 3.1 Evaluate bounded MVMVA vectorization; implement only if differential tests and paired benchmark show a win, keeping reserved matrix and far-color quirks scalar
- [ ] 3.2 Measure remaining GTE commands and leave scalar helpers unchanged where the gain is not material; document rejected paths in `design.md`

## 4. Verification and evidence

- [ ] 4.1 Build with `cmake --build --preset x64-windows-rel` and run `ctest --test-dir out/build/x64-windows -R slopstation`, CPU/GTE tests, and the `gte` benchmark
- [ ] 4.2 Verify paired benchmark speedups for NCDT/NCCT/NCT and no regression on RTPS/RTPT/nclip/avsz; record measurements in `design.md`
- [ ] 4.3 Re-run randomized overflow/saturation differential coverage after every vectorized command group

## Workflow follow-up

- Archive the change after review and verification; no guest-visible behavior change, `skip_specs: true`.
