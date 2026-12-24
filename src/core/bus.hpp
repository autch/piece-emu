#pragma once
#include "build_config.hpp"
#include "diag.hpp"
#include "flash_device.hpp"
#include <cstdint>
#include <array>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// ============================================================================
// Watchpoints
// ============================================================================

enum class WpType { WRITE, READ, RW };

struct Watchpoint {
    uint32_t addr;
    uint32_t size = 4;
    WpType   type = WpType::WRITE;
};

// Callback signature: (watchpoint, accessed_addr, value, width_bytes, is_write)
using WpCallback = std::function<void(const Watchpoint&, uint32_t, uint32_t, int, bool)>;

// ============================================================================
// Bus — BCU (Bus Control Unit) for S1C33209
//
// Address space (28-bit):
//   0x000000–0x001FFF  Internal RAM 8 KB (16-bit, 0 wait)
//   0x002000–0x002FFF  Internal RAM mirror
//   0x030000–0x04FFFF  Peripheral registers (16-bit)
//   0x060000–0x07FFFF  Semihosting port (handled before BCU dispatch)
//   0x100000–0x12FFFF  External SRAM 256 KB (16-bit, configurable wait)
//   0x0C00000–...       External Flash (16-bit, configurable wait)
//
// Wait cycle model (BCU):
//   Internal IRAM:    always 0 wait — charged as 1 cycle / fetch (base exec)
//   External (16-bit device):
//     insn fetch  = wait + 1 cycles  (charged by fetch16; was previously free)
//     byte  read  = wait + 1 cycles
//     byte  write = wait + 2 cycles
//     half  read  = wait + 1 cycles
//     half  write = wait + 2 cycles
//     word  read  = (wait + 1) * 2 cycles  (two 16-bit accesses)
//     word  write = (wait + 2) * 2 cycles
//
// All wait cycles accumulate into Bus::cycles.  Cpu::step() captures the
// delta across one instruction and returns it; runners add it to total_cycles
// so timers see accurate wall-time progression.
// ============================================================================

// I/O handler pair — one per 2-byte aligned I/O register.
//
// write_byte is an optional byte-precise specialization.  When present,
// Bus::write8 calls it instead of `write`.  This matters for halfword
// slots that map two independent byte registers (e.g. CLKSEL_T8 at
// 0x40146 + CLKCTL_T16_0 at 0x40147): without write_byte, a `write8(0x40146, v)`
// goes through the halfword `write` callback which can't tell a byte
// write from a halfword write with high byte 0, and ends up clobbering
// the adjacent byte with 0.
struct IoHandler {
    // Default-initialised to empty (=null) std::function.  Made explicit so
    // existing brace-init sites that only pass {read, write} reliably get
    // an empty `write_byte` field across compilers (MSVC Release in
    // particular was sensitive to the implicit aggregate value-init here).
    std::function<uint16_t(uint32_t addr)>           read       = {};
    std::function<void(uint32_t addr, uint16_t val)> write      = {};
    std::function<void(uint32_t addr, uint8_t  val)> write_byte = {};
};

class Bus {
public:
    // Fixed hardware addresses (S1C33209 internal / memory-map constants)
    static constexpr uint32_t IRAM_BASE   = 0x000000;
    static constexpr uint32_t IRAM_SIZE   = 0x002000; // 8 KB (internal, fixed)
    static constexpr uint32_t SRAM_BASE   = 0x100000; // external SRAM start
    static constexpr uint32_t SRAM_WINDOW = 0x100000; // BCU-decoded window: 1 MB (0x100000–0x1FFFFF)
    static constexpr uint32_t FLASH_BASE    = 0xC00000; // external Flash start
    // Area 1: 0x030000–0x05FFFF.  I/O registers live at 0x040000–0x04FFFF;
    // 0x030000–0x03FFFF and 0x050000–0x05FFFF are mirrors of that window.
    // io_pages_ is indexed relative to IOREG_BASE after mirror normalization.
    static constexpr uint32_t AREA1_BASE    = 0x030000; // Area 1 start (includes mirrors)
    static constexpr uint32_t AREA1_END     = 0x060000; // Area 1 end (exclusive)
    static constexpr uint32_t IOREG_BASE    = 0x040000; // canonical I/O base
    static constexpr uint32_t IOREG_SIZE    = 0x010000; // 64 KB actual I/O window
    // Semihosting sits above Area 1 and is not subject to mirroring.
    static constexpr uint32_t SEMIHOST_BASE = 0x060000;
    static constexpr uint32_t SEMIHOST_SIZE = 0x020000; // 0x060000–0x07FFFF
    // Total I/O handler span: IOREG_BASE to end of semihosting (0x040000–0x07FFFF)
    static constexpr uint32_t IOHANDLER_SPAN = (SEMIHOST_BASE + SEMIHOST_SIZE) - IOREG_BASE;

    // I/O handlers are stored in a two-level page table.  Each page covers
    // 256 bytes (128 halfword slots); only pages that actually have a handler
    // registered are allocated.  The S1C33209 peripherals occupy a handful of
    // pages (0x0401xx, 0x0402xx, 0x0481xx, plus 0x0600xx for semihosting), so
    // this needs ~50 KB instead of the ~12 MB a flat per-halfword table of
    // IoHandler (three std::function each) would take.
    static constexpr uint32_t IO_PAGE_SHIFT = 7;                       // slots per page = 128
    static constexpr uint32_t IO_PAGE_SLOTS = 1u << IO_PAGE_SHIFT;
    static constexpr uint32_t IO_NUM_SLOTS  = IOHANDLER_SPAN / 2;
    static constexpr uint32_t IO_NUM_PAGES  = IO_NUM_SLOTS >> IO_PAGE_SHIFT;

    // External memory sizes — set by constructor; vary by hardware revision.
    // Standard P/ECE: sram=256 KB, flash=1 MB.  2 MB Flash mod also exists.
    std::size_t sram_size()  const { return sram_.size(); }
    std::size_t flash_size() const { return flash_device_->size(); }

    // Access the installed flash device.  Always non-null after construction.
    FlashDevice*       flash_device()       { return flash_device_.get(); }
    const FlashDevice* flash_device() const { return flash_device_.get(); }

    // Replace the flash device (e.g., swap the default FlatFlashRom for an
    // Sst39vf with full CFI / write semantics).  Must be called BEFORE
    // pfi_load() so that the new device receives the loaded image.
    void install_flash_device(std::unique_ptr<FlashDevice> dev) {
        flash_device_ = std::move(dev);
        invalidate_fetch_window();
    }

    // External area wait cycles (default: 2 for SRAM, 2 for Flash —
    // matches the P/ECE kernel's 24 MHz BCU programming.  BCU register
    // writes from the kernel will overwrite these at boot.)
    //
    // These are RAW BCU register values, counted in BCU_CLK (BCLK) cycles.
    // The CPU-cycle cost of an access depends on bus_clock_div below.
    //
    // Set only through the setters: fetch_window() caches a cost derived from
    // these values and has to be invalidated when they change.
    int  sram_wait()  const { return sram_wait_; }
    int  flash_wait() const { return flash_wait_; }
    void set_sram_wait(int w)  { sram_wait_  = w; invalidate_fetch_window(); }
    void set_flash_wait(int w) { flash_wait_ = w; invalidate_fetch_window(); }

    // P/ECE external bus clock — rated for ~24 MHz, independent of CPU.
    // Frontends divide cpu_clock_hz / PIECE_BCLK_HZ to get bus_clock_div.
    static constexpr uint32_t PIECE_BCLK_HZ = 24'000'000;

    // External-memory cycle-cost: (wait + 1) BCU cycles per read, (wait + 2)
    // per write.  On P/ECE the BCU clock is independent of the CPU clock
    // (P/ECE's external bus is rated for ~24 MHz peak BCLK regardless of
    // whether the CPU is at 24 MHz or in 48 MHz "turbo" mode), so when the
    // CPU runs faster than BCLK each BCU cycle costs more than one CPU cycle.
    //
    // bus_clock_div is the integer ratio CPU_CLK / BCLK, clamped to >= 1:
    //   CPU @ 24 MHz  → 1  (one BCU cycle = one CPU cycle)
    //   CPU @ 48 MHz  → 2  (one BCU cycle = two CPU cycles)
    //   CPU @ < 24 MHz → 1 (when CPU is slower than BCLK we don't go
    //                       sub-cycle; the external access still takes a
    //                       full BCU cycle of real time, which the slow CPU
    //                       can fit in fewer of its own cycles)
    //
    // Frontends (or peripheral_clkctl) update bus_clock_div on every CPU
    // clock change via set_bus_clock_div().  Default 1 matches the 24 MHz
    // boot state and unit-test expectations.
    int bus_clock_div() const { return bus_clock_div_; }

    void set_bus_clock_div(int div) {
        bus_clock_div_ = (div < 1) ? 1 : div;
        invalidate_fetch_window();
    }

    // External-memory cycle-cost helpers.  Inlined so the bus hot paths
    // see a single integer multiply with a near-constant operand.
    //   read:   (wait + 1) BCU cycles  × bus_clock_div
    //   write:  (wait + 2) BCU cycles  × bus_clock_div
    int ext_read_cycles(int wait) const {
        return (wait + 1) * bus_clock_div_;
    }
    int ext_write_cycles(int wait) const {
        return (wait + 2) * bus_clock_div_;
    }

    // Cycle counter (incremented by each access)
    uint32_t cycles = 0;

    // Debug: current CPU PC for watchpoint logging (set by emulator main loop)
    uint32_t debug_pc = 0;

    // Attach a diagnostic sink (optional; defaults to StderrDiagSink).
    // The Bus never owns the sink pointer.
    void set_diag(DiagSink* sink) { diag_ = sink ? sink : &default_sink_; }

    // Returns true (and clears the flag) if a bus-level fault occurred since
    // the last call.  Cpu::step() polls this after each dispatch to halt the CPU.
    bool fault_pending() const { return fault_pending_; }
    bool take_fault() { bool f = fault_pending_; fault_pending_ = false; return f; }

    // ---- Watchpoints --------------------------------------------------------
    // add_watchpoint: addr/size define the monitored byte range; type selects
    // which access kind fires the callback.  Multiple watchpoints may be added.
    //
    // Under PIECE_MINIMAL the whole facility compiles out: the API stays so
    // callers build unchanged, but adding a watchpoint is a no-op and
    // has_watchpoints() is a constant false, which lets the compiler drop the
    // per-access checks from every SRAM read/write.
#if PIECE_MINIMAL
    void add_watchpoint(uint32_t, uint32_t = 4, WpType = WpType::WRITE) {}
    void remove_watchpoint(uint32_t, uint32_t, WpType) {}
    void clear_watchpoints() {}
    void set_wp_callback(WpCallback) {}
    static constexpr bool has_watchpoints() { return false; }
#else
    void add_watchpoint(uint32_t addr, uint32_t size = 4,
                        WpType type = WpType::WRITE);
    // Remove the watchpoint that exactly matches addr+size+type.
    void remove_watchpoint(uint32_t addr, uint32_t size, WpType type);
    void clear_watchpoints();
    void set_wp_callback(WpCallback cb) { wp_cb_ = std::move(cb); }
    bool has_watchpoints() const { return !watchpoints_.empty(); }
#endif

    // ---- Shadow SRAM --------------------------------------------------------
    // Returns the PC of the last instruction that wrote to the given SRAM
    // address, or 0xFFFF'FFFF if the byte has never been written since reset
    // (always 0xFFFF'FFFF under PIECE_MINIMAL, which drops the 4-bytes-per-
    // SRAM-byte shadow array).  The shadow is only updated while at least
    // one watchpoint is active.
    uint32_t shadow_last_writer(uint32_t addr) const;

    // sram_size:  external SRAM in bytes (default 256 KB — standard P/ECE)
    // flash_size: external Flash in bytes (default 512 KB — standard P/ECE;
    //             use 0x100000 for 1 MB or 0x200000 for 2 MB Flash-modded units)
    //             backed by a read-only FlatFlashRom.
    explicit Bus(std::size_t sram_size  = 0x040000,
                 std::size_t flash_size = 0x080000);

    // Same, but with a caller-supplied flash device (e.g. an Sst39vf).
    // Prefer this over the size-based constructor + install_flash_device():
    // that sequence briefly holds two full flash images at once.
    Bus(std::size_t sram_size, std::unique_ptr<FlashDevice> flash);

    // Load data into flash ROM
    void load_flash(uint32_t offset, const uint8_t* data, std::size_t size);

    // Load data into SRAM
    void load_sram(uint32_t offset, const uint8_t* data, std::size_t size);

    // Register an I/O handler (addr must be in IOREG_BASE range, 2-byte aligned)
    void register_io(uint32_t addr, IoHandler handler);

    // ---- Data access (full BCU dispatch, may trigger I/O, accrues cycles) ----
    uint8_t  read8 (uint32_t addr);
    uint16_t read16(uint32_t addr);
    uint32_t read32(uint32_t addr);
    void write8 (uint32_t addr, uint8_t  val);
    void write16(uint32_t addr, uint16_t val);
    void write32(uint32_t addr, uint32_t val);

    // ---- Instruction fetch (internal RAM + SRAM + Flash; charges cycles) ----
    // IRAM fetch  → cycles += 1                          (0-wait + 1 base exec cycle)
    // SRAM fetch  → cycles += ext_read_cycles(sram_wait)  (BCU-clock cost; ×2 in x2 mode)
    // Flash fetch → cycles += ext_read_cycles(flash_wait)
    // Unknown region → cycles += 1, returns 0xFFFF
    uint16_t fetch16(uint32_t addr);

    // Same result and cycle charge as fetch16(), through a cached
    // {host pointer, guest range, cycle cost} of the region being executed.
    // Only Cpu::run() uses it.  Everything the cache depends on (wait states,
    // clock ratio, flash device) is changed through setters that invalidate it.
    uint16_t fetch_window(uint32_t addr) {
        const uint32_t off = (addr & 0x0FFF'FFFEu) - fw_base_;
        if (off < fw_len_) [[likely]] {
            cycles += fw_cost_;
            return static_cast<uint16_t>(fw_ptr_[off] | (fw_ptr_[off + 1] << 8));
        }
        return fetch_refill(addr);
    }
    void invalidate_fetch_window() { fw_len_ = 0; }

    // Raw pointer into internal RAM (for ELF load / debug)
    uint8_t*       iram_ptr()       { return iram_.data(); }
    uint8_t*       sram_ptr()       { return sram_.data(); }
    const uint8_t* sram_ptr() const { return sram_.data(); }

private:
    int sram_wait_     = 2;
    int flash_wait_    = 2;
    int bus_clock_div_ = 1;

    // Fetch window (see fetch_window()); fw_len_ == 0 means empty.
    const uint8_t* fw_ptr_  = nullptr;
    uint32_t       fw_base_ = 0;
    uint32_t       fw_len_  = 0;
    uint32_t       fw_cost_ = 0;
    uint16_t fetch_refill(uint32_t addr);

    std::vector<uint8_t> iram_;
    std::vector<uint8_t> sram_;
    std::unique_ptr<FlashDevice> flash_device_;

    // Sparse I/O handler table (see IO_PAGE_SHIFT).  Slot index is
    // (canonical_addr - IOREG_BASE) / 2.
    using IoPage = std::array<IoHandler, IO_PAGE_SLOTS>;
    std::array<std::unique_ptr<IoPage>, IO_NUM_PAGES> io_pages_;

    // Handler slot for a canonical (mirror-normalized) I/O address, or
    // nullptr when no handler page covers it.
    const IoHandler* io_slot(uint32_t norm) const {
        uint32_t idx = (norm - IOREG_BASE) >> 1;
        if (idx >= IO_NUM_SLOTS) return nullptr;
        const IoPage* pg = io_pages_[idx >> IO_PAGE_SHIFT].get();
        return pg ? &(*pg)[idx & (IO_PAGE_SLOTS - 1)] : nullptr;
    }

#if !PIECE_MINIMAL
    // Shadow SRAM: parallel to sram_, one PC entry per byte.
    // Initialised to 0xFFFF'FFFF ("never written").
    std::vector<uint32_t> shadow_sram_;

    // Watchpoint list and callback.
    std::vector<Watchpoint> watchpoints_;
    WpCallback              wp_cb_;
#endif

    StderrDiagSink default_sink_;
    DiagSink*      diag_         = &default_sink_;
    bool           fault_pending_ = false;

    enum class Region { IRAM, SRAM, FLASH, IO, NONE };
    Region classify(uint32_t addr) const;

    // Watchpoint helpers.  Hot paths guard every call with has_watchpoints().
#if PIECE_MINIMAL
    void fire_wp(uint32_t, uint32_t, int, bool) {}
    void update_shadow(uint32_t, int) {}
#else
    void fire_wp(uint32_t addr, uint32_t val, int width, bool is_write);
    void update_shadow(uint32_t sram_off, int width); // record debug_pc
#endif

    uint8_t* ptr_for(uint32_t addr, std::size_t size);
    const uint8_t* cptr_for(uint32_t addr, std::size_t size) const;
};
