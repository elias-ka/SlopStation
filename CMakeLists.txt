cmake_minimum_required(VERSION 3.24)

project(slopstation VERSION 0.1.3 LANGUAGES C CXX)

# The version a binary reports. A release build passes the tag in as
# SLOPSTATION_VERSION ("v0.1.0" or "0.1.0"); a plain tree derives its
# development version from git describe (for example "0.1.1-63-g02e0be7")
# and never claims a release it is not. Without git the development version
# falls back to the project version with a -dev suffix.
set(SLOPSTATION_VERSION "" CACHE STRING "Release version; empty builds report a development version")
if(SLOPSTATION_VERSION STREQUAL "")
  set(SLOPSTATION_VERSION_STRING "${PROJECT_VERSION}-dev")
  find_program(SLOPSTATION_GIT_EXECUTABLE NAMES git)
  if(SLOPSTATION_GIT_EXECUTABLE)
    execute_process(
      COMMAND "${SLOPSTATION_GIT_EXECUTABLE}" describe --tags --long --always
      WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
      OUTPUT_VARIABLE SLOPSTATION_GIT_DESCRIBE
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
      RESULT_VARIABLE SLOPSTATION_GIT_RESULT)
    if(SLOPSTATION_GIT_RESULT EQUAL 0 AND SLOPSTATION_GIT_DESCRIBE)
      string(REGEX REPLACE "^v" "" SLOPSTATION_GIT_DESCRIBE "${SLOPSTATION_GIT_DESCRIBE}")
      if(SLOPSTATION_GIT_DESCRIBE MATCHES "^[0-9A-Za-z.+-]+$")
        set(SLOPSTATION_VERSION_STRING "${SLOPSTATION_GIT_DESCRIBE}")
      endif()
    endif()
  endif()
else()
  string(REGEX REPLACE "^v" "" SLOPSTATION_VERSION_STRING "${SLOPSTATION_VERSION}")
  if(NOT SLOPSTATION_VERSION_STRING MATCHES "^[0-9A-Za-z.+-]+$")
    message(FATAL_ERROR "SLOPSTATION_VERSION '${SLOPSTATION_VERSION}' has unsupported characters")
  endif()
endif()
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/slopstation")
configure_file(src/version.h.in "${CMAKE_BINARY_DIR}/generated/slopstation/version.h" @ONLY)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(
      FATAL_ERROR
      "In-source builds are not supported."
      "Please create a separate build directory."
  )
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

include(CTest)

option(SLOPSTATION_BUILD_SDL "Build the SDL windowed application" ON)
option(SLOPSTATION_BUILD_JIT "Build the x86-64 R3000 JIT backend" ON)
option(SLOPSTATION_BUILD_FASTMEM "Build the guest fastmem window" ON)

include(cmake/CompilerWarnings.cmake)
# CPM and externals are always needed: logging is part of the core library, so
# even a build with SDL and the JIT disabled fetches spdlog.
include(cmake/CPM.cmake)
add_subdirectory(externals)
add_subdirectory(src)
