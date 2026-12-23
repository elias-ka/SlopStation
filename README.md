# SlopStation

SlopStation is a PlayStation 1 emulator written in C++23. It has two frontends:
`slopstation`, a windowed application that opens a launcher for picking a BIOS,
disc, or executable, and `slopstation_cli`, a headless build that takes the same
choices as command-line arguments.

## Building

Dependencies (SDL3, Dear ImGui, spdlog, asmjit, stb) are fetched at configure
time through CPM and cached in `.cache/cpm`.

### Windows

The presets call `cl.exe` directly, so run them from a Visual Studio developer
prompt. CMake 3.30+ (through 4.4), Ninja, and the MSVC C++ toolset are required.

```sh
cmake --preset x64-windows
cmake --build --preset x64-windows-rel --target slopstation slopstation_cli
```

### Linux

clang, Ninja, and the X11/ALSA development headers are required.

```sh
cmake --preset x64-linux
cmake --build --preset x64-linux-rel --target slopstation slopstation_cli
```

### Tests

```sh
ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure
./out/build/x64-windows/bin/slopstation_test_peterlemon --manifest roms/tests/peterlemon_cpu_tests.txt
```

The ROM-based suites need the shallow submodules under `roms/tests/`. Suites
that boot the BIOS are only registered when `roms/SCPH1001.BIN` exists.

## Running

### A BIOS image is required

SlopStation does not ship a PlayStation BIOS. Disc boot and the BIOS-backed test
runners need a 512 KiB image of your own, for example `SCPH1001.BIN` or
`SCPH-102B.BIN`. A file that is not exactly 512 KiB is rejected.

Without arguments the windowed application opens its launcher; choose a BIOS
and a disc or PS-EXE there and press Boot. The headless emulator takes the BIOS
as a positional argument:

```sh
slopstation_cli SCPH1001.BIN --cd game.cue
slopstation_cli SCPH1001.BIN --exe program.exe
```

The application stores its settings in `slopstation.ini` beside the executable, so a
release archive can be unpacked anywhere writable. Useful flags are listed by
`slopstation --help` and `slopstation_cli --help`; `slopstation --version` and `slopstation_cli --version`
print the build version, which the window title also shows.

## Release archive

A release archive is portable: unpack it and run the binaries. It contains:

```text
slopstation-0.1.0-windows-x64/
  slopstation.exe
  slopstation_cli.exe
  fonts/Inter-Regular.ttf
  fonts/Inter-SemiBold.ttf
  fonts/Lucide.ttf
  README.md
  UNLICENSE
  LICENSES/
```

The Windows binaries are built with the static MSVC CRT and need no Visual C++
redistributable. The Linux archive (tar.gz) carries `slopstation` and `slopstation_cli`
instead, runs under X11 and Wayland, and is built on Ubuntu 26.04, so it needs
a distribution with an equal or newer glibc.

## License

SlopStation is released into the public domain under the [Unlicense](UNLICENSE).
Third-party code and fonts keep their own licenses.

## Third-party code

The binaries link SDL3, Dear ImGui, spdlog, asmjit, and stb, and the shell uses
the Inter font and Lucide icons. The license texts for everything redistributed
in a release archive live in [LICENSES](LICENSES).
