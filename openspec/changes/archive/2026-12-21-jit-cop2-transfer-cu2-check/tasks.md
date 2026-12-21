# Tasks

## 1. Implement and verify

- [x] 1.1 Gate inline Lwc2/Swc2 JIT accesses on SR.CU2 using the COP2 cold-exit helper.
- [x] 1.2 Add `slopstation_jaczekanski_cpu_jit` CTest entry with `--jit on`.
- [x] 1.3 Build with `cmake --build --preset x64-windows-rel` and run `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`.
