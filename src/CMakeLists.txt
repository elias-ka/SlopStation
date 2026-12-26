# MSVC adds /EHsc through CMAKE_CXX_FLAGS; strip it in this directory so the
# per-target /EHs-c- below is the only exception setting for project targets.
if(MSVC)
    string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()

if(WIN32)
    set(SLOPSTATION_PLATFORM_SOURCE "core/win32_base.cpp")
elseif(UNIX)
    set(SLOPSTATION_PLATFORM_SOURCE "core/posix_base.cpp")
else()
    message(FATAL_ERROR "slopstation: unsupported platform")
endif()

# The emulator is deliberately C-style; C-style casts are part of the convention.
list(REMOVE_ITEM SLOPSTATION_WARNINGS_CXX -Wold-style-cast)

function(slopstation_set_compile_options target)
    # Compiler settings are target properties so an emptied cache flag cannot
    # silently change the build, and third-party targets keep their own flags.
    # Release optimization uses the measured per-compiler speed level and
    # nothing architecture- or OS-specific: no -march/-mtune, /arch, or
    # fast-math. Paired slopstation_bench runs (BENCHMARK.md, "Compiler flag
    # exploration") kept -O2: MSVC /Ox /Ob3 did not reproducibly beat it on the
    # scheduled/JIT/raster paths, /fp:fast and -ffast-math have no hot float
    # code to speed up, and Clang -O3 was several times slower.
    target_compile_features(${target} PRIVATE cxx_std_23)
    target_compile_options(${target} PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:${SLOPSTATION_WARNINGS_CXX}>
        $<$<CXX_COMPILER_ID:MSVC>:/EHs-c->
        $<$<CXX_COMPILER_ID:MSVC>:/GR->
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fno-exceptions>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fno-rtti>
        $<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:MSVC>>:/O2>
        $<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:MSVC>>:/Ob2>
        $<$<AND:$<CONFIG:Release>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-O2>
        $<$<CONFIG:Release>:-DNDEBUG>
    )
    # Link-time optimization for the emulator and its tests only. Third-party
    # dependencies are deliberately left out: building SDL with /GL adds minutes
    # to a clean build for no measurable gain in the emulator's hot paths.
    set_target_properties(${target} PROPERTIES
        CXX_EXTENSIONS OFF
        INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE
        INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO TRUE
    )
endfunction()

function(slopstation_enable_jit target visibility)
    if(NOT visibility STREQUAL "PUBLIC" AND NOT visibility STREQUAL "PRIVATE")
        message(FATAL_ERROR "slopstation_enable_jit: visibility must be PUBLIC or PRIVATE")
    endif()
    if(SLOPSTATION_BUILD_JIT)
        target_link_libraries(${target} ${visibility} slopstation_jit)
        target_compile_definitions(${target} ${visibility} SLOP_ENABLE_JIT=1)
    endif()
endfunction()

# Foundation and emulated hardware. No SDL3, no window, no debug endpoint.
add_library(slopstation_core STATIC
    "core/base.h"
    "core/base.cpp"
    "core/guest_window.h"
    "core/log.h"
    "core/log.cpp"
    "core/log_file_sink.h"
    "core/log_file_sink.cpp"
    "core/md5.h"
    "core/md5.cpp"
    "core/parse.h"
    "core/pch.h"
    "core/str_format.h"
    ${SLOPSTATION_PLATFORM_SOURCE}
    "emulator/bios_info.h"
    "emulator/bios_info.cpp"
    "emulator/block_cache.h"
    "emulator/block_cache.cpp"
    "emulator/bus.h"
    "emulator/bus.cpp"
    "emulator/cdrom.h"
    "emulator/cdrom.cpp"
    "emulator/color.h"
    "emulator/cpu.h"
    "emulator/cpu.cpp"
    "emulator/disc.h"
    "emulator/disc.cpp"
    "emulator/dma.h"
    "emulator/dma.cpp"
    "emulator/fast_boot.h"
    "emulator/fast_boot.cpp"
    "emulator/fastmem_mode.h"
    "emulator/gpu.h"
    "emulator/gpu.cpp"
    "emulator/gte.h"
    "emulator/gte.cpp"
    "emulator/interrupts.h"
    "emulator/interrupts.cpp"
    "emulator/jit_mode.h"
    "emulator/machine.h"
    "emulator/machine.cpp"
    "emulator/mdec.h"
    "emulator/mdec.cpp"
    "emulator/memory_card.h"
    "emulator/memory_card.cpp"
    "emulator/mips_constants.h"
    "emulator/mode_option.h"
    "emulator/mips_disasm.h"
    "emulator/mips_disasm.cpp"
    "emulator/pad.h"
    "emulator/raster.h"
    "emulator/raster.cpp"
    "emulator/region.h"
    "emulator/region.cpp"
    "emulator/sideload.h"
    "emulator/sideload.cpp"
    "emulator/sio0.h"
    "emulator/sio0.cpp"
    "emulator/sio1.h"
    "emulator/sio1.cpp"
    "emulator/spu.h"
    "emulator/spu.cpp"
    "emulator/timers.h"
    "emulator/timers.cpp"
    "emulator/trace_dev.h"
    "emulator/trace_dev.cpp"
    "emulator/tty.h"
    "emulator/tty.cpp"
)

target_compile_features(slopstation_core PUBLIC cxx_std_23)
target_link_libraries(slopstation_core PUBLIC spdlog::spdlog)
if(SLOPSTATION_BUILD_FASTMEM)
    target_compile_definitions(slopstation_core PUBLIC SLOP_ENABLE_FASTMEM=1)
else()
    target_compile_definitions(slopstation_core PUBLIC SLOP_ENABLE_FASTMEM=0)
endif()
target_include_directories(slopstation_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/emulator"
)
if(MSVC)
    target_compile_definitions(slopstation_core PUBLIC _CRT_SECURE_NO_WARNINGS)
endif()
if(WIN32)
    target_link_libraries(slopstation_core PUBLIC ws2_32)
endif()
slopstation_set_compile_options(slopstation_core)

# Standard-library precompiled header. pch.h is intentionally free of project
# and platform headers so editing a device header does not rebuild every TU.
target_precompile_headers(slopstation_core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/core/pch.h")

# Optional host-code backend. Kept separate so slopstation_core and the unit tests do
# not include asmjit headers or inherit its build flags.
if(SLOPSTATION_BUILD_JIT)
    add_library(slopstation_jit STATIC
        "emulator/jit.h"
        "emulator/jit_encoder.h"
        "emulator/jit_x64.cpp"
    )
    target_link_libraries(slopstation_jit PUBLIC slopstation_core asmjit::asmjit)
    slopstation_set_compile_options(slopstation_jit)
endif()

# Host layer: shared options and session, debug server and state, agent
# protocol. No window; the frontends own SDL.
add_library(slopstation_host STATIC
    "platform/agent_protocol.h"
    "platform/agent_protocol.cpp"
    "platform/bios_scan.h"
    "platform/bios_scan.cpp"
    "platform/debug_server.h"
    "platform/debug_server.cpp"
    "platform/debug_state.h"
    "platform/debug_state.cpp"
    "platform/debug_state_schema.inc"
    "platform/host_frontend.h"
    "platform/launch.h"
    "platform/launch.cpp"
    "platform/options.h"
    "platform/options.cpp"
    "platform/session.h"
    "platform/session.cpp"
    "platform/settings.h"
    "platform/settings.cpp"
    "platform/rsp.h"
    "platform/rsp.cpp"
    "platform/stb_image_write_impl.cpp"
)
target_include_directories(slopstation_host PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/platform"
    "${PROJECT_BINARY_DIR}/generated"
)
target_link_libraries(slopstation_host PUBLIC slopstation_core PRIVATE stb)
slopstation_set_compile_options(slopstation_host)
slopstation_enable_jit(slopstation_host PUBLIC)

# Manifest parsing and the PS-EXE test boot loop used by the ROM runners.
add_library(slopstation_testing STATIC
    "tests/runner.h"
    "tests/runner.cpp"
    "tests/test_harness.h"
    "tests/test_harness.cpp"
)
target_include_directories(slopstation_testing PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
)
target_link_libraries(slopstation_testing PUBLIC slopstation_core)
slopstation_set_compile_options(slopstation_testing)

# Developer check, not part of the default build: generate the debug state
# schema in memory and compare it with the committed output.
find_program(SLOPSTATION_DEBUG_PYTHON NAMES python python3)
find_program(SLOPSTATION_DEBUG_CLANGXX NAMES clang++)
if(SLOPSTATION_DEBUG_PYTHON AND SLOPSTATION_DEBUG_CLANGXX)
    add_custom_target(slopstation_debug_state_check
        COMMAND "${SLOPSTATION_DEBUG_PYTHON}" "${PROJECT_SOURCE_DIR}/tools/gen_debug_state.py"
                --check --clang "${SLOPSTATION_DEBUG_CLANGXX}"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        COMMENT "Checking generated debug state schema"
        VERBATIM
    )
endif()

add_executable(slopstation_cli
    "cli/main.cpp"
)
target_link_libraries(slopstation_cli PRIVATE slopstation_host)
slopstation_set_compile_options(slopstation_cli)
if(WIN32)
    target_sources(slopstation_cli PRIVATE "app/slopstation.rc")
endif()

if(SLOPSTATION_BUILD_SDL)
    add_executable(slopstation
        "app/main.cpp"
        "app/frontend_sdl.h"
        "app/frontend_sdl.cpp"
        "app/ui.h"
        "app/ui.cpp"
    )
    target_link_libraries(slopstation PRIVATE slopstation_host SDL3::SDL3 imgui
        portable_file_dialogs)
    slopstation_set_compile_options(slopstation)
    # The windowed shell has its own PCH: the shared core PCH plus SDL and
    # ImGui, which only this target includes.
    target_precompile_headers(slopstation PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/core/pch.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/app/pch.h")
    if(WIN32)
        target_sources(slopstation PRIVATE "app/slopstation.rc")
    endif()

    # The shell fonts travel with the binary so the interface looks the same on
    # every machine. See externals/fonts/OFL.txt and Lucide-ISC.txt.
    add_custom_command(TARGET slopstation POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:slopstation>/fonts"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${PROJECT_SOURCE_DIR}/externals/fonts/Inter-Regular.ttf"
                "$<TARGET_FILE_DIR:slopstation>/fonts/Inter-Regular.ttf"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${PROJECT_SOURCE_DIR}/externals/fonts/Inter-SemiBold.ttf"
                "$<TARGET_FILE_DIR:slopstation>/fonts/Inter-SemiBold.ttf"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${PROJECT_SOURCE_DIR}/externals/fonts/Lucide.ttf"
                "$<TARGET_FILE_DIR:slopstation>/fonts/Lucide.ttf"
        COMMENT "Copying the shell fonts"
        VERBATIM
    )
endif()

add_executable(slopstation_dbg
    "tools/debug_client.cpp"
)
target_link_libraries(slopstation_dbg PRIVATE slopstation_host)
slopstation_set_compile_options(slopstation_dbg)

if(BUILD_TESTING)
    add_executable(slopstation_test
        "tests/test_base.cpp"
        "tests/test_audio.cpp"
        "tests/test_cases.h"
        "tests/test_cdrom.cpp"
        "tests/test_cpu.cpp"
        "tests/test_debug_state.cpp"
        "tests/test_devices.cpp"
        "tests/test_disc.cpp"
        "tests/test_foundation.cpp"
        "tests/test_jit.cpp"
        "tests/test_machine.cpp"
        "tests/test_mdec.cpp"
        "tests/test_raster.cpp"
        "tests/test_scheduled.cpp"
        "tests/test_support.h"
    )

    target_link_libraries(slopstation_test PRIVATE slopstation_host slopstation_testing)
    slopstation_set_compile_options(slopstation_test)

    add_test(NAME slopstation_base COMMAND slopstation_test)
    add_test(NAME slopstation_cli_budget_trailing COMMAND slopstation_test_cpu --budget 1000x)
    add_test(NAME slopstation_cli_budget_negative COMMAND slopstation_test_cpu --budget -1)
    add_test(NAME slopstation_cli_manifest_missing COMMAND slopstation_test_cpu --manifest)
    add_test(NAME slopstation_cli_unknown COMMAND slopstation_test_cpu --bogus)
    add_test(NAME slopstation_cli_help COMMAND slopstation_cli --help)
    add_test(NAME slopstation_cli_version COMMAND slopstation_cli --version)
    add_test(NAME slopstation_cli_rejects_window_option COMMAND slopstation_cli --scale 2)
    add_test(NAME slopstation_cli_rejects_vsync COMMAND slopstation_cli --no-vsync)
    if(SLOPSTATION_BUILD_SDL)
        add_test(NAME slopstation_app_scale_range COMMAND slopstation --scale 9)
        add_test(NAME slopstation_app_help COMMAND slopstation --help)
        add_test(NAME slopstation_app_version COMMAND slopstation --version)
        add_test(NAME slopstation_app_vsync_flag COMMAND slopstation --no-vsync --version)
        set_tests_properties(slopstation_app_scale_range PROPERTIES WILL_FAIL TRUE)
        set_tests_properties(slopstation_app_help PROPERTIES
                             PASS_REGULAR_EXPRESSION "Usage:.*slopstation")
        set_tests_properties(slopstation_app_version PROPERTIES
                             PASS_REGULAR_EXPRESSION "slopstation [0-9]")
        set_tests_properties(slopstation_app_vsync_flag PROPERTIES
                             PASS_REGULAR_EXPRESSION "slopstation [0-9]")
    endif()
    set_tests_properties(slopstation_cli_budget_trailing slopstation_cli_budget_negative
                         slopstation_cli_manifest_missing slopstation_cli_unknown
                         slopstation_cli_rejects_window_option slopstation_cli_rejects_vsync
                         PROPERTIES WILL_FAIL TRUE)
    set_tests_properties(slopstation_cli_help PROPERTIES
                         PASS_REGULAR_EXPRESSION "Usage:.*slopstation_cli")
    set_tests_properties(slopstation_cli_version PROPERTIES
                         PASS_REGULAR_EXPRESSION "slopstation_cli [0-9]")
endif()

add_executable(slopstation_test_cpu
    "tests/cpu_test_runner.cpp"
    "tests/runner_jit.cpp"
)

target_link_libraries(slopstation_test_cpu PRIVATE slopstation_testing)
slopstation_set_compile_options(slopstation_test_cpu)
slopstation_enable_jit(slopstation_test_cpu PRIVATE)

add_executable(slopstation_test_peterlemon
    "tests/peterlemon_runner.cpp"
    "tests/runner_jit.cpp"
)

target_link_libraries(slopstation_test_peterlemon PRIVATE slopstation_testing)
slopstation_set_compile_options(slopstation_test_peterlemon)
slopstation_enable_jit(slopstation_test_peterlemon PRIVATE)

add_executable(slopstation_bench
    "tools/benchmark.cpp"
)

target_link_libraries(slopstation_bench PRIVATE slopstation_core)
slopstation_set_compile_options(slopstation_bench)
slopstation_enable_jit(slopstation_bench PRIVATE)

add_executable(slopstation_test_gpu
    "tests/gpu_test_runner.cpp"
    "tests/runner_jit.cpp"
    "platform/stb_image_write_impl.cpp"
)

target_link_libraries(slopstation_test_gpu PRIVATE slopstation_testing stb)
slopstation_set_compile_options(slopstation_test_gpu)
slopstation_enable_jit(slopstation_test_gpu PRIVATE)

add_executable(slopstation_test_spu
    "tests/spu_test_runner.cpp"
    "tests/runner_jit.cpp"
)

target_link_libraries(slopstation_test_spu PRIVATE slopstation_testing)
slopstation_set_compile_options(slopstation_test_spu)
slopstation_enable_jit(slopstation_test_spu PRIVATE)

if(BUILD_TESTING)
    add_test(NAME slopstation_test_cpu_help COMMAND slopstation_test_cpu --help)
    if(EXISTS "${PROJECT_SOURCE_DIR}/roms/SCPH1001.BIN" AND
       EXISTS "${PROJECT_SOURCE_DIR}/roms/tests/bin/cpu/cop.exe" AND
       EXISTS "${PROJECT_SOURCE_DIR}/roms/tests/JaCzekanski-ps1-tests/gte/test-all/test-all.exe")
        add_test(NAME slopstation_jaczekanski_cpu COMMAND slopstation_test_cpu
            --bios "${PROJECT_SOURCE_DIR}/roms/SCPH1001.BIN"
            --manifest "${PROJECT_SOURCE_DIR}/roms/tests/cpu_tests.txt")
        add_test(NAME slopstation_jaczekanski_cpu_jit COMMAND slopstation_test_cpu
            --bios "${PROJECT_SOURCE_DIR}/roms/SCPH1001.BIN"
            --manifest "${PROJECT_SOURCE_DIR}/roms/tests/cpu_tests.txt"
            --jit on)
    endif()
    if(EXISTS "${PROJECT_SOURCE_DIR}/roms/tests/peterlemon_cpu_tests.txt")
        add_test(NAME slopstation_peterlemon_cpu COMMAND slopstation_test_peterlemon
            --manifest "${PROJECT_SOURCE_DIR}/roms/tests/peterlemon_cpu_tests.txt")
    endif()
    if(EXISTS "${PROJECT_SOURCE_DIR}/roms/tests/gpu_tests.txt")
        add_test(NAME slopstation_gpu COMMAND slopstation_test_gpu
            --manifest "${PROJECT_SOURCE_DIR}/roms/tests/gpu_tests.txt")
    endif()
    # BIOS-dependent conformance ROMs boot the kernel before the PS-EXE starts.
    if(EXISTS "${PROJECT_SOURCE_DIR}/roms/SCPH1001.BIN" AND
       EXISTS "${PROJECT_SOURCE_DIR}/roms/tests/amidog/psxtest_cpu/psxtest_cpu.exe" AND
       EXISTS "${PROJECT_SOURCE_DIR}/roms/tests/amidog_cpu_tests.txt")
        add_test(NAME slopstation_amidog_cpu COMMAND slopstation_test_cpu
            --bios "${PROJECT_SOURCE_DIR}/roms/SCPH1001.BIN"
            --manifest "${PROJECT_SOURCE_DIR}/roms/tests/amidog_cpu_tests.txt"
            --budget 200000000)
    endif()
    if(EXISTS "${PROJECT_SOURCE_DIR}/roms/SCPH1001.BIN" AND
       EXISTS "${PROJECT_SOURCE_DIR}/roms/tests/spu_tests.txt")
        add_test(NAME slopstation_spu_registers COMMAND slopstation_test_cpu
            --bios "${PROJECT_SOURCE_DIR}/roms/SCPH1001.BIN"
            --manifest "${PROJECT_SOURCE_DIR}/roms/tests/spu_tests.txt"
            --budget 200000000)
    endif()
    if(EXISTS "${PROJECT_SOURCE_DIR}/roms/SCPH1001.BIN" AND
       EXISTS "${PROJECT_SOURCE_DIR}/roms/tests/spu_audio_tests.txt")
        add_test(NAME slopstation_spu_audio COMMAND slopstation_test_spu
            --bios "${PROJECT_SOURCE_DIR}/roms/SCPH1001.BIN"
            --manifest "${PROJECT_SOURCE_DIR}/roms/tests/spu_audio_tests.txt"
            --budget 400000000)
        add_test(NAME slopstation_spu_host_clock COMMAND slopstation_test_spu
            --bios "${PROJECT_SOURCE_DIR}/roms/SCPH1001.BIN"
            --manifest "${PROJECT_SOURCE_DIR}/roms/tests/spu_audio_tests.txt"
            --budget 400000000
            --host-clock)
    endif()
    add_test(NAME slopstation_test_spu_help COMMAND slopstation_test_spu --help)
    set_tests_properties(slopstation_test_cpu_help PROPERTIES
                         PASS_REGULAR_EXPRESSION "Usage:.*slopstation_test_cpu")
    set_tests_properties(slopstation_test_spu_help PROPERTIES
                         PASS_REGULAR_EXPRESSION "Usage:.*slopstation_test_spu")
endif()

# Every target except the windowed shell shares slopstation_set_compile_options, so the
# slopstation_core PCH artifact is reusable. slopstation builds its own PCH with
# the SDL/ImGui headers. If a future target adds a definition, give it its own
# PCH instead of reusing this one.
foreach(slopstation_target IN ITEMS
        slopstation_host
        slopstation_testing
        slopstation_cli
        slopstation_dbg
        slopstation_test
        slopstation_test_cpu
        slopstation_test_peterlemon
        slopstation_bench
        slopstation_test_gpu
        slopstation_test_spu)
    if(TARGET ${slopstation_target})
        target_precompile_headers(${slopstation_target} REUSE_FROM slopstation_core)
    endif()
endforeach()

# Release packaging. Everything the portable archive contains is installed
# under one component; test runners, the benchmark, the debug client, and
# third-party install rules are deliberately outside it, so `cmake --install
# --component slopstation-release` produces exactly the release file set.
install(TARGETS slopstation_cli RUNTIME DESTINATION . COMPONENT slopstation-release)
if(SLOPSTATION_BUILD_SDL)
    install(TARGETS slopstation RUNTIME DESTINATION . COMPONENT slopstation-release)
endif()
install(DIRECTORY "${PROJECT_SOURCE_DIR}/externals/fonts/"
        DESTINATION fonts COMPONENT slopstation-release
        FILES_MATCHING PATTERN "*.ttf")
install(FILES "${PROJECT_SOURCE_DIR}/README.md"
        DESTINATION . COMPONENT slopstation-release)
install(FILES "${PROJECT_SOURCE_DIR}/UNLICENSE"
        DESTINATION . COMPONENT slopstation-release)
install(DIRECTORY "${PROJECT_SOURCE_DIR}/LICENSES/"
        DESTINATION LICENSES COMPONENT slopstation-release)
