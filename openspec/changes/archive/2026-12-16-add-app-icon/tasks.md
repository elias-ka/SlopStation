# Tasks

## 1. Icon asset and Windows resource

- [x] 1.1 Create `src/app/slopstation.ico` with 16, 20, 24, 32, 40, 48, 64, 128, and 256 pixel RGBA frames of the SlopStation icon.
- [x] 1.2 Add `src/app/slopstation.rc` with a single numeric icon resource pointing at `slopstation.ico`.
- [x] 1.3 Enable the `RC` language for Windows in `src/CMakeLists.txt` and add the resource script to the `slopstation` and `slopstation_cli` targets.

## 2. Build and verification

- [x] 2.1 Configure with `x64-windows`, build with `x64-windows-rel`, and confirm both executables link with their resource objects.
- [x] 2.2 Extract the associated icon from `out/build/x64-windows/bin/slopstation.exe` and `slopstation_cli.exe` and confirm both contain the SlopStation icon.
- [x] 2.3 Run `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure` and confirm the suite passes.
- [x] 2.4 Validate the change with `openspec validate add-app-icon --strict`.
