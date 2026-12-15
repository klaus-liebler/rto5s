// SPDX-License-Identifier: MIT
//
// The FUSB302B as the PHY of usb_pd::Sink (rtos/usb_pd/fusb302.hpp) against a simulated chip:
// registers with auto increment, the FIFO register (0x43) without, interrupt registers cleared
// on read, BC_LVL from the CC line selected by MEAS_CC1/2. The source's side is played by the
// test: messages into the RX FIFO, I_TXSENT when the chip would have received our GoodCRC.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <deque>
#include <vector>

#include "rtos/usb_pd/fusb302.hpp"
#include "rtos/usb_pd/sink.hpp"
#include "sim_i2c.hpp"

namespace {

using namespace rtos::usb_pd;
using namespace sim;

struct ChipModel {
    std::array<std::uint8_t, 0x44> r{};
    std::uint8_t pointer = 0;
    std::deque<std::uint8_t> rx_fifo;
    std::vector<std::uint8_t> tx_fifo;  ///< everything written to 0x43
    std::uint8_t cc1_level = 0, cc2_level = 0;
    bool vbus = false;
    int pd_resets = 0;

    ChipModel() { power_on(); }
    void power_on() {
        r = {};
        r[0x01] = 0x91;  // version B, revision B
        r[0x02] = 0x03;
        r[0x03] = 0x20;
        r[0x06] = 0x24;
        r[0x09] = 0x06;
        r[0x0B] = 0x01;
    }
    std::uint8_t status0() const {
        const std::uint8_t sw0 = r[0x02];
        const std::uint8_t level = (sw0 & 0x04) != 0 ? cc1_level : (sw0 & 0x08) != 0 ? cc2_level : 0;
        return static_cast<std::uint8_t>((vbus ? 0x80 : 0) | level);
    }
    Model model() {
        return {[this](const Bytes& t) {
                    pointer = t[0];
                    for (std::size_t i = 1; i < t.size(); ++i) {
                        if (pointer == 0x43) {
                            tx_fifo.push_back(t[i]);
                            continue;
                        }
                        const std::uint8_t reg = pointer++;
                        if (reg == 0x0C) {
                            if ((t[i] & 0x01) != 0) power_on();
                            if ((t[i] & 0x02) != 0) ++pd_resets;
                            continue;
                        }
                        if (reg == 0x07 && (t[i] & 0x04) != 0) rx_fifo.clear();
                        if (reg == 0x06 && (t[i] & 0x40) != 0) tx_fifo.clear();
                        r[reg] = static_cast<std::uint8_t>(t[i] & (reg == 0x06 ? 0x3F : reg == 0x07 ? 0x7B : 0xFF));
                    }
                    return true;
                },
                [this](Bytes& rx) {
                    for (auto& b : rx) {
                        if (pointer == 0x43) {
                            b = rx_fifo.empty() ? 0 : rx_fifo.front();
                            if (!rx_fifo.empty()) rx_fifo.pop_front();
                            continue;
                        }
                        const std::uint8_t reg = pointer++;
                        if (reg == 0x40) b = status0();
                        else if (reg == 0x41) b = static_cast<std::uint8_t>(rx_fifo.empty() ? 0x28 : 0x08);
                        else {
                            b = r[reg];
                            if (reg == 0x3E || reg == 0x3F || reg == 0x42) r[reg] = 0;  // read/clear
                        }
                    }
                    return true;
                }};
    }
    /// A packet from the source: SOP token, header, objects, 4 CRC bytes.
    void receive(std::uint16_t header, std::initializer_list<std::uint32_t> objects = {}) {
        rx_fifo.push_back(0xE0);
        rx_fifo.push_back(static_cast<std::uint8_t>(header));
        rx_fifo.push_back(static_cast<std::uint8_t>(header >> 8));
        for (auto o : objects)
            for (int i = 0; i < 4; ++i) rx_fifo.push_back(static_cast<std::uint8_t>(o >> (8 * i)));
        for (int i = 0; i < 4; ++i) rx_fifo.push_back(0xA5);
    }
};

constexpr std::uint32_t fixed_pdo(int mv, int ma) { return static_cast<std::uint32_t>((mv / 50) << 10 | (ma / 10)); }
/// Header of a source message: power role source (bit 8), revision 2.0, id, type, count.
constexpr std::uint16_t source_header(unsigned type, unsigned id, unsigned count = 0) {
    return static_cast<std::uint16_t>(count << 12 | id << 9 | 0x0100 | 1u << 6 | type);
}

struct Fusb302Test : ::testing::Test {
    ChipModel chip;
    Fusb302<SimI2c> phy;
    PollTimer timer;
    Sink<Fusb302<SimI2c>, PollTimer> sink{phy, timer};
    std::uint32_t now_us = 0;

    void SetUp() override {
        SimI2c::reset();
        SimI2c::models[0x22] = chip.model();
    }
    void step(int polls = 1) {
        for (int i = 0; i < polls; ++i) {
            phy.poll(sink);
            now_us += 500;
            if (timer.take(now_us)) sink.on_timer();
        }
    }
    void attach_on_cc2() {
        chip.vbus = true;
        chip.cc2_level = 2;  // Rp 1.5 A
        step(3);             // measure CC1, CC2, decide
    }
};

// The basic test: init, then attach on the CC line with Rp, with AUTO_CRC and the TX driver there.
TEST_F(Fusb302Test, AttachOnTheCcLineWithRp) {
    ASSERT_TRUE(phy.init());
    EXPECT_EQ(chip.r[0x0B], 0x07);
    EXPECT_EQ(chip.r[0x06] & 0x20, 0);  // interrupts on
    EXPECT_EQ(chip.r[0x09], 0x05);      // AUTO_RETRY, two retries
    attach_on_cc2();
    EXPECT_EQ(phy.cc(), 2);
    EXPECT_TRUE(sink.status().attached);
    EXPECT_EQ(chip.r[0x02], 0x0B);  // PDWN1, PDWN2, MEAS_CC2
    EXPECT_EQ(chip.r[0x03], 0x26);  // SPECREV 2.0, AUTO_CRC, TXCC2
    EXPECT_EQ(chip.r[0x0B], 0x0F);
    chip.vbus = false;
    step();
    EXPECT_EQ(phy.cc(), 0);
    EXPECT_FALSE(sink.status().attached);
}

TEST_F(Fusb302Test, NegotiatesNineVolts) {
    ASSERT_TRUE(phy.init());
    sink.request_power(9'000);
    attach_on_cc2();
    chip.receive(source_header(0x01, 0, 3), {fixed_pdo(5'000, 3'000), fixed_pdo(9'000, 3'000), fixed_pdo(15'000, 2'000)});
    step();
    // the Request went into the TX FIFO: Sync-1 ×3, Sync-2, PACKSYM 6, header, one object, JAM_CRC, EOP, TXOFF, TXON
    ASSERT_EQ(chip.tx_fifo.size(), 4u + 1u + 6u + 4u);
    EXPECT_EQ((std::vector<std::uint8_t>(chip.tx_fifo.begin(), chip.tx_fifo.begin() + 5)),
              (std::vector<std::uint8_t>{0x12, 0x12, 0x12, 0x13, 0x86}));
    const auto header = static_cast<std::uint16_t>(chip.tx_fifo[5] | chip.tx_fifo[6] << 8);
    EXPECT_EQ(header & 0x1F, 0x02);           // Request
    EXPECT_EQ((header >> 12) & 0x07, 1);
    const auto rdo = static_cast<std::uint32_t>(chip.tx_fifo[7] | chip.tx_fifo[8] << 8 | chip.tx_fifo[9] << 16 | chip.tx_fifo[10] << 24);
    EXPECT_EQ(rdo >> 28, 2u);                 // object position 2: 9 V
    EXPECT_EQ((std::vector<std::uint8_t>(chip.tx_fifo.end() - 4, chip.tx_fifo.end())),
              (std::vector<std::uint8_t>{0xFF, 0x14, 0xFE, 0xA1}));
    chip.r[0x3E] = 0x04;  // I_TXSENT: the source acknowledged
    chip.receive(source_header(0x03, 1));  // Accept
    step();
    chip.receive(source_header(0x06, 2));  // PS_RDY
    step();
    EXPECT_EQ(sink.status().active_mv, 9'000);
    EXPECT_EQ(sink.tx_failures(), 0u);
}

TEST_F(Fusb302Test, RetryFailIsReportedAndTheSinkRetries) {
    ASSERT_TRUE(phy.init());
    attach_on_cc2();
    chip.receive(source_header(0x01, 0, 1), {fixed_pdo(5'000, 1'500)});
    step();
    const std::size_t first = chip.tx_fifo.size();
    ASSERT_GT(first, 0u);
    chip.r[0x3E] = 0x10;  // I_RETRYFAIL
    step();
    EXPECT_EQ(chip.tx_fifo.size(), first);  // the TX FIFO was flushed and written again
}

TEST_F(Fusb302Test, HardResetFromTheSource) {
    ASSERT_TRUE(phy.init());
    attach_on_cc2();
    const int before = chip.pd_resets;
    chip.r[0x3E] = 0x01;  // I_HARDRST
    step();
    EXPECT_EQ(chip.pd_resets, before + 1);
    EXPECT_TRUE(sink.status().attached);
    EXPECT_FALSE(sink.status().connected);
}

}  // namespace
