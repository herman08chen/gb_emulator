cmake_minimum_required(VERSION 3.20)
project(gb_emulator)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(GB_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(GB_ENABLE_CLANG_TIDY "Run clang-tidy while compiling when available" ON)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND GB_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()
if(GB_ENABLE_CLANG_TIDY)
    find_program(CLANG_TIDY_EXE NAMES clang-tidy)
    if(CLANG_TIDY_EXE)
        set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
    else()
        message(STATUS "clang-tidy not found; clang-tidy integration is disabled")
    endif()
endif()

include(FetchContent)
# Ask SDL to build desktop backends by default. SDL's own checks disable a
# backend when its development files are unavailable, preserving headless
# builds while allowing a normal desktop build to use the active display.
option(GB_ENABLE_SDL_X11 "Build SDL's X11 video backend when available" ON)
option(GB_ENABLE_SDL_WAYLAND "Build SDL's Wayland video backend when available" ON)
set(SDL_X11 ${GB_ENABLE_SDL_X11} CACHE BOOL "Build SDL X11 backend" FORCE)
set(SDL_WAYLAND ${GB_ENABLE_SDL_WAYLAND} CACHE BOOL "Build SDL Wayland backend" FORCE)
set(SDL_UNIX_CONSOLE_BUILD ON CACHE BOOL "Allow SDL without a desktop backend" FORCE)
FetchContent_Declare(
        SDL3
        GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
        GIT_TAG main
        GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(SDL3)

add_library(gb_core
        implementation/emulator.cpp
        implementation/apu.cpp
        implementation/cartridge.cpp
        implementation/ppu.cpp
        implementation/debugger.cpp
        implementation/memory_bus.cpp
        implementation/cpu.cpp
)
target_include_directories(gb_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/implementation)

add_executable(gb_emulator main.cpp frontend_sdl.cpp frontend_sdl.h)
target_link_libraries(gb_emulator PRIVATE gb_core SDL3::SDL3)

include(CTest)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test-roms/gb-test-roms")
    add_custom_target(test_roms
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test-roms/run_rom_tests.py
                --binary $<TARGET_FILE:gb_emulator>
        DEPENDS gb_emulator
        USES_TERMINAL
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endif()
if(BUILD_TESTING)
    add_executable(gb_cpu_tests tests/cpu_tests.cpp)
    target_link_libraries(gb_cpu_tests PRIVATE gb_core)
    add_test(NAME gb_cpu_tests COMMAND gb_cpu_tests)
    add_executable(gb_memory_tests tests/memory_tests.cpp)
    target_link_libraries(gb_memory_tests PRIVATE gb_core)
    add_test(NAME gb_memory_tests COMMAND gb_memory_tests)
    add_executable(gb_phase3_tests tests/phase3_tests.cpp)
    target_link_libraries(gb_phase3_tests PRIVATE gb_core)
    add_test(NAME gb_phase3_tests COMMAND gb_phase3_tests)
    add_executable(gb_ppu_tests tests/ppu_tests.cpp)
    target_link_libraries(gb_ppu_tests PRIVATE gb_core)
    add_test(NAME gb_ppu_tests COMMAND gb_ppu_tests)
    add_executable(gb_cartridge_edge_tests tests/cartridge_edge_tests.cpp)
    target_link_libraries(gb_cartridge_edge_tests PRIVATE gb_core)
    add_test(NAME gb_cartridge_edge_tests COMMAND gb_cartridge_edge_tests)
    add_executable(gb_memory_edge_tests tests/memory_edge_tests.cpp)
    target_link_libraries(gb_memory_edge_tests PRIVATE gb_core)
    add_test(NAME gb_memory_edge_tests COMMAND gb_memory_edge_tests)
    add_executable(gb_emulator_tests tests/emulator_tests.cpp)
    target_link_libraries(gb_emulator_tests PRIVATE gb_core)
    add_test(NAME gb_emulator_tests COMMAND gb_emulator_tests)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    option(GB_ENABLE_STRICT_WARNINGS "Enable additional compiler diagnostics" ON)
    set(GB_WARNING_FLAGS -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
    if(GB_ENABLE_STRICT_WARNINGS)
        target_compile_options(gb_core PRIVATE ${GB_WARNING_FLAGS})
        target_compile_options(gb_emulator PRIVATE ${GB_WARNING_FLAGS})
    endif()
    if(BUILD_TESTING)
        foreach(test_target gb_cpu_tests gb_memory_tests gb_phase3_tests
                gb_ppu_tests gb_cartridge_edge_tests gb_memory_edge_tests
                gb_emulator_tests)
            target_compile_options(${test_target} PRIVATE
                    -Wall -Wextra -Wpedantic -UNDEBUG)
        endforeach()
    endif()
endif()

