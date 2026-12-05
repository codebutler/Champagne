cmake_minimum_required(VERSION 3.24)
project(champagne LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

option(CHAMPAGNE_BACKEND_UNICORN "Build the Unicorn (emulation) CPU backend" ON)
option(CHAMPAGNE_BACKEND_NATIVE "Build the native x86-64 CPU backend (not written yet)" OFF)
option(CHAMPAGNE_SYSTEM_UNICORN "Link an installed Unicorn instead of third_party/unicorn" OFF)
option(CHAMPAGNE_TESTS "Build the unit tests" ON)

# CPU attribution probes for tools/attribution (docs/wasm-attribution.md).
# Off, none of their code is compiled.
option(CHAMPAGNE_ATTRIBUTION "Build the opt-in CPU attribution probes" OFF)
if(CHAMPAGNE_ATTRIBUTION)
    if(CHAMPAGNE_SYSTEM_UNICORN)
        message(FATAL_ERROR "Attribution needs the bundled Unicorn's translation observer")
    endif()
    add_compile_definitions(CHAMPAGNE_ATTRIBUTION)
endif()

include(cmake/Platform.cmake)
include(cmake/Warnings.cmake)

if(CHAMPAGNE_BACKEND_NATIVE)
    message(FATAL_ERROR "CHAMPAGNE_BACKEND_NATIVE: the native backend does not exist yet")
endif()
if(NOT CHAMPAGNE_BACKEND_UNICORN)
    message(FATAL_ERROR "at least one CPU backend is required")
endif()

include(cmake/Unicorn.cmake)

# Each layer is a static library and links only downward:
#   launcher -> services, hle -> kernel -> cpu -> core, and everything -> host.
# tools/check_layers.py (run as a test) checks the #include side of the rule.
add_subdirectory(src/core)
add_subdirectory(src/host)
add_subdirectory(src/cpu)
add_subdirectory(src/kernel)
add_subdirectory(src/services)
add_subdirectory(src/hle)
add_subdirectory(launcher)

if(CHAMPAGNE_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
