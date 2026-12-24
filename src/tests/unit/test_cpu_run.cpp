// test_cpu_run.cpp — Cpu::run() must be indistinguishable from a step() loop.
// Two machines get the same memory, registers and traps; one runs through
// step(), the other through run().
#include "bus.hpp"
#include "cpu.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace {

struct RecordingSink : DiagSink {
    std::vector<std::string> events;
    void report(const DiagEvent& e) override {
        events.push_back(std::string(e.category) + "@" + std::to_string(e.pc)
                         + ":" + e.detail);
    }
};

struct Machine {
    Bus           bus{0x40000, 0x80000};
    Cpu           cpu{bus};
    RecordingSink sink;
    uint64_t      total = 0;

    Machine() {
        cpu.set_diag(&sink);
        bus.set_diag(&sink);
    }
    void run_steps(uint64_t stop) {
        while (!cpu.state.in_halt && !cpu.state.fault && total < stop)
            total += static_cast<uint64_t>(cpu.step());
    }
    void run_burst(uint64_t stop) { cpu.run(total, stop); }
};

void expect_same(Machine& a, Machine& b) {
    const CpuState& s = a.cpu.state;
    const CpuState& t = b.cpu.state;
    for (int i = 0; i < 16; i++) EXPECT_EQ(s.r[i], t.r[i]) << "r" << i;
    EXPECT_EQ(s.pc, t.pc);
    EXPECT_EQ(s.sp, t.sp);
    EXPECT_EQ(s.alr, t.alr);
    EXPECT_EQ(s.ahr, t.ahr);
    EXPECT_EQ(s.psr.raw, t.psr.raw);
    EXPECT_EQ(s.pending_ext_count, t.pending_ext_count);
    EXPECT_EQ(s.in_delay_slot, t.in_delay_slot);
    EXPECT_EQ(s.delay_caller, t.delay_caller);
    EXPECT_EQ(s.deferred_trap_valid, t.deferred_trap_valid);
    EXPECT_EQ(s.in_halt, t.in_halt);
    EXPECT_EQ(s.halt_mode, t.halt_mode);
    EXPECT_EQ(s.fault, t.fault);
    EXPECT_EQ(a.total, b.total);
    EXPECT_EQ(a.bus.cycles, b.bus.cycles);
    EXPECT_EQ(a.sink.events, b.sink.events);
    EXPECT_EQ(0, std::memcmp(a.bus.iram_ptr(), b.bus.iram_ptr(), 0x2000));
    EXPECT_EQ(0, std::memcmp(a.bus.sram_ptr(), b.bus.sram_ptr(), a.bus.sram_size()));
}

void put16(uint8_t* p, uint32_t off, uint16_t v) {
    p[off]     = static_cast<uint8_t>(v);
    p[off + 1] = static_cast<uint8_t>(v >> 8);
}

} // namespace

// Random instruction streams with random burst lengths and random traps.
// Classes that end a stream early (class 0 and undefined opcodes) are made
// rarer; EXT and delayed branches stay frequent on purpose.
TEST(CpuRun, RandomStreamsMatchStep) {
    uint64_t executed = 0;
    unsigned deferred = 0, warned = 0;
    for (uint32_t seed = 0; seed < 4000; seed++) {
        SCOPED_TRACE("seed " + std::to_string(seed));
        std::mt19937 rng(seed);
        Machine a, b;
        const uint32_t base = (seed & 1) ? 0x1000u : 0x100000u; // IRAM / SRAM
        for (uint32_t off = 0; off < 0x800; off += 2) {
            uint16_t insn = static_cast<uint16_t>(rng());
            const uint32_t pick = rng() % 16;
            if (pick < 9)
                insn = static_cast<uint16_t>((insn & 0x1FFF) | (3u << 13)); // imm ALU
            else if (pick < 11)
                insn = static_cast<uint16_t>((insn & 0x1FFF) | (6u << 13)); // ext
            else if (pick < 13)                                              // jr**, short
                insn = static_cast<uint16_t>(0x0800 | (rng() % 10) << 9
                                             | (rng() & 1) << 8 | (rng() & 0x1F));
            // mac takes its repeat count from a register: with random contents
            // that is about a million iterations.  The generated bare-metal
            // suite covers it.
            if ((insn & 0xFF00) == 0xB200) insn = 0;
            for (Machine* m : {&a, &b})
                put16(base < 0x2000 ? m->bus.iram_ptr() + base : m->bus.sram_ptr(),
                      off, insn);
        }
        for (int i = 0; i < 16; i++) {
            const uint32_t v = 0x110000u + (rng() & 0xFFFCu);
            a.cpu.state.r[i] = b.cpu.state.r[i] = v;
        }
        for (Machine* m : {&a, &b}) {
            // Every trap vector points back into the stream.
            for (uint32_t v = 0; v < 72; v++)
                m->bus.write32(0x400 + v * 4, base + (v * 16 & 0x7FE));
            m->bus.cycles   = 0;
            m->cpu.state.sp = 0x130000;
            m->cpu.state.pc = base;
            m->cpu.state.psr.set_ie(true);
        }
        for (int burst = 0; burst < 60; burst++) {
            const uint64_t stop = a.total + 1 + rng() % 40;
            const uint64_t t0   = a.total;
            a.run_steps(stop);
            b.run_burst(stop);
            executed += a.total - t0;
            if (rng() % 4 == 0) {
                const int no = 16 + static_cast<int>(rng() % 56);
                const int lv = 1 + static_cast<int>(rng() % 7);
                a.cpu.assert_trap(no, lv);
                b.cpu.assert_trap(no, lv);
                deferred += a.cpu.state.deferred_trap_valid;
            }
            if (a.cpu.state.fault) break;
        }
        warned += !a.sink.events.empty();
        expect_same(a, b);
        if (HasFailure()) return;
    }
    // Guard against the generator degenerating into streams that do nothing.
    EXPECT_GT(executed, 150'000u);
    EXPECT_GT(deferred, 50u);
    EXPECT_GT(warned, 50u);
}

// An instruction that reprograms the wait states changes the cost of the very
// next fetch, in the middle of a burst.
TEST(CpuRun, WaitStateChangeMidBurst) {
    Machine a, b;
    for (Machine* m : {&a, &b}) {
        Bus* bus = &m->bus;
        bus->register_io(0x048128, {
            nullptr,
            [bus](uint32_t, uint16_t v) {
                bus->set_sram_wait(v & 7);
                bus->set_bus_clock_div(2);
            }});
        uint8_t* p = bus->sram_ptr();
        put16(p, 0, 0x0000);              // nop
        put16(p, 2, 0x3800 | 1 << 4 | 2); // ld.h [%r1], %r2
        for (uint32_t off = 4; off < 64; off += 2) put16(p, off, 0x0000);
        m->cpu.state.r[1] = 0x048128;
        m->cpu.state.r[2] = 7;
        m->cpu.state.pc   = 0x100000;
    }
    a.run_steps(200);
    b.run_burst(200);
    EXPECT_EQ(a.bus.sram_wait(), 7) << "store did not reach the handler";
    expect_same(a, b);
}

// An SP write in the slot of call.d only warns, so run() must not treat it as
// an ordinary safe slot instruction.
TEST(CpuRun, SpWriteInCallSlotStillWarns) {
    Machine a, b;
    for (Machine* m : {&a, &b}) {
        put16(m->bus.sram_ptr(), 0, 0x0701); // call.d %r1
        put16(m->bus.sram_ptr(), 2, 0x8001); // add %sp, 1
        m->cpu.state.r[1] = 0x100100;
        m->cpu.state.sp   = 0x130000;
        m->cpu.state.pc   = 0x100000;
    }
    a.run_steps(30);
    b.run_burst(30);
    ASSERT_EQ(a.sink.events.size(), 1u);
    EXPECT_NE(a.sink.events[0].find("delay_slot_sp_clobber"), std::string::npos);
    expect_same(a, b);
}

TEST(CpuRun, RequestStopEndsBurstAfterCurrentInstruction) {
    Machine m;
    Cpu* cpu = &m.cpu;
    m.bus.register_io(0x048128, {
        nullptr, [cpu](uint32_t, uint16_t) { cpu->request_stop(); }});
    put16(m.bus.sram_ptr(), 2, 0x3800 | 1 << 4 | 2); // nop; ld.h [%r1], %r2; nop...
    m.cpu.state.r[1] = 0x048128;
    m.cpu.state.pc   = 0x100000;
    m.run_burst(100);
    EXPECT_EQ(m.cpu.state.pc, 0x100004u);
    EXPECT_LT(m.total, 100u);
    m.run_burst(100);                   // the request does not stick
    EXPECT_GE(m.total, 100u);
}

TEST(CpuRun, StopsOnHaltAndHonoursBudget) {
    Machine m;
    put16(m.bus.sram_ptr(), 4, 0x0080); // nop, nop, halt
    m.cpu.state.pc = 0x100000;
    m.run_burst(1);                     // one instruction already exceeds this
    EXPECT_EQ(m.cpu.state.pc, 0x100002u);
    EXPECT_EQ(m.total, 3u);
    m.run_burst(1000);
    EXPECT_TRUE(m.cpu.state.in_halt);
    EXPECT_EQ(m.cpu.state.pc, 0x100006u);
    m.run_burst(1000);                  // halted: no progress
    EXPECT_EQ(m.total, 9u);
}
