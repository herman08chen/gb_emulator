
cmake_minimum_required(VERSION 3.20)
project(gb_emulator)

# C++26 is required. GCC 14 or newer is known to work (the project is developed
# with GCC 16); other compilers are not intentionally excluded.
#
# Probe the compiler up front so an unsupported one fails here with a clear
# message instead of at every compile step.
include(CheckCXXSourceCompiles)
if(MSVC)
    set(CMAKE_REQUIRED_FLAGS "/std:c++latest")
else()
    set(CMAKE_REQUIRED_FLAGS "-std=c++26")
endif()
check_cxx_source_compiles([[
#include <print>
int main() { std::println("{}", 26); }
]] GB_COMPILER_SUPPORTS_CXX26)
unset(CMAKE_REQUIRED_FLAGS)
if(NOT GB_COMPILER_SUPPORTS_CXX26)
    message(FATAL_ERROR
        "${CMAKE_CXX_COMPILER} (${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}) "
        "cannot compile C++26 code using <print>. Use GCC 14 or newer, e.g.:\n"
        "  cmake -S . -B build -DCMAKE_C_COMPILER=gcc-14 -DCMAKE_CXX_COMPILER=g++-14\n"
        "Delete the build directory first: CMake only picks up a compiler change on "
        "a fresh configure.")
endif()

if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.30")
    set(CMAKE_CXX_STANDARD 26)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()
set(CMAKE_CXX_EXTENSIONS OFF)

# Helper for CMake versions that do not know the CXX26 dialect.
function(gb_add_cxx26 target)
    if(CMAKE_VERSION VERSION_LESS "3.30")
        if(MSVC)
            target_compile_options(${target} PRIVATE /std:c++latest)
        else()
            target_compile_options(${target} PRIVATE -std=c++26)
        endif()
    endif()
endfunction()

option(GB_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(GB_ENABLE_CLANG_TIDY "Run clang-tidy while compiling when available" OFF)
option(GB_USE_SYSTEM_SDL "Use an installed SDL3 package instead of FetchContent" OFF)
option(GB_ENABLE_STRICT_WARNINGS "Enable additional compiler diagnostics" ON)
option(GB_ENABLE_LTO "Enable LTO/IPO for Release builds when supported" ON)
option(GB_ENABLE_LINKER_OPTIMIZATIONS "Enable linker optimizations (gc-sections, ICF when supported) for Release" ON)
option(GB_ENABLE_NATIVE_OPTIMIZATIONS "Enable -march=native/-mtune=native (non-portable, local builds only)" OFF)
option(GB_PREFER_FAST_LINKER "Prefer lld/mold when available for faster/optimized linking" ON)

# Sanitizers
if(GB_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

# Optional fast linker (lld/mold) - does not affect optimization semantics.
# Must be set before targets are linked; for single-config generators this is best-effort.
if(GB_PREFER_FAST_LINKER AND NOT GB_ENABLE_SANITIZERS)
    foreach(_gb_ld mold lld)
        execute_process(COMMAND ${CMAKE_CXX_COMPILER} -fuse-ld=${_gb_ld} -Wl,--version
                OUTPUT_QUIET ERROR_QUIET RESULT_VARIABLE _gb_ld_ok)
        if(_gb_ld_ok EQUAL 0)
            add_link_options($<$<NOT:$<CONFIG:Debug>>:-fuse-ld=${_gb_ld}>)
            message(STATUS "Using ${_gb_ld} for optimized/non-Debug linking")
            break()
        endif()
    endforeach()
endif()

# Release optimization profile (safe, supported, portable by default).
# CMake provides -O3/-DNDEBUG for Release; we add IPO/LTO and linker GC/ICF where detected.
set(GB_LTO_ENABLED OFF)
if(GB_ENABLE_LTO AND NOT GB_ENABLE_SANITIZERS)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _gb_ipo_supported OUTPUT _gb_ipo_output LANGUAGES CXX)
    if(_gb_ipo_supported)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO TRUE)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_MINSIZEREL TRUE)
        set(GB_LTO_ENABLED TRUE)
        message(STATUS "IPO/LTO enabled for optimized configurations")
    else()
        message(STATUS "IPO/LTO not supported: ${_gb_ipo_output}")
    endif()
elseif(GB_ENABLE_LTO AND GB_ENABLE_SANITIZERS)
    message(STATUS "IPO/LTO disabled because sanitizers are enabled")
endif()

set(GB_GC_SECTIONS_ENABLED OFF)
set(GB_NATIVE_OPTIMIZATIONS_ENABLED OFF)
if((GB_ENABLE_LINKER_OPTIMIZATIONS OR GB_ENABLE_NATIVE_OPTIMIZATIONS)
        AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # Function/data sections enable linker GC; apply to Release-like configs.
    if(GB_ENABLE_LINKER_OPTIMIZATIONS)
        add_compile_options(
            $<$<NOT:$<CONFIG:Debug>>:-ffunction-sections>
            $<$<NOT:$<CONFIG:Debug>>:-fdata-sections>
        )
        add_link_options($<$<NOT:$<CONFIG:Debug>>:-Wl,--gc-sections>)
        set(GB_GC_SECTIONS_ENABLED ON)
        # ICF support varies (gold/lld; bfd ld usually unsupported). Probe by linking.
        file(WRITE "${CMAKE_BINARY_DIR}/_gb_icf_probe.cpp" "int main(){return 0;}\n")
        execute_process(
                COMMAND ${CMAKE_CXX_COMPILER} "${CMAKE_BINARY_DIR}/_gb_icf_probe.cpp"
                        -Wl,--icf=safe -o "${CMAKE_BINARY_DIR}/_gb_icf_probe"
                OUTPUT_QUIET ERROR_QUIET RESULT_VARIABLE _gb_icf_ok)
        file(REMOVE "${CMAKE_BINARY_DIR}/_gb_icf_probe.cpp" "${CMAKE_BINARY_DIR}/_gb_icf_probe")
        if(_gb_icf_ok EQUAL 0)
            add_link_options($<$<NOT:$<CONFIG:Debug>>:-Wl,--icf=safe>)
            set(GB_ICF_ENABLED TRUE)
        else()
            set(GB_ICF_ENABLED FALSE)
        endif()
    else()
        set(GB_ICF_ENABLED FALSE)
    endif()

    if(GB_ENABLE_NATIVE_OPTIMIZATIONS)
        message(STATUS "Enabling non-portable native CPU optimizations (-march=native -mtune=native)")
        add_compile_options($<$<CONFIG:Release>:-march=native> $<$<CONFIG:Release>:-mtune=native>)
        set(GB_NATIVE_OPTIMIZATIONS_ENABLED ON)
    endif()
else()
    set(GB_ICF_ENABLED FALSE)
    if(GB_ENABLE_LINKER_OPTIMIZATIONS OR GB_ENABLE_NATIVE_OPTIMIZATIONS)
        message(STATUS "GNU-style linker/native optimizations are unavailable for this compiler; skipping them")
    endif()
endif()

message(STATUS "GB optimization profile (Release-like configs, when supported): "
        "O3/NDEBUG, IPO/LTO=${GB_LTO_ENABLED}, "
        "gc-sections=${GB_GC_SECTIONS_ENABLED}, ICF=${GB_ICF_ENABLED}, "
        "native=${GB_NATIVE_OPTIMIZATIONS_ENABLED}, fast-linker-pref=${GB_PREFER_FAST_LINKER}")

# clang-tidy
if(GB_ENABLE_CLANG_TIDY)
    find_program(CLANG_TIDY_EXE NAMES clang-tidy)
    if(CLANG_TIDY_EXE)
        set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
    else()
        message(STATUS "clang-tidy not found; clang-tidy integration is disabled")
    endif()
endif()

# SDL3
if(GB_USE_SYSTEM_SDL)
    find_package(SDL3 CONFIG REQUIRED)
else()
    include(FetchContent)

    option(GB_ENABLE_SDL_X11 "Build SDL's X11 video backend" ON)
    option(GB_ENABLE_SDL_WAYLAND "Build SDL's Wayland video backend" ON)

    set(SDL_X11 ${GB_ENABLE_SDL_X11} CACHE BOOL "Build SDL X11 backend" FORCE)
    set(SDL_WAYLAND ${GB_ENABLE_SDL_WAYLAND} CACHE BOOL "Build SDL Wayland backend" FORCE)

    # Build SDL with desktop video support, not console-only support.
    set(SDL_UNIX_CONSOLE_BUILD OFF CACHE BOOL "Build SDL Unix console backend" FORCE)

    message(STATUS "SDL X11 backend requested: ${GB_ENABLE_SDL_X11}")
    message(STATUS "SDL Wayland backend requested: ${GB_ENABLE_SDL_WAYLAND}")

    FetchContent_Declare(
            SDL3
            GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
            GIT_TAG 87f0e4a25fc5a4146cde74f6f6d934df36eba080
    )

    FetchContent_MakeAvailable(SDL3)
endif()

# Core library
add_library(gb_core
        implementation/emulator.cpp
        implementation/apu.cpp
        implementation/audio_output.cpp
        implementation/cartridge.cpp
        implementation/ppu.cpp
        implementation/debugger.cpp
        implementation/disassembler.cpp
        implementation/memory_bus.cpp
        implementation/cpu.cpp
)

target_include_directories(gb_core PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/implementation
)
gb_add_cxx26(gb_core)

# Emulator executable
add_executable(gb_emulator
        main.cpp
        frontend_sdl.cpp
        frontend_sdl.h
        implementation/debugger_ui.cpp
        implementation/debugger_ui.h
)

target_link_libraries(gb_emulator PRIVATE
        gb_core
        SDL3::SDL3
)
gb_add_cxx26(gb_emulator)

# Headless ROM runner with framebuffer capture (no SDL dependency). Used by
# tools/ppu_test_suite.py together with the standalone tools/imgcompare.py.
add_executable(gb_test_runner tools/gb_test_runner.cpp)
target_link_libraries(gb_test_runner PRIVATE gb_core)
gb_add_cxx26(gb_test_runner)

# Testing
include(CTest)
find_package(Python3 COMPONENTS Interpreter)

# PPU test suite: dmg-acid2, Mealybug Tearoom, Mooneye and Blargg ROMs with
# exact framebuffer comparison. Needs `tools/fetch_test_assets.sh` once.
if(Python3_Interpreter_FOUND)
    add_custom_target(ppu_test_suite
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/ppu_test_suite.py
                    --runner $<TARGET_FILE:gb_test_runner>
            DEPENDS gb_test_runner
            USES_TERMINAL
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endif()

if(BUILD_TESTING)
    if(Python3_Interpreter_FOUND)
        add_test(NAME imgcompare_selftest
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_imgcompare.py)
    endif()
    function(gb_add_unit_test target)
        add_executable(${target} ${ARGN})
        target_link_libraries(${target} PRIVATE gb_core)
        gb_add_cxx26(${target})
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    endfunction()

    gb_add_unit_test(gb_core_tests tests/core_tests.cpp)
    target_compile_definitions(gb_core_tests PRIVATE GB_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME gb_cpu_tests COMMAND gb_core_tests cpu)
    add_test(NAME gb_hardware_tests COMMAND gb_core_tests hardware)
    add_test(NAME gb_emulator_tests COMMAND gb_core_tests emulator)
    add_test(NAME gb_save_state_tests COMMAND gb_core_tests save_state)

    gb_add_unit_test(gb_memory_tests tests/memory_tests.cpp)
    add_test(NAME gb_memory_tests COMMAND gb_memory_tests memory)
    add_test(NAME gb_cartridge_edge_tests COMMAND gb_memory_tests cartridge)

    gb_add_unit_test(gb_video_tests tests/video_tests.cpp)
    add_test(NAME gb_ppu_tests COMMAND gb_video_tests ppu)
    add_test(NAME gb_cgb_tests COMMAND gb_video_tests cgb)

    gb_add_unit_test(gb_audio_tests tests/audio_tests.cpp)
    target_link_libraries(gb_audio_tests PRIVATE SDL3::SDL3)
    add_test(NAME gb_apu_tests COMMAND gb_audio_tests apu)
    add_test(NAME gb_audio_tests COMMAND gb_audio_tests audio)

    gb_add_unit_test(gb_ui_tests
            tests/ui_tests.cpp
            frontend_sdl.cpp
            implementation/debugger_ui.cpp
    )
    target_link_libraries(gb_ui_tests PRIVATE SDL3::SDL3)
    target_include_directories(gb_ui_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(gb_ui_tests PRIVATE GB_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME gb_debugger_tests COMMAND gb_ui_tests debugger)
    add_test(NAME gb_frontend_tests COMMAND gb_ui_tests frontend)
endif()

# Compiler warnings
set(GB_WARNING_FLAGS
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wsign-conversion
        -Wshadow
)

if(GB_ENABLE_STRICT_WARNINGS)
    target_compile_options(gb_core PRIVATE ${GB_WARNING_FLAGS})
    target_compile_options(gb_emulator PRIVATE ${GB_WARNING_FLAGS})
endif()
