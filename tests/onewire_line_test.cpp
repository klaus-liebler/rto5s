// SPDX-License-Identifier: MIT
//
// The time slots of the native 1-Wire masters (rtos/devices/onewire_line.hpp) against the DS18B20's
// limits, and what the two ports make of the line: the UART's bytes (Maxim AN214, STM32) and the RMT's
// symbols (ESP32-S3). The drivers themselves run in the emulators (apps/onewire).
#include <gtest/gtest.h>

#include <array>
#include <span>

#include "rtos/devices/onewire_line.hpp"
#include "rtos/port/esp32s3/onewire_rmt.hpp"

namespace {

namespace ow = rtos::devices::onewire;
namespace rmt = rtos::port::esp32s3::rmt;
namespace line = rtos::port::esp32s3::onewire_rmt;

TEST(OneWireLine, DefaultTimings) {
    static_assert(ow::configured_uart_timing.valid() && ow::configured_pulse_timing.valid());
    constexpr ow::LineTiming uart = ow::uart_line_timing(9'600, 115'200);
    EXPECT_EQ(uart.reset_low, 520'833u);  // 5 bits
    EXPECT_EQ(uart.reset_high, 520'833u);
    EXPECT_EQ(uart.write1_low, 8'680u);   // the start bit
    EXPECT_EQ(uart.sample, 13'020u);      // the middle of bit 0
    EXPECT_EQ(uart.write0_low, 78'125u);  // start bit and eight zeros
    EXPECT_EQ(uart.slot, 86'805u);
}

TEST(OneWireLine, LimitsOfTheDatasheet) {
    constexpr ow::LineTiming good = ow::configured_pulse_timing;
    const auto with = [&](auto change) {
        ow::LineTiming t = good;
        change(t);
        return t.valid();
    };
    EXPECT_TRUE(with([](auto&) {}));
    EXPECT_FALSE(with([](auto& t) { t.reset_low = 479'000; }));
    EXPECT_FALSE(with([](auto& t) { t.reset_low = 961'000; }));  // a parasite-powered device loses its supply
    EXPECT_FALSE(with([](auto& t) { t.reset_high = 479'000; }));
    EXPECT_FALSE(with([](auto& t) { t.write1_low = 900; }));
    EXPECT_FALSE(with([](auto& t) { t.sample = 15'100; }));      // tRDV
    EXPECT_FALSE(with([](auto& t) { t.sample = t.write1_low; }));
    EXPECT_FALSE(with([](auto& t) { t.write0_low = 59'000; }));
    EXPECT_FALSE(with([](auto& t) { t.slot = t.write0_low; }));  // no recovery
    // a UART between 100000 baud (the sample at 1.5 bits = 15 us) and 150000 (a 0 of 9 bits = 60 us)
    EXPECT_TRUE(ow::uart_line_timing(9'600, 100'000).valid());
    EXPECT_FALSE(ow::uart_line_timing(9'600, 57'600).valid());
    EXPECT_FALSE(ow::uart_line_timing(9'600, 230'400).valid());
    EXPECT_FALSE(ow::uart_line_timing(19'200, 115'200).valid());
}

TEST(OneWireLine, UartEchoes) {
    static_assert(ow::uart_slot(true) == 0xFF && ow::uart_slot(false) == 0x00);
    EXPECT_FALSE(ow::uart_presence(0xF0)) << "nobody";
    for (const int echo : {0xE0, 0xD0, 0xC0, 0x90, 0x80}) {
        EXPECT_TRUE(ow::uart_presence(static_cast<std::uint8_t>(echo))) << echo;
    }
    EXPECT_FALSE(ow::uart_presence(0x00)) << "shorted to ground";
    EXPECT_FALSE(ow::uart_presence(0xFF)) << "the line does not follow";
    EXPECT_TRUE(ow::uart_read_bit(0xFF));
    EXPECT_FALSE(ow::uart_read_bit(0xFE)) << "released right after bit 0";
    EXPECT_FALSE(ow::uart_read_bit(0xC0));
}

TEST(OneWireLine, RmtSymbols) {
    constexpr line::Ticks t = line::ticks(ow::configured_pulse_timing);
    static_assert(line::reset_symbol(t) == rmt::symbol(false, 500, true, 500));
    static_assert(line::slot_symbol(true, t) == rmt::symbol(false, 6, true, 64));
    static_assert(line::slot_symbol(false, t) == rmt::symbol(false, 60, true, 10));
    // before the strong pullup the slot ends as early as the limits allow
    static_assert(line::last_slot_symbol(false, t) == rmt::symbol(false, 60, true, 2));
    static_assert(line::last_slot_symbol(true, t) == rmt::symbol(false, 6, true, 56));
    static_assert(line::idle_ticks(true, t) > t.reset_low && line::idle_ticks(false, t) > t.slot);

    const std::array devices{rmt::symbol(false, 500, true, 30), rmt::symbol(false, 120, true, 0)};
    const std::array nobody{rmt::symbol(false, 500, true, 0)};
    const std::array shorted{rmt::symbol(false, 0, false, 0)};
    const std::array stays_low{rmt::symbol(false, 500, true, 30), rmt::symbol(false, 0, false, 0)};
    EXPECT_TRUE(line::presence(devices));
    EXPECT_FALSE(line::presence(nobody));
    EXPECT_FALSE(line::presence(shorted));
    EXPECT_FALSE(line::presence(stays_low));
    EXPECT_FALSE(line::presence({}));

    // bits 1, 0 (a device holds the line for 16 us), 0 (written), 1
    const std::array slots{rmt::symbol(false, 6, true, 64), rmt::symbol(false, 16, true, 54),
                           rmt::symbol(false, 60, true, 10), rmt::symbol(false, 7, true, 0)};
    EXPECT_EQ(line::bits(slots, 4, t), 0b1001);
    EXPECT_FALSE(line::bits(slots, 8, t).has_value()) << "slots missing";
    EXPECT_FALSE(line::bits(shorted, 1, t).has_value());
}

}  // namespace
