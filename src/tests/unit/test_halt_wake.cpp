// test_halt_wake.cpp — PiecePeripherals::halt_wake_cycle() waits only for
// events that can interrupt the CPU.
#include "bus.hpp"
#include "cpu.hpp"
#include "piece_peripherals.hpp"
#include <gtest/gtest.h>
#include <cstdint>

namespace {

class HaltWake : public ::testing::Test {
protected:
    Bus              bus;
    Cpu              cpu{bus};
    PiecePeripherals periph;

    HaltWake() {
        periph.attach(bus, cpu);
        // T16 Ch.0: slow.  T16 Ch.4: 4-clock period, like the USB clock.
        start_t16(0, 0x040147, 999);
        start_t16(4, 0x04014B, 3);
        periph.tick(0);
    }
    void start_t16(int ch, uint32_t clkctl, uint16_t crb) {
        const uint32_t base = 0x048180 + static_cast<uint32_t>(ch) * 8;
        bus.write8(clkctl, 0x08);      // clock A on, OSC3/1
        bus.write16(base + 2, crb);
        bus.write16(base + 6, 0x0001); // PRUN
    }
    void enable_ch0(uint8_t priority) {
        bus.write8(0x040266, priority); // P16T0
        bus.write8(0x040272, 0x04);     // E16TU0
    }
};

TEST_F(HaltWake, MaskedTimerIsSkipped) {
    enable_ch0(6);
    EXPECT_EQ(periph.next_wake_cycle(), periph.t16_ch[4].next_wake_cycle());
    EXPECT_EQ(periph.halt_wake_cycle(), periph.t16_ch[0].next_wake_cycle());
}

TEST_F(HaltWake, EnabledTimerIsNotSkipped) {
    enable_ch0(6);
    bus.write8(0x040268, 0x01); // P16T4
    bus.write8(0x040274, 0x08); // E16TC4: either compare source counts
    EXPECT_EQ(periph.halt_wake_cycle(), periph.t16_ch[4].next_wake_cycle());
}

TEST_F(HaltWake, PriorityZeroCountsAsMasked) {
    enable_ch0(0);
    EXPECT_GT(periph.halt_wake_cycle(), periph.t16_ch[0].next_wake_cycle());
}

} // namespace
