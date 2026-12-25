# AGENTS.md — piece-emu

A C++20 emulator for the Aquaplus P/ECE handheld (EPSON S1C33209 SoC, S1C33000 32-bit RISC core). It has two jobs: running bare-metal ELF tests for the LLVM S1C33 backend, and full-system emulation of real P/ECE flash images (`.pfi`) with the original kernel. `PIECE_EMULATOR_DESIGN.md` (Japanese) is the design spec.

## Repository layout

- `src/` is the emulator. Changes go here and in `docs/`.
- Reference only. Do not modify:
  - `piece-toolchain-llvm/` is a symlink to the parent llvm-c33 repo, which holds the LLVM backend. Its rules are in `piece-toolchain-llvm/AGENTS.md`.
  - `mame/` is a MAME fork with the S1C33 disassembler (`src/devices/cpu/c33/c33dasm.cpp`) and the S1C33209 device.
  - `piemu/` is the legacy C/SDL2 emulator. It is useful for ISA cross-checks, but it does not implement the 48 MHz clock switch, so do not diff 48 MHz behaviour against it.
  - `sdk/` is shared with other projects. The kernel source is in `sdk/sysdev/pcekn/`.

## Languages

- Code, comments, and commit messages in `src/` and at the top level are English only.
- `docs/` may be Japanese.

## Documents

Read these before raw sources or PDFs:

- `docs/s1c33000_quick_reference.md`: ISA, encodings, addressing modes, registers, and the per-instruction flag masks. Start here for anything CPU-related.
- `docs/peripheral-implementation-status.md`: register maps and pitfalls for every peripheral, including the CLKCTL divider table, P07 and the 48 MHz mode, T16 CRA/CRB/SELFM, and INTC RSTONLY.
- `docs/kernel-source-reference.md`: the boot sequence and the register values the kernel sets. Read it instead of the kernel `.c` files, and open those only when it lacks a detail.
- `docs/emulator-agent-guide.md`: CLI, tracing, watchpoints, and GDB use for bare-metal testing.
- `docs/headless-system-script.md`: the script language and output format of `piece-emu-headless-system`.
- `docs/porting-constrained-targets.md`: the memory/size budget, `PIECE_MINIMAL` levels, and measurements.
- `docs/web-port-libretro.md` and `src/libretro/README.md`: the libretro core and the RetroArch Web port.
- `docs/ci-release.md`: GitHub Actions, the release procedure, and the action lockfile. Run `gh actions-lock` after changing any `uses:` line.
- `docs/piece-cd/`: P/ECE SDK HTML docs. `PIECE ハードウエア割り込み.html` has the interrupt vector table and `PIECE ポート解説.html` the K/P port wiring.
- PDFs in `docs/`: the S1C33000 core CPU manual, the S1C33209 technical manual, and the SST39VF400A/160 and S6B0741 datasheets.

## Build and test

```sh
cmake -S src -B build-src -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=/home/autch/src/vcpkg/scripts/buildsystems/vcpkg.cmake
ninja -C build-src
ninja -C build-src test                     # unit tests

cd src/tests/bare_metal && make && make run        # hand-written bare-metal tests
cd src/tests/bare_metal/gen && make && make run    # generated per-instruction regression suite
```

- The bare-metal tests need the LLVM toolchain at `/home/autch/src/llvm-c33` (target `s1c33-none-elf`, sysroot `sysroot/s1c33-none-piece`). See `.claude/skills/s1c33-build/SKILL.md`.
- Do not run `make -B` in `gen/`. When `../crt0.o` is missing, GNU make's built-in `%.o: %.s` rule tries to rebuild it with the host `as`, fails, and deletes it. Recover with `make crt0.o crt_init.o` in `src/tests/bare_metal/`.
- Each frontend lists its options with `--help`.
- Semihosting lives at 0x060000; the port map is in `src/debug/semihosting.hpp` (TEST_RESULT at +0x08, 0 = PASS). Loading 0x060008 takes two `ext`s, because bit 18 is set and a 19-bit immediate would sign-extend it negative.
- A failing generator-suite case reports its ID, which names one instruction and operand combination.

## Layers and frontends

Static libraries:

- `piece_core` (`src/core/`): CPU, Bus, disassembler, and `FlashDevice` with `FlatFlashRom`.
- `piece_soc` (`src/soc/`): on-chip peripherals (INTC, CLKCTL, T8/T16, ports, BCU area, WDT, RTC, SIF3, HSDMA, sound).
- `piece_debug` (`src/debug/`): ELF/PFI loaders, semihosting, and the GDB RSP stub.
- `piece_board` (`src/board/`): the S6B0741 LCD and the `Sst39vf` NOR flash.
- `piece_writeback`: host PFI write-back. It depends only on `piece_core`.
- `piece_host` (SDL3) and `piece_imageio` (SDL-free PNG).

Frontends:

- `piece-emu`: headless CLI for ELF or PFI. It supports the synchronous GDB stub, `--trace`, and watchpoints.
- `piece-emu-system`: the SDL3 full system.
- `piece-emu-headless-system`: deterministic frame hashing for gcc33-vs-LLVM diffs. Use `--rtc-fixed` for byte-identical runs.
- `piece_libretro`: the libretro core.

## Emulation correctness

- The manuals are the source of truth, not how the kernel happens to use a register. The kernel often lives in one mode of a register; app libraries such as CLiP's `clip1.lib` use the other modes too. INTC RSTONLY=1 (the power-on default) is write-1-clears.
- A flag marked `-` in an instruction's flag mask must be left untouched. For example, shifts and rotates change only N and Z, and preserve C and V. Tests that mask off a flag, or that were written to match the implementation, do not prove it right.
- I/O handlers on a halfword slot whose two bytes are independent registers must supply `IoHandler::write_byte`. A byte store otherwise reaches the halfword `write` with high byte 0 and clobbers the neighbour. Handlers that take `write` alone must check `addr & 1`, because byte stores pass the original, possibly odd, address. The kernel sets bits with byte stores such as `bp[0x2D9] |= 0x02`.
- Cycle accounting:
  - Every access charges `bus.cycles`, and `Cpu::step()` returns the delta.
  - Multi-cycle instructions add their extra cost in the handler.
  - The external bus runs at about 24 MHz whatever the CPU clock is, so CPU clock changes must reach `Bus::set_bus_clock_div()` through the `on_clock_change` path. A new frontend copies that hook from `system/cpu_runner.cpp`.
- P07 is pulled up on the board. `PortCtrl::pport_[1] = 0x80` and `ClockControl::p07_slow_ = true` must both stay the defaults, or the clock drifts on every app launch.
- `int imm2` dispatches to trap number `12 + imm2`. The kernel uses `int 1` (trap 13) for its sync primitives.
- Nothing guest-visible, such as the delay-slot fault checks, may go behind `PIECE_MINIMAL`. All levels must emulate identically.

## Flash and host PFI

- During a run, the host PFI may only mirror writes that went through the `Sst39vf` command state machine from CPU stores. PFFS rereads its metadata from flash on every call, so bytes the emulator writes on its own can corrupt the filesystem. Any feature that injects flash content mid-run must drive `Sst39vf` the way the kernel does. Offline tools (`pfar`, `mkpfi`) are exempt.
- `Sst39vf` is lenient on purpose. A bad command sequence returns it to Normal mode.
- Build a writable `Bus` with `Bus(sram_size, std::make_unique<Sst39vf>(...))` before `pfi_load()`. Constructing it and then calling `install_flash_device()` briefly holds two flash images.
- `piece-emu-system` writes back by default; `piece-emu` only with `--enable-flash-writeback`; `--read-only` always wins. `PfiWriteback` flushes dirty 4 KB sectors after a debounce and on exit.

## Threads and the CPU loop

- `piece-emu-system` runs the CPU in a `piece-cpu` thread. SDL events and rendering stay on the main thread; SDL renders a black screen otherwise. Frames go through `LcdFrameBuf` (`push()` on HSDMA Ch0 completion, `take()` on the main thread), and buttons through an atomic.
- The GDB stub is synchronous in `piece-emu --gdb` and asynchronous (thread `piece-gdb`) in `piece-emu-system --gdb-port`. Both work with GDB and LLDB.
- `Cpu::dispatch_` is indexed by `insn >> 6`. Bits [5:0] are always operands decoded in the handler; keep it that way when adding instructions.
- Every CPU loop (`cpu_runner.cpp`, `headless_system_main.cpp`, `piece_libretro.cpp`) clamps the timer wake point to at least `MIN_TICK_BURST` cycles. Without the clamp, `do_tick()` dominates run time. On a halt event `do_tick()` must always run, because `intc.poll()` lives inside it.
- Keep `Bus::fetch16`/`read16`'s inline SRAM and flash fast paths free of virtual calls.

## libretro buildbot constraints

The buildbot builds `piece_libretro` with gcc-9 on Ubuntu xenial, macOS 10.15, iOS 13, Android NDK libc++, and emscripten. Every source in `PIECE_LIBRETRO_SOURCES` (`src/libretro/CMakeLists.txt`) must build there:

- Format strings with `piece::strprintf` (`src/core/strfmt.hpp`), not `std::format`. Pass `std::string` as `.c_str()`. Avoid `%zu` and `%lld`: cast to `unsigned long` and use `%lu`.
- Avoid C++20 library features gcc-9 lacks: `std::span`, `<concepts>`, ranges, `<numbers>`, `std::bit_cast`, `<format>`. Core-language C++20 that gcc-9 implements is fine.
- Native-only code (GDB stub, SDL frontends) may use `std::format`.
- Verify in the `piece-xenial-gcc9` container: `cmake -DPIECE_LIBRETRO_ONLY=ON src -B b && cmake --build b --target piece_libretro`.

## S1C33000 facts that bite

More detail is in `piece-toolchain-llvm/AGENTS.md` and `piece-toolchain-llvm/DESIGN_SPEC.md`.

- `ext` does not change the signedness of the target instruction's immediate. A class 1 memory `ext` displacement is unsigned.
- ABI: args R12–R15, return R10, callee-saved R0–R3, R8 reserved (kernel table base, always 0).
- `jp.d %rb` is a hardware bug and never emitted.
- Delay slots take only 1-cycle instructions: no memory access, no `ext`, no branch.
- SP-relative offsets are scaled by access size.
- The address space is 28 bits: IRAM 0x0–0x1FFF, I/O 0x30000–0x7FFFF, SRAM from 0x100000, and flash from 0xC00000.
