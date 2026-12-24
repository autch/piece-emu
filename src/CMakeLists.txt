cmake_minimum_required(VERSION 3.20)
project(piece_emu CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# if gcc or clang, enable all warnings and pedantic mode
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic)
    if(USE_PROFILER)
        add_compile_options(-pg)
        add_link_options(-pg)
    endif()
# msvc
elseif(CMAKE_CXX_COMPILER_ID MATCHES "MSVC")
    add_compile_options(/W4 /permissive- /utf-8)
    if(USE_PROFILER)
        add_compile_options(/Gh /GH)
        add_link_options(/profile)
    endif()
endif()

# Keep frame pointers in RelWithDebInfo so that profilers (perf, Instruments)
# can unwind call stacks through hot emulation loops without DWARF unwinding.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options($<$<CONFIG:RelWithDebInfo>:-fno-omit-frame-pointer>)
else()
    # MSVC doesn't omit frame pointers by default, so no need for a special flag.
endif()

# Enable LTO for Release/RelWithDebInfo builds if the toolchain supports it.
# This allows bus.fetch16(), cpu.step(), and instruction handlers to be inlined
# across translation-unit boundaries, dramatically improving emulation speed.
include(CheckIPOSupported)
check_ipo_supported(RESULT _ipo_ok OUTPUT _ipo_msg)
if(_ipo_ok)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO TRUE)
    message(STATUS "LTO enabled for Release/RelWithDebInfo builds")
else()
    message(STATUS "LTO not available: ${_ipo_msg}")
endif()

# ---------------------------------------------------------------------------
# Build profile: native (full set of frontends + tests) vs libretro-only
# (libretro core + PFI tools only — no SDL3, CLI11, GTest dependency).
# Emscripten implicitly forces libretro-only (RetroArch Web links it
# statically; SDL3/CLI11/GTest are unavailable there anyway).
# ---------------------------------------------------------------------------
option(PIECE_LIBRETRO_ONLY
    "Build only the libretro core and PFI tools (no SDL3/CLI11/GTest dependency)"
    OFF)

if(EMSCRIPTEN OR PIECE_LIBRETRO_ONLY)
    set(PIECE_NATIVE_FRONTENDS OFF)
    if(EMSCRIPTEN)
        message(STATUS "Emscripten build: native frontends and tests skipped (libretro core only)")
    else()
        message(STATUS "PIECE_LIBRETRO_ONLY=ON: native frontends and tests skipped "
                       "(libretro core + tools only)")
    endif()
else()
    set(PIECE_NATIVE_FRONTENDS ON)
endif()

# ---------------------------------------------------------------------------
# Dependencies via vcpkg (toolchain injected by -DCMAKE_TOOLCHAIN_FILE=...)
# Skipped under Emscripten: the libretro core is vcpkg-free by design.
# ---------------------------------------------------------------------------
if(PIECE_NATIVE_FRONTENDS)
    find_package(GTest QUIET)
    find_package(CLI11 CONFIG REQUIRED)
    find_package(SDL3 CONFIG)   # optional; enables piece-emu-system + piece_host
endif()

# ---------------------------------------------------------------------------
# Library layers
#
#   piece_core   — S1C33000 CPU + BCU + Diag (no POSIX, no SDL)
#   piece_soc    — S1C33209 on-chip peripherals (→ piece_core)
#   piece_board  — P/ECE board-level external devices (→ piece_soc, INTERFACE only for now)
#   piece_debug  — ELF loader, semihosting, GDB RSP (POSIX) (→ piece_core)
#   piece_host   — SDL3 LCD/audio/input frontend (see host/CMakeLists.txt; stub when SDL3 absent)
# ---------------------------------------------------------------------------
# ---------------------------------------------------------------------------
# piece_pfi_format — shared PFI/PFFS on-disk format definitions (pfi_format.h).
# Pure C header; safe to include from C and C++.
# Both src/tools (C) and src/debug (C++) link against this INTERFACE target.
# ---------------------------------------------------------------------------
add_library(piece_pfi_format INTERFACE)
target_include_directories(piece_pfi_format INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

add_subdirectory(core)
add_subdirectory(soc)
add_subdirectory(board)

# tools/ (mkpfi / pfar / ripper) is C-only and only optionally needs libusb.
# It has no SDL3 / CLI11 / GTest dependency, so it builds in libretro-only mode
# too.  Skipped under Emscripten (host-side command-line tools).
if(NOT EMSCRIPTEN)
    add_subdirectory(tools)
endif()

if(PIECE_NATIVE_FRONTENDS)
    add_subdirectory(debug)
    add_subdirectory(host)
endif()

# ---------------------------------------------------------------------------
# piece_writeback — host-side PFI writeback (4 KB sector pwrite + fsync).
# Pure POSIX/Win32 file I/O + steady-clock debounce; depends only on
# piece_core (FlashDevice abstract base).  Both piece-emu (headless) and
# piece-emu-system link this and decide whether to enable writeback at
# runtime via CLI.
# ---------------------------------------------------------------------------
if(PIECE_NATIVE_FRONTENDS)
    add_library(piece_writeback STATIC
        system/platform_file.cpp
        system/pfi_writeback.cpp
    )
    target_include_directories(piece_writeback PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/system)
    target_link_libraries(piece_writeback PUBLIC piece_core)
endif()

# ---------------------------------------------------------------------------
# piece-emu — bare-metal / headless CLI frontend (POSIX only, no SDL)
# ---------------------------------------------------------------------------
if(PIECE_NATIVE_FRONTENDS)
    add_executable(piece-emu main.cpp)
    target_link_libraries(piece-emu PRIVATE
        piece_debug
        piece_board
        piece_soc
        piece_core
        piece_writeback
        CLI11::CLI11
    )
endif()

# ---------------------------------------------------------------------------
# piece-emu-headless-system — script-driven full-system frontend (no SDL).
#
# Designed for gcc33-vs-LLVM regression diffing: emits a per-frame VRAM
# FNV-1a-64 hash stream to stdout, with optional PNG snapshots and scripted
# button input.  Two runs with the same PFI + script + --rtc-fixed produce
# byte-identical stdout.
#
# Links the same SoC/board/CPU/debug stack as piece-emu-system, plus
# piece_imageio for PNG output and the system/ peripherals aggregate +
# named-button helper.  Does NOT link piece_host (SDL-only).
# ---------------------------------------------------------------------------
if(PIECE_NATIVE_FRONTENDS)
    add_executable(piece-emu-headless-system
        headless_system_main.cpp
        headless_cli_config.cpp
        system/piece_peripherals.cpp
        system/named_button_input.cpp
    )
    target_include_directories(piece-emu-headless-system PRIVATE system)
    target_link_libraries(piece-emu-headless-system PRIVATE
        piece_debug
        piece_board
        piece_soc
        piece_core
        piece_imageio
        CLI11::CLI11
    )
endif()

# ---------------------------------------------------------------------------
# Unit tests (Google Test via vcpkg)
# ---------------------------------------------------------------------------
if(PIECE_NATIVE_FRONTENDS AND GTest_FOUND)
    enable_testing()

    # Split into two binaries along the library boundary.  Each binary lists
    # ~60–100 tests instead of 161, which keeps `gtest_discover_tests`'
    # per-test static-init / startup cost small enough to avoid the Windows
    # stack-overflow we hit with a single monolithic binary.
    #   piece_core_tests — CPU / BCU / EXT / PSR / shift / disasm
    #   piece_soc_tests  — on-chip peripherals (INTC / T8 / T16 / PortCtrl /
    #                      RTC / SIF3 / Sound)
    add_executable(piece_core_tests
        tests/unit/test_ext_imm.cpp
        tests/unit/test_psr_flags.cpp
        tests/unit/test_shift_decode.cpp
        tests/unit/test_disasm.cpp
        tests/unit/test_bcu.cpp
        tests/unit/test_cpu_instructions.cpp
        tests/unit/test_cpu_run.cpp
    )
    target_link_libraries(piece_core_tests PRIVATE
        piece_core
        GTest::gtest_main
    )

    add_executable(piece_soc_tests
        tests/unit/test_peripheral_intc.cpp
        tests/unit/test_peripheral_t8.cpp
        tests/unit/test_peripheral_t16.cpp
        tests/unit/test_peripheral_portctrl.cpp
        tests/unit/test_peripheral_rtc.cpp
        tests/unit/test_peripheral_sif3.cpp
        tests/unit/test_peripheral_sound.cpp
    )
    target_link_libraries(piece_soc_tests PRIVATE
        piece_soc
        piece_core
        GTest::gtest_main
    )

    add_executable(piece_board_tests
        tests/unit/test_flash_sst39vf.cpp
        tests/unit/test_pfi_writeback.cpp
        tests/unit/test_halt_wake.cpp
        system/piece_peripherals.cpp
    )
    target_link_libraries(piece_board_tests PRIVATE
        piece_board
        piece_writeback
        piece_soc
        piece_core
        GTest::gtest_main
    )

    include(GoogleTest)
    gtest_discover_tests(piece_core_tests)
    gtest_discover_tests(piece_soc_tests)
    gtest_discover_tests(piece_board_tests)
elseif(PIECE_NATIVE_FRONTENDS)
    message(WARNING "Google Test not found — skipping unit tests (piece_unit_tests). "
                    "Run cmake with -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake")
endif()

# ---------------------------------------------------------------------------
# piece-emu-system — full-system frontend (SDL3 display + button input)
# Requires SDL3.  Enable by building with -DVCPKG_MANIFEST_FEATURES=system.
# ---------------------------------------------------------------------------
if(PIECE_NATIVE_FRONTENDS AND SDL3_FOUND)
    # Platform-specific joystick layout.  Set at configure time to bake in the
    # correct button-index mapping for the target device.
    # Supported values: "" (generic/gamepad only), "uconsole" (ClockworkPi uConsole).
    set(PIECE_PLATFORM "" CACHE STRING
        "Target platform for raw joystick button layout (e.g. uconsole)")

    add_executable(piece-emu-system
        system_main.cpp
        system/button_input.cpp
        system/cli_config.cpp
        system/piece_peripherals.cpp
        system/cpu_runner.cpp
    )
    target_include_directories(piece-emu-system PRIVATE system)
    target_link_libraries(piece-emu-system PRIVATE
        piece_host
        piece_board
        piece_soc
        piece_debug
        piece_core
        piece_writeback
        CLI11::CLI11
    )

    if(PIECE_PLATFORM STREQUAL "uconsole")
        target_compile_definitions(piece-emu-system PRIVATE PIECE_PLATFORM_UCONSOLE)
        message(STATUS "piece-emu-system: platform=uconsole (raw joystick input enabled)")
    elseif(NOT PIECE_PLATFORM STREQUAL "")
        message(WARNING "piece-emu-system: unknown PIECE_PLATFORM '${PIECE_PLATFORM}' — ignored")
    endif()

    message(STATUS "piece-emu-system target enabled")
elseif(PIECE_NATIVE_FRONTENDS)
    message(STATUS "SDL3 not found — piece-emu-system target skipped")
endif()

# ---------------------------------------------------------------------------
# piece_libretro — libretro core (.so) frontend.
# Independent of vcpkg / SDL3 / GTest.  Built by default; pass
# -DPIECE_NO_LIBRETRO=ON to disable.
# ---------------------------------------------------------------------------
option(PIECE_NO_LIBRETRO "Disable libretro core build" OFF)

if(NOT PIECE_NO_LIBRETRO)
    add_subdirectory(libretro)
endif()
