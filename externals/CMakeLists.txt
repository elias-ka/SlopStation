set(BUILD_SHARED_LIBS OFF)
set(BUILD_TESTING OFF)

set_directory_properties(PROPERTIES
  EXCLUDE_FROM_ALL ON
  SYSTEM ON
)

if(MSVC)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

# Logging is part of the core library, so it is fetched in every configuration.
# spdlog bundles its own {fmt} and builds a static library; the project's
# exception-free rule is enforced with SPDLOG_NO_EXCEPTIONS.
CPMAddPackage(
  NAME spdlog
  GIT_REPOSITORY https://github.com/gabime/spdlog
  GIT_TAG v1.17.0
  GIT_SHALLOW TRUE
  OPTIONS
    "SPDLOG_BUILD_TESTS OFF"
    "SPDLOG_BUILD_EXAMPLE OFF"
    "SPDLOG_BUILD_BENCH OFF"
    "SPDLOG_INSTALL OFF"
    "SPDLOG_NO_EXCEPTIONS ON"
    "SPDLOG_SYSTEM_INCLUDES ON"
)

if(SLOPSTATION_BUILD_SDL)
  CPMAddPackage(
    NAME SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL
    GIT_TAG release-3.4.20
    GIT_SHALLOW TRUE
    OPTIONS
      "SYSTEM ON"
  )

  # Sam Hocevar's portable file dialogs (WTFPL). Vendored under externals so
  # the windowed shell uses its native backends instead of SDL's dialog code.
  add_library(portable_file_dialogs INTERFACE)
  target_include_directories(portable_file_dialogs SYSTEM INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/portable-file-dialogs"
  )

  # Dear ImGui ships no CMakeLists, so it is fetched without building and
  # compiled here into the small set of translation units the shell uses. The
  # demo and the file-dialog helpers are deliberately absent.
  CPMAddPackage(
    NAME imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui
    GIT_TAG v1.92.9b
    GIT_SHALLOW TRUE
    DOWNLOAD_ONLY ON
  )

  add_library(imgui STATIC
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_sdlrenderer3.cpp"
  )
  target_compile_features(imgui PRIVATE cxx_std_17)
  set_target_properties(imgui PROPERTIES CXX_EXTENSIONS OFF)
  target_include_directories(imgui SYSTEM PUBLIC
    "${imgui_SOURCE_DIR}"
    "${imgui_SOURCE_DIR}/backends"
  )
  target_link_libraries(imgui PUBLIC SDL3::SDL3)
  # The project warning set is not applied on purpose: this is third-party code
  # and the directory is already marked SYSTEM.
endif()

if(SLOPSTATION_BUILD_JIT)
  # Pinned commit: asmjit does not publish release tags. Only the assembler and
  # JIT allocator are needed; the builder, compiler, and instruction
  # introspection are disabled to keep the dependency small.
  CPMAddPackage(
    NAME asmjit
    GIT_REPOSITORY https://github.com/asmjit/asmjit
    GIT_TAG c5e044a02494a0f01c2399940b7cd50e59880d67
    GIT_SHALLOW TRUE
    OPTIONS
      "ASMJIT_STATIC ON"
      "ASMJIT_NO_BUILDER ON"
      "ASMJIT_NO_COMPILER ON"
      "ASMJIT_NO_INTROSPECTION ON"
      "ASMJIT_NO_FOREIGN ON"
      "ASMJIT_TEST OFF"
  )
endif()

add_library(stb INTERFACE)
target_include_directories(stb SYSTEM INTERFACE stb)
