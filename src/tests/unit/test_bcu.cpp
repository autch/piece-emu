// test_bcu.cpp — Layer 1: BCU address decode and memory access unit tests
// Tests that the Bus correctly routes reads/writes to the right regions,
// and that cycle counts are accumulated correctly.
#include "bus.hpp"
#include <gtest/gtest.h>
#include <cstdint>
#include <memory>
#include <stdexcept>

class BcuFixture : public ::testing::Test {
protected:
    Bus bus;
    BcuFixture() : bus(0x80000 /* 512 KB flash */) {
        bus.set_sram_wait(3);
        bus.set_flash_wait(3);
        // These tests exercise the raw 1:1 BCU semantics (wait register
        // value → CPU cycles).  The Bus default bus_clock_div = 1 already
        // gives that, but pin it explicitly to keep the tests independent
        // of any future change to the default.
        bus.set_bus_clock_div(1);
    }
};

// ---- IRAM region ----

TEST_F(BcuFixture, Iram_Write8_Read8) {
    bus.write8(0x000010, 0xAB);
    EXPECT_EQ(bus.read8(0x000010), 0xAB);
}

TEST_F(BcuFixture, Iram_Write16_Read16) {
    bus.write16(0x000100, 0x1234);
    EXPECT_EQ(bus.read16(0x000100), 0x1234);
}

TEST_F(BcuFixture, Iram_Write32_Read32) {
    bus.write32(0x000200, 0xDEADBEEF);
    EXPECT_EQ(bus.read32(0x000200), 0xDEADBEEFu);
}

TEST_F(BcuFixture, Iram_NoCycles) {
    bus.cycles = 0;
    bus.write8(0x000000, 0x55);
    bus.read8(0x000000);
    EXPECT_EQ(bus.cycles, 0u); // internal RAM = 0 wait, no cycle charge
}

TEST_F(BcuFixture, Iram_Mirror_Read8) {
    // 0x002000–0x002FFF mirrors internal RAM
    bus.write8(0x000010, 0x77);
    EXPECT_EQ(bus.read8(0x002010), 0x77);
}

// ---- SRAM region ----

TEST_F(BcuFixture, Sram_Write8_Read8) {
    bus.write8(0x100000, 0x42);
    EXPECT_EQ(bus.read8(0x100000), 0x42);
}

TEST_F(BcuFixture, Sram_Read8_AccruesCycles) {
    bus.cycles = 0;
    bus.write8(0x100000, 0);
    // write8 to SRAM: sram_wait + 2 = 5 cycles
    uint32_t after_write = bus.cycles;
    bus.read8(0x100000);
    // read8 from SRAM: sram_wait + 1 = 4 cycles
    EXPECT_EQ(bus.cycles, after_write + 4u);
}

TEST_F(BcuFixture, Sram_Read32_AccruesCycles) {
    bus.cycles = 0;
    bus.read32(0x100000);
    // read32 from SRAM: (sram_wait + 1) * 2 = 8 cycles
    EXPECT_EQ(bus.cycles, 8u);
}

TEST_F(BcuFixture, Sram_Write16_Read16) {
    bus.write16(0x100002, 0xBEEF);
    EXPECT_EQ(bus.read16(0x100002), 0xBEEFu);
}

// ---- Flash region ----

TEST_F(BcuFixture, Flash_LoadAndRead8) {
    uint8_t data[] = {0x11, 0x22, 0x33, 0x44};
    bus.load_flash(0, data, 4);
    EXPECT_EQ(bus.read8(0xC00000), 0x11);
    EXPECT_EQ(bus.read8(0xC00001), 0x22);
    EXPECT_EQ(bus.read8(0xC00002), 0x33);
    EXPECT_EQ(bus.read8(0xC00003), 0x44);
}

TEST_F(BcuFixture, Flash_Read16_LittleEndian) {
    uint8_t data[] = {0x34, 0x12};
    bus.load_flash(0, data, 2);
    EXPECT_EQ(bus.read16(0xC00000), 0x1234);
}

TEST_F(BcuFixture, Flash_Read8_AccruesCycles) {
    bus.cycles = 0;
    bus.read8(0xC00000);
    // flash_wait + 1 = 4
    EXPECT_EQ(bus.cycles, 4u);
}

TEST_F(BcuFixture, Flash_Read32_AccruesCycles) {
    bus.cycles = 0;
    bus.read32(0xC00000);
    // (flash_wait + 1) * 2 = 8
    EXPECT_EQ(bus.cycles, 8u);
}

// ---- Fetch (charges base 1 + region wait) ----

TEST_F(BcuFixture, Fetch_Iram_ChargesOneCycle) {
    bus.write16(0x000000, 0xABCD);
    bus.cycles = 0;
    EXPECT_EQ(bus.fetch16(0x000000), 0xABCD);
    EXPECT_EQ(bus.cycles, 1u); // IRAM: 0 wait + 1 base
}

TEST_F(BcuFixture, Fetch_Sram_ChargesWaitPlusOne) {
    bus.write16(0x100000, 0xCAFE);
    bus.cycles = 0;
    EXPECT_EQ(bus.fetch16(0x100000), 0xCAFEu);
    EXPECT_EQ(bus.cycles, 4u); // sram_wait (3) + 1
}

TEST_F(BcuFixture, Fetch_Flash_ChargesWaitPlusOne) {
    uint8_t data[] = {0x34, 0x12};
    bus.load_flash(0, data, 2);
    bus.cycles = 0;
    EXPECT_EQ(bus.fetch16(0xC00000), 0x1234);
    EXPECT_EQ(bus.cycles, 4u); // flash_wait (3) + 1
}

// ---- Unmapped region returns open-bus ----

TEST_F(BcuFixture, Unmapped_Read8_ReturnsFF) {
    EXPECT_EQ(bus.read8(0x800000), 0xFF);
}

TEST_F(BcuFixture, Unmapped_Read16_ReturnsFFFF) {
    EXPECT_EQ(bus.read16(0x800000), 0xFFFFu);
}

// ---- 28-bit address masking ----

TEST_F(BcuFixture, AddressMask_28bit) {
    // 0x10000000 should alias to 0x0000000 (IRAM after masking)
    bus.write8(0x000000, 0xCC);
    EXPECT_EQ(bus.read8(0x10000000), 0xCC);
}

// ---- IO handler registration and dispatch ----

TEST_F(BcuFixture, IO_RegisterAndRead) {
    uint16_t reg_val = 0x5A5A;
    bus.register_io(0x030000, {
        [&](uint32_t) -> uint16_t { return reg_val; },
        nullptr
    });
    EXPECT_EQ(bus.read16(0x030000), 0x5A5A);
}

TEST_F(BcuFixture, IO_RegisterAndWrite) {
    uint16_t written = 0;
    bus.register_io(0x030002, {
        nullptr,
        [&](uint32_t, uint16_t v) { written = v; }
    });
    bus.write16(0x030002, 0x1234);
    EXPECT_EQ(written, 0x1234u);
}

TEST_F(BcuFixture, IO_UnregisteredRead_ReturnsFF) {
    EXPECT_EQ(bus.read16(0x030010), 0xFFFFu);
}

// ---- Sparse IO page table ----

TEST_F(BcuFixture, IO_PagesAreIndependent) {
    // Handlers on two different 256-byte pages (INTC-ish 0x040260 and
    // HSDMA-ish 0x048120) must both dispatch, and an unregistered slot in
    // an allocated page as well as an address in an unallocated page must
    // read as open bus.
    bus.register_io(0x040260, { [](uint32_t) -> uint16_t { return 0x1111; }, nullptr });
    bus.register_io(0x048120, { [](uint32_t) -> uint16_t { return 0x2222; }, nullptr });
    EXPECT_EQ(bus.read16(0x040260), 0x1111u);
    EXPECT_EQ(bus.read16(0x048120), 0x2222u);
    EXPECT_EQ(bus.read16(0x040262), 0xFFFFu);  // same page, no handler
    EXPECT_EQ(bus.read16(0x044000), 0xFFFFu);  // page never allocated
    EXPECT_EQ(bus.read8(0x044001), 0xFFu);
    bus.write16(0x044000, 0x1234);             // must not crash
    bus.write8(0x044001, 0x12);
}

TEST_F(BcuFixture, IO_LastSlotOfSpan) {
    // The very last halfword of the handler span (top of semihosting).
    const uint32_t last = Bus::IOREG_BASE + Bus::IOHANDLER_SPAN - 2;
    bus.register_io(last, { [](uint32_t) -> uint16_t { return 0xBEEF; }, nullptr });
    EXPECT_EQ(bus.read16(last), 0xBEEFu);
}

// ---- Flash device injection ----

TEST(BusCtor, TakesFlashDevice) {
    auto rom = std::make_unique<FlatFlashRom>(0x1000);
    const uint8_t img[4] = {0x78, 0x56, 0x34, 0x12};
    rom->load_image(0, img, sizeof img);
    const FlashDevice* raw = rom.get();
    Bus bus(0x040000, std::move(rom));
    EXPECT_EQ(bus.flash_device(), raw);
    EXPECT_EQ(bus.flash_size(), 0x1000u);
    EXPECT_EQ(bus.read32(Bus::FLASH_BASE), 0x12345678u);
}

TEST(BusCtor, RejectsNullFlashDevice) {
    EXPECT_THROW(Bus(0x040000, std::unique_ptr<FlashDevice>{}), std::invalid_argument);
}
