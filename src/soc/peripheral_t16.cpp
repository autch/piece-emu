#include "peripheral_t16.hpp"
#include "peripheral_clkctl.hpp"
#include "bus.hpp"
#include <algorithm>

static constexpr uint32_t T16_BASE = 0x048180;

// Number of input clocks until the compare match with `cmp` takes effect, i.e.
// until the clock that moves TC on from `cmp`.
//
// S1C33209 Technical Manual (FUNCTION PART) III-4, fig. 4.2 and 4.3: with
// CRB = 5 the counter runs 0,1,2,3,4,5,0,...  Compare match B, its interrupt
// and the counter reset are one event on the 5 -> 0 edge, once per CRB+1
// clocks.  Compare match A likewise occurs as TC leaves CRA.
//
// tick() and refresh_wake() both use this, so the predicted wake point is the
// exact clock on which tick() raises the interrupt.
uint64_t Timer16bit::counts_to_match(uint16_t cmp) const
{
    if (crb_ == 0) // free-running: wraps at 0x10000
        return static_cast<uint64_t>(static_cast<uint16_t>(cmp - tc_)) + 1u;
    // TC above CRB (register rewritten while counting) resets on the next clock.
    const uint64_t tc = std::min(tc_, crb_);
    return (tc <= cmp) ? cmp - tc + 1u
                       : static_cast<uint64_t>(crb_) + 1u - tc + cmp + 1u;
}

// Recompute cached_wake_ from current state.
//
// TC always counts 0 -> CRB -> 0 (period = CRB+1).  CRA never resets TC.
// SELFM (CTL bit 6) only selects the fine mode of the TMx output waveform; it
// does not change which register resets TC, and its effect on the output pin
// is not modelled.
void Timer16bit::refresh_wake()
{
    cached_wake_ = UINT64_MAX;
    if (!(ctl_ & 0x01)) return;
    uint64_t cpc = cycles_per_count();
    if (cpc == 0) return;

    uint64_t counts = UINT64_MAX;
    if (crb_ != 0)      counts = counts_to_match(crb_);
    if (cra_reachable()) counts = std::min(counts, counts_to_match(cra_));
    // The first pending count is due at next_tick_cycle_ itself.
    if (counts != UINT64_MAX)
        cached_wake_ = next_tick_cycle_ + (counts - 1u) * cpc;
}

uint64_t Timer16bit::cycles_per_count() const
{
    uint32_t gen = clk_->config_gen();
    if (gen != cpc_gen_) {
        int cksl = (ctl_ >> 3) & 1;
        uint32_t hz = clk_->t16_clock_hz(ch_, cksl);
        cached_cpc_ = (hz == 0) ? 0
                                 : (clk_->cpu_clock_hz() + hz - 1) / hz;
        cpc_gen_ = gen;
    }
    return cached_cpc_;
}

void Timer16bit::raise_cra()
{
    // T16_CRA sources are at even IrqSource slots per channel pair
    int base = static_cast<int>(InterruptController::IrqSource::T16_CRA0);
    intc_->raise(static_cast<InterruptController::IrqSource>(base + ch_ * 2));
}

void Timer16bit::raise_crb()
{
    int base = static_cast<int>(InterruptController::IrqSource::T16_CRB0);
    intc_->raise(static_cast<InterruptController::IrqSource>(base + ch_ * 2));
}

void Timer16bit::reset()
{
    cra_              = 0;
    crb_              = 0;
    tc_               = 0;
    ctl_              = 0;
    next_tick_cycle_  = 0;
    cached_cpc_       = 0;
    cpc_gen_          = UINT32_MAX;
    cached_wake_      = UINT64_MAX;
    update_active(false); // PRUN cleared
}

void Timer16bit::update_active(bool now_running)
{
    if (!active_mask_) return;
    if (now_running) *active_mask_ |=  active_bit_;
    else             *active_mask_ &= ~active_bit_;
}

void Timer16bit::attach(Bus& bus,
                         InterruptController& intc,
                         const ClockControl& clk)
{
    intc_ = &intc;
    clk_  = &clk;

    uint32_t base = T16_BASE + static_cast<uint32_t>(ch_) * 8;

    // base+0: rCRA (16-bit)
    bus.register_io(base, {
        [this](uint32_t) -> uint16_t { return cra_; },
        [this](uint32_t, uint16_t v)  { cra_ = v; refresh_wake(); }
    });

    // base+2: rCRB (16-bit)
    bus.register_io(base + 2, {
        [this](uint32_t) -> uint16_t { return crb_; },
        [this](uint32_t, uint16_t v)  { crb_ = v; refresh_wake(); }
    });

    // base+4: rTC (16-bit)
    bus.register_io(base + 4, {
        [this](uint32_t) -> uint16_t { return tc_; },
        [this](uint32_t, uint16_t v)  { tc_ = v; refresh_wake(); }
    });

    // base+6: rT16CTL (lo byte), Dummy (hi byte)
    bus.register_io(base + 6, {
        [this](uint32_t) -> uint16_t {
            return static_cast<uint16_t>(ctl_);
        },
        [this](uint32_t, uint16_t v) {
            uint8_t val = static_cast<uint8_t>(v);
            // PRESET bit: reset TC to 0 immediately
            if (val & 0x02) {
                tc_ = 0;
                next_tick_cycle_ = 0;
            }
            bool was_running = (ctl_ & 0x01) != 0;
            ctl_ = val & ~0x02u; // PRESET is self-clearing
            bool now_running = (ctl_ & 0x01) != 0;
            if (was_running != now_running) update_active(now_running);
            refresh_wake();
        }
    });
}

uint64_t Timer16bit::next_wake_cycle() const
{
    // Return pre-computed value; updated by tick() and register-write handlers.
    return cached_wake_;
}

void Timer16bit::tick(uint64_t cpu_cycles)
{
    if (!(ctl_ & 0x01)) return; // PRUN = 0
    // Check the time gate before cycles_per_count().  cycles_per_count()
    // was accounting for 2.2% of runtime (2.75B calls in silent-app gprof);
    // the vast majority of those calls were for ticks where no timer count
    // was due, and the result would be discarded immediately below.
    if (cpu_cycles < next_tick_cycle_) return;

    uint64_t cpc = cycles_per_count();
    if (cpc == 0) return; // clock stopped

    // Number of timer counts to process this tick.
    uint64_t counts = (cpu_cycles - next_tick_cycle_) / cpc + 1;
    next_tick_cycle_ += counts * cpc;

    // Evaluate both matches before moving TC.  ISR flags are sticky, so one
    // raise covers any number of matches inside this window.
    const bool cra_match = cra_reachable() && counts >= counts_to_match(cra_);
    const bool crb_match = crb_ != 0 && counts >= counts_to_match(crb_);

    if (crb_ != 0) {
        const uint64_t period = static_cast<uint64_t>(crb_) + 1u;
        tc_ = static_cast<uint16_t>((std::min(tc_, crb_) + counts) % period);
    } else {
        tc_ = static_cast<uint16_t>(tc_ + counts); // free-running
    }

    if (cra_match) raise_cra();
    if (crb_match) raise_crb();

    // Update cached wake point so next_wake_cycle() is free.
    refresh_wake();
}
