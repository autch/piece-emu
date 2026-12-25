// piece_libretro — libretro core entry points for piece-emu.
//
// Phase 1 scope (see plans/cmake-so-libretro-ticklish-russell.md):
//   * retro_init / retro_load_game / retro_run / retro_unload_game / retro_deinit
//   * LCD video (RGB565, 128×88)
//   * RETRO_DEVICE_JOYPAD → K5/K6 button bits
//   * 32 kHz mono int16 audio (duplicated to stereo for audio_batch_cb)
//   * Fixed 60 fps; CPU runs cpu_clock_hz / 60 cycles per retro_run().
//
// Out of scope (Phase 2+): core options, SAVE_RAM (PFFS persistence),
// retro_serialize / retro_unserialize, ELF loading.

#include "libretro.h"

#include "bus.hpp"
#include "cpu.hpp"
#include "piece_peripherals.hpp"
#include "flash_sst39vf.hpp"
#include "pfi_format.h"
#include "pfi_loader.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {

// ---- libretro callbacks (set by frontend in retro_set_*_cb) -----------------
retro_video_refresh_t       video_cb       = nullptr;
retro_audio_sample_batch_t  audio_batch_cb = nullptr;
retro_input_poll_t          input_poll_cb  = nullptr;
retro_input_state_t         input_state_cb = nullptr;
retro_environment_t         environ_cb     = nullptr;

// ---- Emulator state — singleton (libretro is single-instance per process) --
std::unique_ptr<Bus>              g_bus;
std::unique_ptr<Cpu>              g_cpu;
std::unique_ptr<PiecePeripherals> g_periph;
std::uint64_t                     g_total_cycles   = 0;
std::uint64_t                     g_next_timer_wake = 0;
std::uint32_t                     g_cached_cpu_hz   = 24'000'000;

// HSDMA Ch0 completion sets this; retro_run() consumes and clears.
bool                              g_frame_pending  = false;

// ---- SAVE_RAM (PFI-formatted .srm) -----------------------------------------
// We expose flash via RETRO_MEMORY_SAVE_RAM as a complete PFI image
// (header + flash bytes), not as raw flash.  This lets `pfar`, `fusepfi`,
// and any other host-side PFI tool open the .srm directly to inspect or
// edit its PFFS contents — simpler and more useful than introducing a
// separate "PFFS-only" file format and teaching every tool about it.
//
// Layout of g_srm_buffer:
//   [ 0 .. g_srm_header_bytes )  — copied verbatim from the original PFI
//                                  (PFIHEADER + any padding the source
//                                  used; the stored `offset` field is
//                                  preserved unchanged).
//   [ g_srm_header_bytes .. )    — flash image, kept in lockstep with
//                                  Sst39vf::mem_ via the per-frame sync
//                                  at the end of retro_run().
std::vector<std::uint8_t>         g_srm_buffer;
std::size_t                       g_srm_header_bytes = 0;
std::size_t                       g_srm_flash_bytes  = 0;

// Set in retro_load_game; the next retro_run() copies the header-area-
// excluded portion of g_srm_buffer back into Sst39vf::mem_ (i.e. honours
// any .srm overlay the frontend applied between retro_load_game and
// retro_run).  Cleared after the first sync.
bool                              g_srm_overlay_pending = false;

// ---- Display ---------------------------------------------------------------
constexpr int FB_W = 128;
constexpr int FB_H = 88;
constexpr double TARGET_FPS = 60.0;

uint16_t      g_video_pixels[FB_W * FB_H];
std::uint8_t  g_lcd_pixels[FB_H][FB_W];

// 4-level grayscale → RGB565 (0=white, 1=light, 2=dark, 3=black).
constexpr uint16_t kPalette[4] = { 0xFFFF, 0xAD55, 0x52AA, 0x0000 };

// ---- Core options ----------------------------------------------------------
// Cached values.  Re-read whenever the frontend signals a variable update
// (RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE).
bool g_swap_ab = false;

// Peripheral-tick throttle (CPU cycles).  do_tick() — which ticks every
// running timer, polls the INTC, and recomputes the next wake point — runs
// at most once per g_tick_burst cycles.  Larger = far less per-frame
// overhead (a Chrome WASM profile put do_tick at ~87% of retro_run) but
// coarser interrupt delivery; set too large it mutes audio and the emulated
// machine drifts off real-hardware speed.  On-hardware tuning: 2000 runs
// slightly fast, 4000 ≈ real P/ECE speed, 8000 stutters, 16000 breaks audio
// — so 4000 is the default.  Exposed as the "piece_tick_burst" core option
// because the sweet spot shifts with host CPU speed.
std::uint64_t g_tick_burst = 4000;

// Execute through Cpu::run() (true) or one Cpu::step() call per instruction.
// Emulated behaviour is identical, so it may change between any two frames.
bool g_burst_run = true;

// Core option definitions (v2).  The frontend keeps pointers to these,
// so they must outlive the core (static const is correct).
const retro_core_option_v2_definition kOptionDefs[] = {
    {
        "piece_swap_ab",
        "Swap A/B Buttons",
        nullptr,
        "Swap the mapping between RetroArch's A/B buttons and the P/ECE A/B "
        "buttons.  Off (default): A=P/ECE A, B=P/ECE B (RetroArch standard).  "
        "On: A=P/ECE B, B=P/ECE A.",
        nullptr,
        nullptr,
        {
            { "off", "Off (RetroArch standard)" },
            { "on",  "On (Swapped)" },
            { nullptr, nullptr },
        },
        "off",
    },
    {
        "piece_tick_burst",
        "Timer Tick Granularity",
        nullptr,
        "How often emulated peripheral timers and interrupts are serviced, "
        "in CPU cycles.  Larger values reduce per-frame overhead (raise the "
        "frame rate) but deliver interrupts more coarsely — set too large, "
        "audio goes silent.  4000 (default) runs at roughly real P/ECE speed "
        "with clean audio; lower for finer timing, raise it for more headroom, "
        "then back off if audio breaks.",
        nullptr,
        nullptr,
        {
            { "2000",  "2000 (accurate, slightly fast)" },
            { "3000",  "3000" },
            { "4000",  "4000 (default, ≈ real P/ECE)" },
            { "6000",  "6000" },
            { "8000",  "8000" },
            { "12000", "12000" },
            { "16000", "16000 (fast, coarse)" },
            { nullptr, nullptr },
        },
        "4000",
    },
    {
        "piece_burst_run",
        "Fast CPU Loop",
        nullptr,
        "Run emulated instructions in bursts, which lowers the host CPU load. "
        "Emulation results are the same either way; turn it off only to check "
        "whether a problem comes from this loop.",
        nullptr,
        nullptr,
        {
            { "on",  "On" },
            { "off", "Off (one instruction at a time)" },
            { nullptr, nullptr },
        },
        "on",
    },
    { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, {{nullptr, nullptr}}, nullptr },
};

const retro_core_options_v2 kOptionsV2 = {
    nullptr,        // categories — none for now
    const_cast<retro_core_option_v2_definition*>(kOptionDefs),
};

// ---- Input descriptors -----------------------------------------------------
// Static array describing how each JOYPAD button maps onto the P/ECE.
// `description` strings must remain valid until retro_unload_game() returns.
const retro_input_descriptor kInputDescriptors[] = {
    { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP,     "D-Pad Up"    },
    { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN,   "D-Pad Down"  },
    { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT,   "D-Pad Left"  },
    { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT,  "D-Pad Right" },
    { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A,      "A Button"    },
    { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B,      "B Button"    },
    { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START,  "Start"       },
    { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Select"      },
    { 0, 0, 0, 0, nullptr },
};

// Re-read core options from the frontend and cache them.
void update_core_options()
{
    if (!environ_cb) return;
    retro_variable var = { "piece_swap_ab", nullptr };
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
        g_swap_ab = (std::strcmp(var.value, "on") == 0);
    }
    retro_variable tb = { "piece_tick_burst", nullptr };
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &tb) && tb.value) {
        unsigned long v = std::strtoul(tb.value, nullptr, 10);
        if (v >= 500) g_tick_burst = v;
    }
    retro_variable br = { "piece_burst_run", nullptr };
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &br) && br.value) {
        g_burst_run = (std::strcmp(br.value, "off") != 0);
    }
}

// ---- Audio -----------------------------------------------------------------
// Drain buffer for one retro_run() iteration.  At 32 kHz / 60 fps the per-
// frame mono budget is ~533 samples; we size for 4× headroom in case the
// frontend pulls multiple frames at once or audio bursts run ahead.
constexpr std::size_t AUDIO_DRAIN = 4096;
std::int16_t g_audio_mono[AUDIO_DRAIN];
std::int16_t g_audio_stereo[AUDIO_DRAIN * 2];

} // namespace

// ===========================================================================
// libretro entry points
// ===========================================================================

extern "C" {

RETRO_API unsigned retro_api_version(void)
{
    return RETRO_API_VERSION;
}

RETRO_API void retro_set_environment(retro_environment_t cb)
{
    environ_cb = cb;

    // Register core options.  Only V2 is supported here — V2 has been the
    // recommended path since RetroArch 1.9 (2021), and falling back to V0/V1
    // would just clutter the file.  If the frontend doesn't accept V2 we
    // simply ship without options (g_swap_ab stays false).
    unsigned options_version = 0;
    if (cb(RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION, &options_version)
        && options_version >= 2) {
        cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2,
           const_cast<retro_core_options_v2*>(&kOptionsV2));
    }
}
RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb)     { video_cb       = cb; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t)          { /* unused — we use audio_batch */ }
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb)           { input_poll_cb  = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb)         { input_state_cb = cb; }

RETRO_API void retro_get_system_info(struct retro_system_info* info)
{
    std::memset(info, 0, sizeof(*info));
    info->library_name     = "piece-emu";
    info->library_version  = "0.3";
    info->valid_extensions = "pfi";
    info->need_fullpath    = false;     // give us the data blob via game->data
    info->block_extract    = false;
}

RETRO_API void retro_get_system_av_info(struct retro_system_av_info* info)
{
    std::memset(info, 0, sizeof(*info));
    info->geometry.base_width   = FB_W;
    info->geometry.base_height  = FB_H;
    info->geometry.max_width    = FB_W;
    info->geometry.max_height   = FB_H;
    info->geometry.aspect_ratio = static_cast<float>(FB_W) / static_cast<float>(FB_H);
    info->timing.fps            = TARGET_FPS;
    info->timing.sample_rate    = static_cast<double>(Sound::SAMPLE_RATE); // 32000
}

RETRO_API void retro_init(void)
{
    if (environ_cb) {
        enum retro_pixel_format pf = RETRO_PIXEL_FORMAT_RGB565;
        environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &pf);
    }
}

RETRO_API void retro_deinit(void)
{
    g_bus.reset();
    g_cpu.reset();
    g_periph.reset();
    g_total_cycles    = 0;
    g_next_timer_wake = 0;
    g_frame_pending   = false;
    g_srm_buffer.clear();
    g_srm_header_bytes    = 0;
    g_srm_flash_bytes     = 0;
    g_srm_overlay_pending = false;
}

RETRO_API void retro_set_controller_port_device(unsigned, unsigned) { /* fixed JOYPAD */ }

RETRO_API bool retro_load_game(const struct retro_game_info* game)
{
    if (!game || !game->data || game->size == 0) return false;

    const auto* data = static_cast<const std::uint8_t*>(game->data);
    SYSTEMINFO si;
    try {
        si = pfi_read_sysinfo_blob(data, game->size);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "piece_libretro: PFI header parse failed: %s\n", e.what());
        return false;
    }

    // Bus sizing follows piece-emu-system: derive from PFI SYSTEMINFO when
    // present, otherwise fall back to defaults.
    std::size_t sram_size  = 0x040000; // 256 KB
    std::size_t flash_size = 0x080000; // 512 KB
    if (si.sram_end > si.sram_top)     sram_size  = si.sram_end - si.sram_top;
    if (si.pffs_end > Bus::FLASH_BASE) flash_size = si.pffs_end - Bus::FLASH_BASE;

    // The SST39VF model is handed to the Bus at construction so the PFI
    // image lands directly in it and only one flash image is allocated.
    g_bus    = std::make_unique<Bus>(
        sram_size, std::make_unique<Sst39vf>(Sst39vf::for_min_bytes(flash_size)));
    g_cpu    = std::make_unique<Cpu>(*g_bus);
    g_periph = std::make_unique<PiecePeripherals>();
    g_periph->attach(*g_bus, *g_cpu);
    g_periph->sound.attach(*g_bus, g_periph->hsdma, g_periph->intc, g_periph->clk,
                           []() { return g_total_cycles; },
                           &g_periph->t16_ch[1]);

    // Single-thread mode: just flag "frame ready" on HSDMA Ch0 completion;
    // retro_run() converts and emits the frame.
    g_periph->hsdma.on_ch0_complete = []() { g_frame_pending = true; };

    // On CPU clock change: refresh the per-frame cycle budget so the next
    // retro_run() sees the new clock immediately.  We deliberately do NOT
    // propagate the CPU:BCLK ratio to bus.bus_clock_div here — under the
    // single-threaded libretro model the frontend pulls fixed-rate audio
    // every frame and we don't have piece-emu-system's audio-clock pacing
    // to absorb a slow CPU.  Charging the physically-correct 2× external
    // memory cost in 48 MHz turbo mode would starve the sound subsystem
    // (BlackWings underrun); we leave bus_clock_div = 1 so external memory
    // cycles match the pre-bus_clock_div behaviour and the game in turbo
    // mode keeps running at the "slightly fast" speed that the SDL
    // frontend used to ship.
    g_periph->clk.on_clock_change = [](uint32_t new_hz) {
        g_cached_cpu_hz = new_hz;
    };

    try {
        pfi_load_blob(*g_bus, data, game->size);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "piece_libretro: PFI load failed: %s\n", e.what());
        return false;
    }

    g_cpu->state.pc      = g_bus->read32(Bus::FLASH_BASE);
    g_cached_cpu_hz      = g_periph->clk.cpu_clock_hz();
    g_total_cycles       = 0;
    g_next_timer_wake    = 0;
    g_frame_pending      = false;

    // ---- Build the PFI-formatted .srm buffer --------------------------
    // We re-use the original PFI header bytes verbatim (signature, the
    // declared offset, and SYSTEMINFO).  This guarantees `pfar` and
    // friends can open the .srm without any version-detection hacks.
    // Header span = original `offset` field, clamped to at least
    // sizeof(PFIHEADER) and at most the whole input blob.
    PFIHEADER hdr_in{};
    std::memcpy(&hdr_in, data, sizeof(PFIHEADER));
    g_srm_header_bytes = std::max<std::size_t>(sizeof(PFIHEADER),
                                               hdr_in.offset);
    if (g_srm_header_bytes > game->size)
        g_srm_header_bytes = game->size;
    g_srm_flash_bytes  = flash_size;
    g_srm_buffer.assign(g_srm_header_bytes + g_srm_flash_bytes, 0);
    std::memcpy(g_srm_buffer.data(), data, g_srm_header_bytes);
    std::memcpy(g_srm_buffer.data() + g_srm_header_bytes,
                g_bus->flash_device()->mem_ptr(),
                g_srm_flash_bytes);
    g_srm_overlay_pending = true;

    // Publish the input descriptor table so the frontend can show
    // P/ECE-specific labels in its input menu.
    if (environ_cb)
        environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS,
                   const_cast<retro_input_descriptor*>(kInputDescriptors));

    update_core_options();
    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const struct retro_game_info*, size_t)
{
    return false;
}

RETRO_API void retro_unload_game(void)
{
    g_bus.reset();
    g_cpu.reset();
    g_periph.reset();
    g_total_cycles    = 0;
    g_next_timer_wake = 0;
    g_frame_pending   = false;
    g_srm_buffer.clear();
    g_srm_header_bytes    = 0;
    g_srm_flash_bytes     = 0;
    g_srm_overlay_pending = false;
}

RETRO_API void retro_reset(void)
{
    if (!g_periph || !g_cpu) return;
    g_periph->reset(/*cold=*/true);
    g_cpu->reset();
    g_cpu->state.pc      = g_bus->read32(Bus::FLASH_BASE);
    g_total_cycles       = 0;
    g_next_timer_wake    = 0;
    g_frame_pending      = false;
}

RETRO_API void retro_run(void)
{
    if (!g_bus || !g_cpu || !g_periph) return;

    // -------- 0) First-run .srm overlay ----------------------------------
    // Between retro_load_game and the first retro_run, the frontend may
    // have written a stored .srm into our SAVE_RAM buffer.  If the buffer
    // still carries a valid PFI header, copy its flash region back into
    // Sst39vf::mem_ so the running app sees the saved state.  A garbled
    // header (sig mismatch, etc.) is treated as "no overlay" and we keep
    // the fresh PFI initial image already loaded.
    if (g_srm_overlay_pending) {
        g_srm_overlay_pending = false;
        if (g_srm_buffer.size() >= g_srm_header_bytes + g_srm_flash_bytes) {
            PFIHEADER incoming{};
            std::memcpy(&incoming, g_srm_buffer.data(), sizeof(incoming));
            const bool sig_ok =
                (incoming.signature & 0xffffff00u) ==
                ((uint32_t)'P' << 24 | (uint32_t)'F' << 16 | (uint32_t)'I' << 8);
            if (sig_ok && incoming.sysinfo.size == 32) {
                g_bus->flash_device()->load_image(
                    0u,
                    g_srm_buffer.data() + g_srm_header_bytes,
                    g_srm_flash_bytes);
            }
        }
    }

    // -------- 1) Input → K5/K6 -------------------------------------------
    if (input_poll_cb) input_poll_cb();

    // Pick up frontend-side option changes.  GET_VARIABLE_UPDATE is cheap
    // (a single bool) and only triggers update_core_options() when the user
    // actually changed a setting.
    bool opts_dirty = false;
    if (environ_cb
        && environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &opts_dirty)
        && opts_dirty)
        update_core_options();

    std::uint8_t k5 = 0xFF, k6 = 0xFF;
    if (input_state_cb) {
        auto down = [](unsigned id) -> bool {
            return input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, id) != 0;
        };
        // K6: bit0=右 bit1=左 bit2=下 bit3=上 bit4=B bit5=A
        if (down(RETRO_DEVICE_ID_JOYPAD_RIGHT))  k6 &= ~(1 << 0);
        if (down(RETRO_DEVICE_ID_JOYPAD_LEFT))   k6 &= ~(1 << 1);
        if (down(RETRO_DEVICE_ID_JOYPAD_DOWN))   k6 &= ~(1 << 2);
        if (down(RETRO_DEVICE_ID_JOYPAD_UP))     k6 &= ~(1 << 3);
        // A/B mapping respects the swap_ab core option.
        const unsigned id_to_p_a = g_swap_ab ? RETRO_DEVICE_ID_JOYPAD_B
                                             : RETRO_DEVICE_ID_JOYPAD_A;
        const unsigned id_to_p_b = g_swap_ab ? RETRO_DEVICE_ID_JOYPAD_A
                                             : RETRO_DEVICE_ID_JOYPAD_B;
        if (down(id_to_p_b)) k6 &= ~(1 << 4); // P/ECE B = K64
        if (down(id_to_p_a)) k6 &= ~(1 << 5); // P/ECE A = K65
        // K5: bit3=SELECT bit4=START
        if (down(RETRO_DEVICE_ID_JOYPAD_SELECT)) k5 &= ~(1 << 3);
        if (down(RETRO_DEVICE_ID_JOYPAD_START))  k5 &= ~(1 << 4);
    }
    g_periph->portctrl.set_k5(k5);
    g_periph->portctrl.set_k6(k6);

    // -------- 2) CPU loop — one frame's worth of cycles ------------------
    // Mirror the fast-path inner loop in CpuRunner::run() but without any
    // pacing (libretro frontend handles wall-clock pacing).
    const std::uint64_t target =
        g_total_cycles + static_cast<std::uint64_t>(
            static_cast<double>(g_cached_cpu_hz) / TARGET_FPS);

    // Throttle do_tick().  do_tick() runs intc.poll() + a full peripheral
    // tick + a next-wake recompute; a Chrome WASM profile of the Web build
    // put that chain at ~87% of retro_run while the CPU emulation itself
    // (Cpu::step) was 0.3%.  do_tick() fires at most once per MIN_TICK_BURST
    // cycles; the peripheral tick is analytical (every timer catches up to
    // g_total_cycles in O(1)), so a coarser clamp loses NO emulated event —
    // only the interrupt-delivery instant moves later.  MIN_TICK_BURST is
    // the "piece_tick_burst" core option (default 4000) so the speed /
    // interrupt-accuracy trade-off can be tuned at runtime.
    const std::uint64_t MIN_TICK_BURST = g_tick_burst;
    const std::uint64_t EVENT_INTERVAL = g_tick_burst * 4;

    auto do_tick = [&]() {
        g_periph->tick(g_total_cycles);
        g_periph->intc.set_current_il(g_cpu->state.psr.il());
        g_periph->intc.poll();
        std::uint64_t w = g_periph->next_wake_cycle();
        std::uint64_t earliest = g_total_cycles + MIN_TICK_BURST;
        std::uint64_t latest   = g_total_cycles + EVENT_INTERVAL;
        g_next_timer_wake = (w == UINT64_MAX)
                            ? latest
                            : std::clamp(w, earliest, latest);
    };

    while (g_total_cycles < target && !g_cpu->state.fault) {
        std::uint64_t stop = std::min(g_next_timer_wake, target);
        if (g_burst_run) {
            g_cpu->run(g_total_cycles, stop);
        } else {
            while (!g_cpu->state.in_halt && !g_cpu->state.fault
                   && g_total_cycles < stop) {
                g_total_cycles += g_cpu->step();
            }
        }
        if (g_cpu->state.fault) break;

        if (g_total_cycles >= g_next_timer_wake) do_tick();

        if (g_cpu->state.in_halt) {
            const bool sleep = (g_cpu->state.halt_mode == CpuState::HaltMode::Slp);
            std::uint64_t wake = sleep ? g_periph->sleep_wake_cycle()
                                       : g_periph->next_wake_cycle();
            // Advance emulated time to the wake point and do_tick so
            // intc.poll() can assert the wake trap (the CPU unblocks only
            // from inside do_tick).  Coalesce closely-spaced wakes: clamp the
            // jump to at least MIN_TICK_BURST cycles so a burst of pending
            // events (audio DMA ~544 cycles/IRQ) does not call do_tick()
            // thousands of times per frame.  periph.tick() is analytical and
            // catches up every event up to g_total_cycles, so no event is
            // lost — only the IRQ-delivery instant moves up to MIN_TICK_BURST
            // cycles later, the same tolerance the running path accepts.
            const std::uint64_t raw  =
                (wake == UINT64_MAX) ? target : wake;
            const std::uint64_t advance_to = std::min(
                std::max(raw, g_total_cycles + MIN_TICK_BURST), target);
            g_total_cycles = advance_to;
            do_tick();
        }
    }

    // Re-cache CPU clock in case the kernel changed it mid-frame.  (Phase 2
    // will SET_SYSTEM_AV_INFO to inform the frontend.)
    g_cached_cpu_hz = g_periph->clk.cpu_clock_hz();

    // -------- 3) Video ---------------------------------------------------
    if (g_frame_pending) {
        g_periph->lcd.to_pixels(g_lcd_pixels);
        g_frame_pending = false;
    }
    // Always emit a frame (libretro expects video_cb every retro_run); on
    // frames with no LCD update we just resend the previous pixel buffer.
    for (int y = 0; y < FB_H; ++y)
        for (int x = 0; x < FB_W; ++x)
            g_video_pixels[y * FB_W + x] = kPalette[g_lcd_pixels[y][x] & 3];
    if (video_cb)
        video_cb(g_video_pixels, FB_W, FB_H, FB_W * sizeof(uint16_t));

    // -------- 3.5) Sync flash → SAVE_RAM buffer --------------------------
    // RetroArch may pull SAVE_RAM at any moment without notifying the core,
    // so g_srm_buffer must always reflect current flash contents.  The full
    // image was already copied in retro_load_game; here we only re-copy the
    // sectors the app has written since the previous frame.  The P/ECE
    // writes flash only on an explicit save, so any_dirty() is false on the
    // overwhelming majority of frames and this is a no-op — far cheaper than
    // the former unconditional 512 KB-4 MB full-image memcpy, which the
    // frontend's per-displayed-frame retro_run multiplier amplified further.
    if (!g_srm_buffer.empty()) {
        FlashDevice* fd       = g_bus->flash_device();
        const std::size_t ssz = fd->sector_size();
        if (ssz > 0 && fd->any_dirty()) {
            const std::uint8_t* mem = fd->mem_ptr();
            std::uint8_t*       dst = g_srm_buffer.data() + g_srm_header_bytes;
            fd->for_each_dirty_sector([&](std::uint32_t sector) {
                std::size_t off = static_cast<std::size_t>(sector) * ssz;
                if (off >= g_srm_flash_bytes)
                    return;
                std::memcpy(dst + off, mem + off,
                            std::min(ssz, g_srm_flash_bytes - off));
            });
            fd->clear_dirty();
        }
        // ssz == 0 → read-only FlatFlashRom: flash never changes, so the
        // retro_load_game copy stays valid and there is nothing to do.
    }

    // -------- 4) Audio drain → audio_batch_cb ---------------------------
    // RetroArch's Emscripten frontend paces the WHOLE main loop off the
    // audio block (the EMSCRIPTEN_AUDIO_*BLOCK build options): if the core
    // stops feeding audio, the WebAudio buffer starves and RetroArch spins
    // retro_run trying to refill it — pegging the host CPU at 100% while the
    // displayed frame rate collapses to ~30 fps.  The P/ECE emits no audio
    // at all on idle screens (system menu), so submitting "only when there
    // are samples" starves that pacing.  Always hand the frontend a steady
    // SAMPLE_RATE/fps stream: pop real samples, pad the shortfall with
    // silence.  An accumulator keeps the per-frame count balanced to the
    // exact 32000/60 = 533.33 average so the resampler sees no drift.
    if (audio_batch_cb) {
        static double audio_credit = 0.0;
        audio_credit += static_cast<double>(Sound::SAMPLE_RATE) / TARGET_FPS;
        std::size_t want = static_cast<std::size_t>(audio_credit);
        audio_credit -= static_cast<double>(want);
        if (want > AUDIO_DRAIN) want = AUDIO_DRAIN;   // defensive clamp

        std::size_t got = g_periph->sound.pop(g_audio_mono, want);
        // mono → stereo (duplicate L=R); pad [got, want) with silence.
        for (std::size_t i = 0; i < got; ++i) {
            g_audio_stereo[i * 2 + 0] = g_audio_mono[i];
            g_audio_stereo[i * 2 + 1] = g_audio_mono[i];
        }
        for (std::size_t i = got; i < want; ++i) {
            g_audio_stereo[i * 2 + 0] = 0;
            g_audio_stereo[i * 2 + 1] = 0;
        }
        audio_batch_cb(g_audio_stereo, want);
    }
}

// ---- Save state stubs (Phase 2) --------------------------------------------
RETRO_API size_t retro_serialize_size(void)                           { return 0; }
RETRO_API bool   retro_serialize(void*, size_t)                       { return false; }
RETRO_API bool   retro_unserialize(const void*, size_t)               { return false; }

// ---- Cheats / memory / region ----------------------------------------------
RETRO_API void   retro_cheat_reset(void)                              { /* no-op */ }
RETRO_API void   retro_cheat_set(unsigned, bool, const char*)         { /* no-op */ }

// SAVE_RAM: expose the flash device as a complete PFI image
// (PFIHEADER + flash bytes), not as raw flash.  This makes the .srm
// file directly readable by `pfar`, `fusepfi`, and other host-side
// PFI tools, so saved state can be inspected and edited offline as a
// regular PFI.  The header is copied verbatim from the original PFI
// in retro_load_game; flash bytes are mirrored from Sst39vf::mem_ at
// the end of every retro_run().
RETRO_API void* retro_get_memory_data(unsigned id)
{
    if (id != RETRO_MEMORY_SAVE_RAM) return nullptr;
    return g_srm_buffer.empty() ? nullptr : g_srm_buffer.data();
}

RETRO_API size_t retro_get_memory_size(unsigned id)
{
    if (id != RETRO_MEMORY_SAVE_RAM) return 0;
    return g_srm_buffer.size();
}

RETRO_API unsigned retro_get_region(void)                             { return RETRO_REGION_NTSC; }

} // extern "C"
