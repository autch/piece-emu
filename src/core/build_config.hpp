#pragma once

// ============================================================================
// Build-time feature levels
//
// PIECE_MINIMAL strips debugger / diagnostic facilities that cost memory or
// per-access branches but do not affect emulated behaviour:
//
//   0 (default) — full build: watchpoints, shadow SRAM (last-writer PC per
//                 SRAM byte, 1 MB for 256 KB SRAM), semihosting software
//                 breakpoints.  Used by piece-emu / piece-emu-system /
//                 piece-emu-headless-system and the unit tests.
//   1           — libretro core default.  Watchpoints and shadow SRAM
//                 compile out (the Bus API stays as no-ops), and Cpu::step()
//                 no longer checks software breakpoints.  Fault / warning
//                 diagnostics are unchanged, so the emulated machine behaves
//                 identically to level 0.
//
// Higher levels (dropping the disassembler and string formatting for
// microcontroller targets) are sketched in docs/porting-constrained-targets.md
// but not implemented.
//
// Set it per target via target_compile_definitions(... PIECE_MINIMAL=<n>);
// see PIECE_LIBRETRO_MINIMAL in src/libretro/CMakeLists.txt.
// ============================================================================

#ifndef PIECE_MINIMAL
#define PIECE_MINIMAL 0
#endif
