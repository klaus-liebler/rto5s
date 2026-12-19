// SPDX-License-Identifier: MIT
//
// Compile-time configuration of the ESP32-S3 chip drivers: the register fields and analog values
// the drivers write are computed here exactly as on the target (they are constexpr). Expected
// values: ESP-IDF v6.0 (system_reg.h, clk_tree_ll.h clk_ll_bbpll_set_config, rtc_clk.c
// rtc_clk_cpu_freq_to_pll_mhz, rtc_init.c rtc_set_stored_dbias); the core-voltage vectors come
// from a literal transcription of rtc_init.c's C code (unsigned arithmetic included).
#include <gtest/gtest.h>

#include <array>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "rtos/port/esp32s3/adc.hpp"
#include "rtos/port/esp32s3/aes.hpp"
#include "rtos/port/esp32s3/camera.hpp"
#include "rtos/port/esp32s3/efuse.hpp"
#include "rtos/port/esp32s3/i2s.hpp"
#include "rtos/port/esp32s3/mcpwm.hpp"
#include "rtos/port/esp32s3/lcd_i80.hpp"
#include "rtos/port/esp32s3/psram.hpp"
#include "rtos/port/esp32s3/rtc_wdt.hpp"
#include "rtos/port/esp32s3/sdm.hpp"
#include "rtos/port/esp32s3/sdmmc.hpp"
#include "rtos/port/esp32s3/dedic_gpio.hpp"
#include "rtos/port/esp32s3/assist_debug.hpp"
#include "rtos/port/esp32s3/usb_serial_jtag.hpp"
#include "rtos/port/esp32s3/sleep_config.hpp"
#include "rtos/port/esp32s3/touch.hpp"
#include "rtos/port/esp32s3/uhci.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/gdma.hpp"
#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/i2c.hpp"
#include "rtos/port/esp32s3/mpi.hpp"
#include "rtos/port/esp32s3/pcnt.hpp"
#include "rtos/port/esp32s3/rmt.hpp"
#include "rtos/port/esp32s3/led_rmt.hpp"
#include "rtos/port/esp32s3/sha.hpp"
#include "rtos/port/esp32s3/timer_group.hpp"
#include "rtos/port/esp32s3/twai.hpp"
#include "rtos/port/esp32s3/ledc.hpp"
#include "rtos/port/esp32s3/spi.hpp"
#include "rtos/port/esp32s3/temperature.hpp"
#include "rtos/port/esp32s3/uart.hpp"
#include "rtos/port/esp32s3/wifi/mapping.hpp"
#include "rtos/port/esp32s3/xip.hpp"

namespace {

namespace clk = rtos::port::esp32s3::clock;

TEST(Esp32s3Clock, Pll480To240MHz) {
    constexpr clk::ClockTree t{};
    static_assert(t.valid());
    EXPECT_EQ(t.cpu_hz(), 240'000'000u);
    EXPECT_EQ(t.apb_hz(), 80'000'000u);
    constexpr auto r = clk::checked_clock_registers<t>();
    EXPECT_EQ(r.soc_clk_sel, 1u);    // PLL
    EXPECT_EQ(r.cpuperiod_sel, 2u);  // 240 MHz
    EXPECT_TRUE(r.pll_480);
    EXPECT_EQ(r.pre_div_cnt, 0u);
    EXPECT_EQ(r.ldo_slave_pd, 0u);  // DEFAULT_LDO_SLAVE 0x7 >> 3: all six LDO slaves on
}

TEST(Esp32s3Clock, PllSpeedsAndLdoSlaves) {
    constexpr clk::ClockTree t80{.pll_mhz = 320, .cpu_mhz = 80};
    constexpr clk::ClockTree t160{.cpu_mhz = 160};
    static_assert(t80.valid() && t160.valid());
    EXPECT_EQ(clk::clock_registers(t80).cpuperiod_sel, 0u);
    EXPECT_FALSE(clk::clock_registers(t80).pll_480);
    EXPECT_EQ(clk::clock_registers(t80).ldo_slave_pd, 0x7u >> 1);
    EXPECT_EQ(clk::clock_registers(t160).cpuperiod_sel, 1u);
    EXPECT_EQ(clk::clock_registers(t160).ldo_slave_pd, 0x7u >> 2);
    EXPECT_EQ(t80.apb_hz(), 80'000'000u);
}

TEST(Esp32s3Clock, InvalidTreesAreRejected) {
    EXPECT_FALSE((clk::ClockTree{.pll_mhz = 320, .cpu_mhz = 240}.valid()));  // 240 needs the 480 MHz PLL
    EXPECT_FALSE((clk::ClockTree{.cpu_mhz = 120}.valid()));
    EXPECT_FALSE((clk::ClockTree{.pll_mhz = 400, .cpu_mhz = 80}.valid()));
    EXPECT_FALSE((clk::ClockTree{.source = clk::Source::Xtal, .cpu_mhz = 30}.valid()));  // 40 / 30
}

TEST(Esp32s3Clock, XtalDivider) {
    constexpr clk::ClockTree t{.source = clk::Source::Xtal, .cpu_mhz = 10};
    static_assert(t.valid());
    EXPECT_EQ(clk::clock_registers(t).soc_clk_sel, 0u);
    EXPECT_EQ(clk::clock_registers(t).pre_div_cnt, 3u);  // divider 4
    EXPECT_EQ(t.apb_hz(), 10'000'000u);                  // APB = CPU without the PLL
}

TEST(Esp32s3Clock, BbpllAnalogSettings) {
    constexpr auto f480 = clk::bbpll_config(480);
    EXPECT_EQ(f480.mode_hf, 0x6B);
    EXPECT_EQ(f480.ref_div, 5u << 4);  // dchgp 5, div_ref 0
    EXPECT_EQ(f480.div_7_0, 8);
    EXPECT_EQ(f480.dcur, 1u << 6 | 3u << 4 | 3u);
    EXPECT_EQ(f480.vco_dbias, 3);
    constexpr auto f320 = clk::bbpll_config(320);
    EXPECT_EQ(f320.mode_hf, 0x69);
    EXPECT_EQ(f320.div_7_0, 4);
}

TEST(Esp32s3Clock, CoreVoltageWithoutCalibration) {
    // block version 1.0 has no PVT scheme; DIG_DBIAS_HVT 0 means "not burnt"
    EXPECT_EQ(clk::core_voltage({.blk_version_major = 1, .blk_version_minor = 0, .dig_dbias_hvt = 27}),
              clk::default_core_voltage);
    EXPECT_EQ(clk::core_voltage({.blk_version_major = 1, .blk_version_minor = 2, .dig_dbias_hvt = 0}),
              clk::default_core_voltage);
    EXPECT_EQ(clk::default_core_voltage, (clk::CoreVoltage{28, 28, 27, 27}));
}

TEST(Esp32s3Clock, CoreVoltageFromPvtFuses) {
    // negative slopes/offsets (sign-magnitude), the 1.3 V limit and the RTC search clipping at 31
    EXPECT_EQ(clk::core_voltage({.blk_version_major = 1, .blk_version_minor = 2, .k_rtc_ldo = 0x45, .k_dig_ldo = 0x03,
                                 .v_rtc_dbias20 = 0x85, .v_dig_dbias20 = 0x0A, .dig_dbias_hvt = 25}),
              (clk::CoreVoltage{28, 31, 27, 31}));
    EXPECT_EQ(clk::core_voltage({.blk_version_major = 1, .blk_version_minor = 3, .k_rtc_ldo = 0x10, .k_dig_ldo = 0x50,
                                 .v_rtc_dbias20 = 0x20, .v_dig_dbias20 = 0x90, .dig_dbias_hvt = 20}),
              (clk::CoreVoltage{23, 21, 22, 20}));
    // block version 1.1 counts as PVT scheme 1 too
    EXPECT_EQ(clk::core_voltage({.blk_version_major = 1, .blk_version_minor = 1, .dig_dbias_hvt = 27}),
              (clk::CoreVoltage{30, 31, 29, 31}));
}

TEST(Esp32s3Clock, PvtFuseFieldsFromRegisters) {
    // every field at a distinct value, V_RTC_DBIAS20 split across SYS_4 [31:27] (low 5) and SYS_5 [2:0] (high 3)
    constexpr std::uint32_t sys3 = 5u << 24 | 0x00FF'FFFFu;
    constexpr std::uint32_t sys4 = 0x15u << 27 | 0x2Au << 20 | 0x55u << 13 | 0x1FFFu;
    constexpr std::uint32_t sys5 = 0x7u << 11 | 0x9Cu << 3 | 0x6u | 0xFFFF'0000u;
    constexpr auto f = clk::decode_pvt_fuses(sys3, sys4, sys5, 0xFFFF'FFFEu);
    EXPECT_EQ(f.blk_version_major, 2u);
    EXPECT_EQ(f.blk_version_minor, 5u);
    EXPECT_EQ(f.k_rtc_ldo, 0x55u);
    EXPECT_EQ(f.k_dig_ldo, 0x2Au);
    EXPECT_EQ(f.v_rtc_dbias20, 0x6u << 5 | 0x15u);
    EXPECT_EQ(f.v_dig_dbias20, 0x9Cu);
    EXPECT_EQ(f.dig_dbias_hvt, 0x7u);
}

namespace gpio = rtos::port::esp32s3::gpio;

TEST(Esp32s3Gpio, PadsThatExist) {
    EXPECT_TRUE(gpio::exists({0}));
    EXPECT_TRUE(gpio::exists({21}));
    EXPECT_FALSE(gpio::exists({22}));  // GPIO22..25 are not bonded out
    EXPECT_FALSE(gpio::exists({25}));
    EXPECT_TRUE(gpio::exists({26}));
    EXPECT_TRUE(gpio::exists({48}));
    EXPECT_FALSE(gpio::exists({49}));
    EXPECT_FALSE(gpio::usable({26}));  // flash/PSRAM of the reference module
    EXPECT_FALSE(gpio::usable({32}));
    EXPECT_TRUE(gpio::usable({33}));
}

TEST(Esp32s3Gpio, RegisterValues) {
    // IO_MUX: MCU_SEL [14:12] = 1 (GPIO), FUN_DRV [11:10], FUN_IE [9], FUN_PU [8], FUN_PD [7]
    EXPECT_EQ(gpio::io_mux_value(gpio::output({4})), 1u << 12 | 2u << 10 | 1u << 9);
    EXPECT_EQ(gpio::io_mux_value(gpio::input({5}, gpio::Pull::Up)), 1u << 12 | 2u << 10 | 1u << 9 | 1u << 8);
    EXPECT_EQ(gpio::io_mux_value(gpio::input({5}, gpio::Pull::Down)), 1u << 12 | 2u << 10 | 1u << 9 | 1u << 7);
    EXPECT_EQ(gpio::io_mux_value(gpio::output({4}, false, gpio::Drive::mA40)), 1u << 12 | 3u << 10 | 1u << 9);
    // GPIO_PINn: PAD_DRIVER [2], INT_TYPE [9:7], INT_ENA [17:13] bit 0
    EXPECT_EQ(gpio::pin_value(gpio::output({4}, false, gpio::Drive::mA20, true)), 1u << 2);
    EXPECT_EQ(gpio::pin_value(gpio::input({5}, gpio::Pull::None, gpio::Interrupt::Falling)), 2u << 7 | 1u << 13);
    EXPECT_EQ(gpio::pin_value(gpio::input({5})), 0u);
}

TEST(Esp32s3Gpio, ListChecks) {
    EXPECT_TRUE(gpio::valid(std::array{gpio::output({4}), gpio::input({5})}));
    EXPECT_FALSE(gpio::valid(std::array{gpio::output({4}), gpio::input({4})}));  // twice
    EXPECT_FALSE(gpio::valid(std::array{gpio::output({23})}));                   // no such pad
    EXPECT_FALSE(gpio::valid(std::array{gpio::output({30})}));                   // flash
    EXPECT_FALSE(gpio::valid(std::array{gpio::PinConfig{.pin = {5}, .open_drain = true}}));  // input
}

TEST(Esp32s3Gpio, SignalsFromTheIdfSignalMap) {
    // gpio_sig_map.h: the same number names an input and an output signal
    EXPECT_EQ(static_cast<unsigned>(gpio::InSignal::U0RXD), 12u);
    EXPECT_EQ(static_cast<unsigned>(gpio::OutSignal::U0TXD), 12u);
    EXPECT_EQ(static_cast<unsigned>(gpio::InSignal::U2RXD), 18u);
    EXPECT_EQ(static_cast<unsigned>(gpio::OutSignal::I2CEXT0_SDA), 90u);
    EXPECT_EQ(static_cast<unsigned>(gpio::InSignal::I2CEXT0_SDA), 90u);
    // direction from twai_periph.c (rx_sig / tx_sig), the name does not say it
    EXPECT_EQ(static_cast<unsigned>(gpio::InSignal::TWAI_RX), 116u);
    EXPECT_EQ(static_cast<unsigned>(gpio::OutSignal::TWAI_TX), 116u);
    EXPECT_EQ(static_cast<unsigned>(gpio::OutSignal::LEDC_LS_SIG_OUT0), 73u);
}

TEST(Esp32s3Gpio, PeripheralSignalRegisters) {
    // FUNCn_OUT_SEL_CFG: OUT_SEL [8:0] = signal, OEN_SEL [10] = enable from GPIO_ENABLE
    EXPECT_EQ(gpio::func_out_value(gpio::peripheral_output({6}, gpio::OutSignal::U1TXD)), 15u | 1u << 10);
    EXPECT_EQ(gpio::func_out_value(gpio::output({6})), 256u);
    // FUNC<signal>_IN_SEL_CFG: SIG_IN_SEL [7], IN_SEL [5:0] = pad
    EXPECT_EQ(gpio::func_in_value(gpio::peripheral_input({41}, gpio::InSignal::U1RXD)), 1u << 7 | 41u);
    EXPECT_EQ(gpio::reg::func_in_sel(15), 0x6000'4000u + 0x154 + 4 * 15);
    // I2C: open drain with pull-up, both directions
    constexpr auto sda = gpio::peripheral_inout({8}, gpio::InSignal::I2CEXT0_SDA, gpio::OutSignal::I2CEXT0_SDA);
    EXPECT_EQ(gpio::pin_value(sda) & gpio::field::pad_driver, gpio::field::pad_driver);
    EXPECT_EQ(gpio::io_mux_value(sda) & gpio::field::fun_pu, gpio::field::fun_pu);
}

TEST(Esp32s3Gpio, SignalListChecks) {
    using gpio::InSignal, gpio::OutSignal;
    EXPECT_TRUE(gpio::valid(std::array{gpio::peripheral_output({6}, OutSignal::U1TXD),
                                       gpio::peripheral_input({7}, InSignal::U1RXD)}));
    // an input signal has one source
    EXPECT_FALSE(gpio::valid(std::array{gpio::peripheral_input({6}, InSignal::U1RXD),
                                        gpio::peripheral_input({7}, InSignal::U1RXD)}));
    // one output signal may drive several pads
    EXPECT_TRUE(gpio::valid(std::array{gpio::peripheral_output({6}, OutSignal::U1TXD),
                                       gpio::peripheral_output({7}, OutSignal::U1TXD)}));
    // an input does not drive a signal
    EXPECT_FALSE(gpio::valid(std::array{gpio::PinConfig{.pin = {6}, .has_out_signal = true, .out_signal = OutSignal::U1TXD}}));
}

namespace s3 = rtos::port::esp32s3;

TEST(Esp32s3Uart, DividersFromTheCrystal) {
    // uart_ll_set_baudrate with sclk 40 MHz: 115200 -> SCLK_DIV_NUM 0, divider 5555/16 = 347 + 3/16
    constexpr auto r = s3::checked_uart_registers<s3::UartConfig{}>();
    EXPECT_EQ(r.sclk_div, 1u);
    EXPECT_EQ(r.clkdiv, 347u | 3u << 20);
    EXPECT_EQ(r.clk_conf, 3u << 20 | 1u << 22 | 1u << 24 | 1u << 25);  // XTAL, SCLK/TX/RX clocks on, DIV_NUM 0
    EXPECT_LE(s3::uart_baud_error(s3::UartConfig{}), 1u);              // 115211 baud: 0.01 %
    // 300 baud needs the source divider: ceil(40e6 / (4095 * 300)) = 33
    constexpr auto slow = s3::checked_uart_registers<s3::UartConfig{.baud = 300}>();
    EXPECT_EQ(slow.sclk_div, 33u);
    EXPECT_EQ(slow.clk_conf >> 12 & 0xFF, 32u);
    EXPECT_EQ(slow.clkdiv & 0xFFF, 64646u >> 4);
    EXPECT_EQ(slow.clkdiv >> 20, 64646u & 0xF);
}

TEST(Esp32s3Uart, FrameFormat) {
    // CONF0: MEM_CLK_EN [28], BIT_NUM [3:2] = 3 (8 bits), STOP_BIT_NUM [5:4] 1 or 3, PARITY_EN [1], PARITY [0] odd
    EXPECT_EQ(s3::uart_registers({}).conf0, 1u << 28 | 3u << 2 | 1u << 4);
    EXPECT_EQ(s3::uart_registers({.parity = s3::Parity::Odd, .two_stop_bits = true}).conf0,
              1u << 28 | 3u << 2 | 3u << 4 | 1u << 1 | 1u);
    EXPECT_EQ(s3::uart_registers({.parity = s3::Parity::Even}).conf0 & 3u, 1u << 1);
    EXPECT_EQ(s3::uart_registers({.loopback = true}).conf0 & (1u << 14), 1u << 14);
}

TEST(Esp32s3Uart, FractionalDividerError) {
    // 3 Mbaud: 640e6 / 3e6 = 213.33 -> 213/16, 3004694 baud: 0.15 %
    EXPECT_EQ(s3::uart_registers({.baud = 3'000'000}).div16, 213u);
    EXPECT_EQ(s3::uart_baud_error({.baud = 3'000'000}), 15u);
    EXPECT_EQ(s3::uart_baud_error({.baud = 5'000'000}), 0u);  // 40 MHz / 8: exact
}

TEST(Esp32s3I2c, BusTimingFromTheCrystal) {
    // i2c_ll_master_cal_bus_clk, 40 MHz XTAL: 100 kHz -> no divider, half period 200 cycles,
    // wait_high 200/2 - 2 = 98, high 102; sample 100 lies between them; timeout 2^(10+2) cycles
    constexpr s3::I2cTiming t = s3::checked_i2c_timing<s3::I2cConfig{}>();
    EXPECT_EQ(t.clkm_div, 1u);
    EXPECT_EQ(t.scl_low, 200u);
    EXPECT_EQ(t.scl_wait_high, 98u);
    EXPECT_EQ(t.scl_high, 102u);
    EXPECT_EQ(t.sda_hold, 50u);
    EXPECT_EQ(t.sda_sample, 100u);
    EXPECT_EQ(t.setup, 200u);
    EXPECT_EQ(t.hold, 200u);
    EXPECT_EQ(t.tout, 12u);
    EXPECT_EQ(s3::i2c_actual_hz({}), 100'000u);
    constexpr s3::I2cTiming fast = s3::checked_i2c_timing<s3::I2cConfig{.frequency_hz = 400'000}>();
    EXPECT_EQ(fast.scl_low, 50u);
    EXPECT_EQ(fast.scl_wait_high, 23u);
    EXPECT_EQ(fast.scl_high, 27u);
    EXPECT_EQ(fast.tout, 10u);
    EXPECT_EQ(s3::i2c_actual_hz({.frequency_hz = 400'000}), 400'000u);
}

TEST(Esp32s3I2c, SlowClocksUseTheDividerAndAQuarterWaitHigh) {
    // 10 kHz: divider 40e6 / (10e3 * 1024) + 1 = 4, 10 MHz source, half 500; below 80 kHz
    // wait_high = half / 4 (ESP-IDF: more makes the clock faster)
    constexpr s3::I2cTiming t = s3::checked_i2c_timing<s3::I2cConfig{.frequency_hz = 10'000}>();
    EXPECT_EQ(t.clkm_div, 4u);
    EXPECT_EQ(t.scl_low, 500u);
    EXPECT_EQ(t.scl_wait_high, 125u);
    EXPECT_EQ(t.scl_high, 375u);
    EXPECT_EQ(t.tout, 14u);
    EXPECT_EQ(s3::i2c_actual_hz({.frequency_hz = 10'000}), 10'000u);
    constexpr s3::I2cTiming fm_plus = s3::checked_i2c_timing<s3::I2cConfig{.frequency_hz = 1'000'000}>();
    EXPECT_LT(fm_plus.scl_wait_high, fm_plus.sda_sample);
    EXPECT_LT(fm_plus.sda_sample, fm_plus.scl_high);
}

TEST(Esp32s3I2c, DeadlineAfterAPreemptionChecksTheHardwareAgain) {
    // The board: the polling thread was preempted for more than the transfer timeout (20 ms then, 10 ms now) between
    // reading INT_RAW (not done yet) and the clock (Wi-Fi start-up); meanwhile the transfer
    // completed. Combination: preemption + deadline checked after a stale hardware read; the
    // transfer must count as done, not as timed out.
    std::uint32_t clock = 0;
    int reads = 0;
    const auto done = [&] {
        ++reads;
        if (reads == 1) {
            clock = 1'000;  // preempted right after this read: the transfer finishes meanwhile
            return false;
        }
        return true;
    };
    EXPECT_TRUE(s3::i2c_detail::poll(done, [&] { return clock; }, 320));
    // a transfer that really hangs still times out
    std::uint32_t t = 0;
    EXPECT_FALSE(s3::i2c_detail::poll([] { return false; }, [&] { return t += 100; }, 320));
}

TEST(Esp32s3Xip, MmuEntriesAndPages) {
    namespace x = s3::xip;
    // ext_mem_defs.h: entry = flash page [13:0], SOC_MMU_ACCESS_FLASH = 0, SOC_MMU_INVALID = bit 14
    EXPECT_EQ(x::mmu_flash_entry(16), 16u);  // flash offset 1 MB
    EXPECT_EQ(x::field::mmu_invalid, 1u << 14);
    // one entry serves both buses: 0x42010000 and 0x3C010000 are page 1
    EXPECT_EQ(x::mmu_index(0x4201'0000), 1u);
    EXPECT_EQ(x::mmu_index(0x3C01'0000), 1u);
    EXPECT_EQ(x::mmu_index(0x43FF'FFFF), 511u);
    EXPECT_EQ(x::pages_for(0), 0u);
    EXPECT_EQ(x::pages_for(1), 1u);
    EXPECT_EQ(x::pages_for(0x10000), 1u);
    EXPECT_EQ(x::pages_for(0x10001), 2u);
}

}  // namespace

// The bench board's factory MAC 48:27:e2:d2:5d:64 as it sits in EFUSE_RD_MAC_SPI_SYS_0/1
// (esp_efuse_table.csv: MAC byte 0 in BLOCK1 bits 47:40, byte 5 in bits 7:0).
TEST(Esp32s3Wifi, MacFromEfuse) {
    using rtos::port::esp32s3::wifi::mac_from_efuse;
    constexpr std::uint32_t word0 = 0xE2D2'5D64;
    constexpr std::uint32_t word1 = 0x0000'4827;
    static_assert(mac_from_efuse(word0, word1, 0) == std::array<std::uint8_t, 6>{0x48, 0x27, 0xE2, 0xD2, 0x5D, 0x64});
    EXPECT_EQ(mac_from_efuse(word0, word1, 1)[5], 0x65);  // soft-AP
    EXPECT_EQ(mac_from_efuse(word0, word1, 3)[5], 0x67);  // Ethernet
}

// FreeRTOS 24 (most urgent) -> the base, each step down one rto5s level, clamped at the lowest.
TEST(Esp32s3Wifi, PriorityMapping) {
    using rtos::port::esp32s3::wifi::map_priority;
    EXPECT_EQ(map_priority(24, 4, 15), 4);
    EXPECT_EQ(map_priority(23, 4, 15), 5);
    EXPECT_EQ(map_priority(99, 4, 15), 4);
    EXPECT_EQ(map_priority(0, 4, 15), 15);
    EXPECT_EQ(map_priority(13, 4, 15), 15);
}

// 136 kHz: 7.35 us per cycle, in Q13.19.
TEST(Esp32s3Wifi, NominalSlowClockCalibration) {
    EXPECT_EQ(rtos::port::esp32s3::wifi::nominal_slowclk_cal, 3855058u);
}

// ---- Wi-Fi station driver (station.hpp) against fakes of the libraries' frame interface -----
#include "rtos/port/esp32s3/wifi/station.hpp"

namespace {
int (*fake_rxcb)(void*, std::uint16_t, void*) = nullptr;
std::vector<void*> fake_freed;
std::vector<std::vector<std::byte>> fake_sent;
int fake_tx_result = 0;
}  // namespace

namespace rtos::port::esp32s3::wifi {
extern "C" int esp_wifi_internal_reg_rxcb(int ifx, int (*fn)(void*, std::uint16_t, void*)) {
    EXPECT_EQ(ifx, 0);
    fake_rxcb = fn;
    return 0;
}
extern "C" int esp_wifi_internal_tx(int ifx, void* buffer, std::uint16_t len) {
    EXPECT_EQ(ifx, 0);
    if (fake_tx_result == 0) {
        const auto* b = static_cast<const std::byte*>(buffer);
        fake_sent.emplace_back(b, b + len);
    }
    return fake_tx_result;
}
extern "C" void esp_wifi_internal_free_rx_buffer(void* eb) { fake_freed.push_back(eb); }
}  // namespace rtos::port::esp32s3::wifi

namespace {
using StationPool = rtos::net::PacketPool<2>;
using TestStation = rtos::port::esp32s3::wifi::Station<StationPool, 4>;
StationPool station_pool;
TestStation station{station_pool, {}};
unsigned station_wakes = 0;

void reset_station_fakes() {
    fake_freed.clear();
    fake_sent.clear();
    fake_tx_result = 0;
    while (station.receive()) {
    }
    fake_freed.clear();
}
}  // namespace

TEST(Esp32s3WifiStation, ReceiveCopiesTheFrameAndReturnsTheLibraryBuffer) {
    ASSERT_TRUE(station.start([](void*) noexcept { ++station_wakes; }, nullptr));
    reset_station_fakes();
    const unsigned wakes = station_wakes;
    std::array<std::byte, 60> frame{};
    frame[0] = std::byte{0xAA};
    frame[59] = std::byte{0x55};
    int eb = 0;
    EXPECT_EQ(fake_rxcb(frame.data(), frame.size(), &eb), 0);
    EXPECT_EQ(station_wakes, wakes + 1);
    EXPECT_TRUE(fake_freed.empty());  // still the library's until the network thread copies it
    rtos::net::PacketRef p = station.receive();
    ASSERT_TRUE(p);
    ASSERT_EQ(p->size(), 60u);
    EXPECT_EQ(p->data()[0], std::byte{0xAA});
    EXPECT_EQ(p->data()[59], std::byte{0x55});
    ASSERT_EQ(fake_freed.size(), 1u);
    EXPECT_EQ(fake_freed[0], &eb);
    EXPECT_FALSE(station.receive());
}

TEST(Esp32s3WifiStation, FullRingDropsAtOnceAndAnEmptyPoolKeepsFramesQueued) {
    ASSERT_TRUE(station.start(nullptr, nullptr));
    reset_station_fakes();
    std::array<std::byte, 20> frame{};
    std::array<int, 5> ebs{};
    for (int& eb : ebs) {
        fake_rxcb(frame.data(), frame.size(), &eb);
    }
    ASSERT_EQ(fake_freed.size(), 1u);  // the fifth: ring of 4 full, freed at once
    EXPECT_EQ(fake_freed[0], &ebs[4]);
    rtos::net::PacketRef a = station.receive();
    rtos::net::PacketRef b = station.receive();
    ASSERT_TRUE(a && b);
    EXPECT_FALSE(station.receive());  // pool of 2 empty: the frame waits
    EXPECT_EQ(fake_freed.size(), 3u);
    a = {};
    EXPECT_TRUE(station.receive());  // a buffer again: the third frame
    EXPECT_EQ(fake_freed.size(), 4u);
}

TEST(Esp32s3WifiStation, TransmitFollowsLinkAndRetriesOnlyOnNoMem) {
    reset_station_fakes();
    rtos::net::PacketRef p = station_pool.allocate(0);
    ASSERT_TRUE(p);
    const std::array<std::byte, 3> bytes{std::byte{1}, std::byte{2}, std::byte{3}};
    p->append(bytes);
    station.on_event(5);
    EXPECT_FALSE(station.link_up());
    EXPECT_TRUE(station.transmit(p));  // link down: dropped, not retried
    EXPECT_TRUE(fake_sent.empty());
    station.on_event(4);
    EXPECT_TRUE(station.link_up());
    fake_tx_result = rtos::port::esp32s3::wifi::esp_err_no_mem;
    EXPECT_FALSE(station.transmit(p));
    fake_tx_result = 0x3006;  // another error (ESP_ERR_WIFI_NOT_ASSOC range): dropped
    EXPECT_TRUE(station.transmit(p));
    fake_tx_result = 0;
    EXPECT_TRUE(station.transmit(p));
    ASSERT_EQ(fake_sent.size(), 1u);
    EXPECT_EQ(fake_sent[0].size(), 3u);
    station.on_event(3);  // STA_STOP
    EXPECT_FALSE(station.link_up());
}

// The MPI's Montgomery constants at compile time: for p = 2^255 - 19 with R = 2^256, R^2 mod p =
// 38^2 = 1444 (2^256 = 38 mod p) and M' = -p^-1 mod 2^32; a 64-bit modulus against __int128.
TEST(Esp32s3Mpi, MontgomeryConstants) {
    namespace mpi = rtos::port::esp32s3::mpi;
    constexpr auto p = mpi::montgomery(std::array<std::uint32_t, 8>{0xFFFF'FFEDu, 0xFFFF'FFFFu, 0xFFFF'FFFFu, 0xFFFF'FFFFu,
                                                                     0xFFFF'FFFFu, 0xFFFF'FFFFu, 0xFFFF'FFFFu, 0x7FFF'FFFFu});
    EXPECT_EQ(p.r2, (std::array<std::uint32_t, 8>{1444}));
    EXPECT_EQ(static_cast<std::uint32_t>(p.m_prime * p.m[0]), 0xFFFF'FFFFu);
    constexpr std::uint64_t m = 0xC000'0000'0000'0061ull;
    constexpr auto q = mpi::montgomery(std::array<std::uint32_t, 2>{static_cast<std::uint32_t>(m), static_cast<std::uint32_t>(m >> 32)});
    std::uint64_t r_mod = 1;  // R = 2^64: R^2 = 2^128 mod m, by doubling with the carry bit
    for (int i = 0; i < 128; ++i) {
        const bool carry = (r_mod >> 63) != 0;
        r_mod <<= 1;
        if (carry || r_mod >= m) {
            r_mod -= m;
        }
    }
    EXPECT_EQ((std::uint64_t{q.r2[1]} << 32) | q.r2[0], r_mod);
    EXPECT_EQ(static_cast<std::uint32_t>(q.m_prime * q.m[0]), 0xFFFF'FFFFu);
}

// ---- SHA: padding and the unit's state shared by several streams ---------------------------

namespace {

namespace s3c = rtos::port::esp32s3;

/// A software SHA-256 unit with one state, as the hardware: blocks in, state out and back in.
struct SoftSha256Unit {
    static inline std::array<std::uint32_t, 8> h{};
    static inline unsigned blocks = 0;
    static constexpr std::array<std::uint32_t, 64> k{
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    static constexpr std::uint32_t rotr(std::uint32_t x, int n) { return x >> n | x << (32 - n); }
    static void block(s3c::sha::Mode, const std::byte* d, bool first) {
        ++blocks;
        if (first) {
            h = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        }
        std::array<std::uint32_t, 64> w{};
        for (int i = 0; i < 16; ++i) {
            w[i] = std::to_integer<std::uint32_t>(d[4 * i]) << 24 | std::to_integer<std::uint32_t>(d[4 * i + 1]) << 16 |
                   std::to_integer<std::uint32_t>(d[4 * i + 2]) << 8 | std::to_integer<std::uint32_t>(d[4 * i + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        auto [a, b, c, dd, e, f, g, hh] = h;
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const std::uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g;
            g = f;
            f = e;
            e = dd + t1;
            dd = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        const std::array<std::uint32_t, 8> add{a, b, c, dd, e, f, g, hh};
        for (int i = 0; i < 8; ++i) {
            h[i] += add[i];
        }
    }
    static void read_state(s3c::sha::Mode, std::byte* out) {  // as SHA_H: the digest bytes in order
        for (int i = 0; i < 8; ++i) {
            for (int j = 0; j < 4; ++j) {
                out[4 * i + j] = static_cast<std::byte>(h[i] >> (24 - 8 * j));
            }
        }
    }
    static void write_state(s3c::sha::Mode, const std::byte* in) {
        for (int i = 0; i < 8; ++i) {
            h[i] = 0;
            for (int j = 0; j < 4; ++j) {
                h[i] = h[i] << 8 | std::to_integer<std::uint32_t>(in[4 * i + j]);
            }
        }
    }
};
using SoftSha256 = s3c::ShaStream<s3c::sha::Mode::Sha256, SoftSha256Unit>;

std::string hex(std::span<const std::byte> d) {
    std::string s;
    for (const std::byte b : d) {
        constexpr const char* digits = "0123456789abcdef";
        s += digits[std::to_integer<unsigned>(b) >> 4];
        s += digits[std::to_integer<unsigned>(b) & 15];
    }
    return s;
}
std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span(s.data(), s.size())); }

TEST(Esp32s3Sha, PaddingGivesTheFipsDigests) {
    SoftSha256 h;
    h.update(bytes("abc"));
    EXPECT_EQ(hex(h.finish()), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    SoftSha256Unit::blocks = 0;
    EXPECT_EQ(hex(h.finish()), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");  // ""
    EXPECT_EQ(SoftSha256Unit::blocks, 1u);
    // 56 bytes: no room for the length after 0x80, a second block (FIPS 180-2 example 2)
    SoftSha256Unit::blocks = 0;
    h.update(bytes("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"));
    EXPECT_EQ(hex(h.finish()), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    EXPECT_EQ(SoftSha256Unit::blocks, 2u);
    // in pieces across the block boundaries: 1000 x 'a' in pieces of 7
    const std::string a(1000, 'a');
    for (std::size_t i = 0; i < a.size(); i += 7) {
        h.update(bytes(std::string_view(a).substr(i, 7)));
    }
    EXPECT_EQ(hex(h.finish()), "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3");
}

TEST(Esp32s3Sha, StreamsSharingTheUnitSaveAndResumeTheirState) {
    // two hashes in turns, 50 bytes each: each one's state must survive the other's blocks
    SoftSha256 x, y;
    const std::string a(200, 'a');
    const std::string m(200, 'm');
    for (std::size_t i = 0; i < 200; i += 50) {
        x.update(bytes(std::string_view(a).substr(i, 50)));
        y.update(bytes(std::string_view(m).substr(i, 50)));
    }
    const std::string dx = hex(x.finish());
    const std::string dy = hex(y.finish());
    SoftSha256 ref;
    ref.update(bytes(a));
    EXPECT_EQ(dx, hex(ref.finish()));
    ref.update(bytes(m));
    EXPECT_EQ(dy, hex(ref.finish()));
    EXPECT_NE(dx, dy);
}

TEST(Esp32s3TimerGroup, DividerAndWatchdogTicks) {
    EXPECT_EQ(s3c::gptimer_divider({.source_hz = 80'000'000, .tick_hz = 1'000'000}), 80u);
    EXPECT_EQ(s3c::gptimer_divider({.source_hz = 40'000'000, .tick_hz = 20'000'000, .xtal = true}), 2u);
    EXPECT_EQ(s3c::gptimer_divider({.source_hz = 80'000'000, .tick_hz = 80'000'000}), 0u);  // divider 1
    EXPECT_EQ(s3c::gptimer_divider({.source_hz = 80'000'000, .tick_hz = 3'000'000}), 0u);   // not integer
    EXPECT_EQ(s3c::gptimer_divider({.source_hz = 65'536'000, .tick_hz = 1'000}), 65536u);
    EXPECT_EQ(s3c::gptimer_divider({.source_hz = 80'000'000, .tick_hz = 1'000}), 0u);  // 80000 > 65536
    // ESP-IDF's prescaler 40000 at 80 MHz: 500 us per tick
    EXPECT_EQ(s3c::watchdog_ticks({.apb_hz = 80'000'000, .timeout_ms = 2000}), 4000u);
    EXPECT_EQ(s3c::watchdog_ticks({.apb_hz = 80'000'000, .timeout_ms = 1}), 2u);  // rounded up
    EXPECT_EQ(s3c::watchdog_ticks({.apb_hz = 80'000'000, .timeout_ms = 10, .prescaler = 8'000}), 100u);
    EXPECT_EQ(s3c::watchdog_ticks({.apb_hz = 80'000'000, .timeout_ms = 10, .prescaler = 70'000}), 0u);
}

TEST(Esp32s3Twai, BitTiming) {
    // 500 kbit/s from 80 MHz: 16 quanta, prescaler 10, sample point 87.5 %
    constexpr auto t = s3c::twai_bit_timing(80'000'000, 500'000, 875);
    static_assert(t.valid && t.prescaler == 10 && t.tseg1 == 13 && t.tseg2 == 2 && t.sjw == 2);
    EXPECT_EQ(t.sample_permille(), 875u);
    EXPECT_EQ(s3c::twai_btr0(t), 0x4004u);  // SJW-1 = 1 at [15:14], BRP/2-1 = 4
    EXPECT_EQ(s3c::twai_btr1(t), 0x1Cu);    // TSEG2-1 = 1 at [6:4], TSEG1-1 = 12
    for (std::uint32_t rate : {1'000'000u, 800'000u, 250'000u, 125'000u, 50'000u, 25'000u}) {
        const auto r = s3c::twai_bit_timing(80'000'000, rate, 875);
        ASSERT_TRUE(r.valid) << rate;
        EXPECT_EQ(r.prescaler % 2, 0u) << rate;
        EXPECT_EQ(80'000'000u, rate * r.prescaler * r.quanta()) << rate;
    }
    EXPECT_FALSE(s3c::twai_bit_timing(80'000'000, 3'000'000, 875).valid);  // fewer than 8 quanta
    EXPECT_FALSE(s3c::twai_bit_timing(80'000'000, 0, 875).valid);
}

TEST(Esp32s3Twai, FrameBufferLayout) {
    // twai_ll_format_frame_buffer: frame information, the identifier big-endian left-aligned
    const rtos::devices::CanFrame std_frame{.id = 0x5A5, .length = 3, .data = {0x11, 0x22, 0x33}};
    const auto b = s3c::twai_tx_buffer(std_frame);
    EXPECT_EQ(b[0], 0x03);
    EXPECT_EQ(b[1], 0x5A5 >> 3);
    EXPECT_EQ(b[2], (0x5A5 << 5) & 0xE0);
    EXPECT_EQ(b[3], 0x11);
    EXPECT_EQ(b[5], 0x33);
    EXPECT_EQ(s3c::twai_rx_frame(b), std_frame);
    const rtos::devices::CanFrame ext{.id = 0x1234'5678, .extended = true, .length = 8, .data = {1, 2, 3, 4, 5, 6, 7, 8}};
    const auto e = s3c::twai_tx_buffer(ext);
    EXPECT_EQ(e[0], 0x88);
    EXPECT_EQ(e[1], 0x91);  // 0x12345678 << 3 = 0x91A2B3C0
    EXPECT_EQ(e[4], 0xC0);
    EXPECT_EQ(e[5], 1);
    EXPECT_EQ(e[12], 8);
    EXPECT_EQ(s3c::twai_rx_frame(e), ext);
    auto remote = e;
    remote[0] |= 0x40;  // RTR: no data
    EXPECT_EQ(s3c::twai_rx_frame(remote).length, 0);
    auto long_dlc = b;
    long_dlc[0] = 0x0F;  // DLC 15 means 8 bytes
    EXPECT_EQ(s3c::twai_rx_frame(long_dlc).length, 8);
}

TEST(Esp32s3Twai, LastErrorFromErrorCodeCapture) {
    using E = rtos::devices::CanLastError;
    const auto code = [](E e) { return static_cast<std::uint8_t>(e); };
    EXPECT_EQ(s3c::twai_last_error(0u << 6), code(E::Bit1));
    EXPECT_EQ(s3c::twai_last_error(1u << 6), code(E::Form));
    EXPECT_EQ(s3c::twai_last_error(2u << 6), code(E::Stuff));
    EXPECT_EQ(s3c::twai_last_error(3u << 6 | 25), code(E::Ack));  // ACK slot
    EXPECT_EQ(s3c::twai_last_error(3u << 6 | 8), code(E::Crc));   // CRC sequence
    EXPECT_EQ(s3c::twai_last_error(3u << 6 | 10), code(E::Form));
}

TEST(Esp32s3Aes, ModeRegister) {
    EXPECT_EQ(s3c::aes::mode(16, false), 0u);  // AES-128 encrypt
    EXPECT_EQ(s3c::aes::mode(32, false), 2u);  // AES-256 encrypt
    EXPECT_EQ(s3c::aes::mode(16, true), 4u);
    EXPECT_EQ(s3c::aes::mode(32, true), 6u);
}

}  // namespace

// ---- LEDC -----------------------------------------------------------------------------------------

TEST(Esp32s3Ledc, DividerAsEspIdfComputesIt) {
    namespace l = rtos::port::esp32s3::ledc;
    // 80 MHz / (5 kHz * 2^13) = 1.953125: 500/256 exactly
    EXPECT_EQ(l::divider({.source_hz = 80'000'000, .frequency_hz = 5'000, .resolution_bits = 13}), 500u);
    EXPECT_EQ(l::frequency_mhz({.source_hz = 80'000'000, .frequency_hz = 5'000, .resolution_bits = 13}), 5'000'000u);
    // 80 MHz / (1 kHz * 2^10) = 78.125 = 20000/256
    EXPECT_EQ(l::divider({.source_hz = 80'000'000, .frequency_hz = 1'000, .resolution_bits = 10}), 20'000u);
    // 80 MHz / (3 kHz * 2^10) = 26.0417: 6666.67/256, rounded to 6667 -> 2999.85 Hz
    EXPECT_EQ(l::divider({.source_hz = 80'000'000, .frequency_hz = 3'000, .resolution_bits = 10}), 6'667u);
    EXPECT_EQ(l::frequency_mhz({.source_hz = 80'000'000, .frequency_hz = 3'000, .resolution_bits = 10}), 2'999'850u);
    // out of reach: divider below 1.0 (40 MHz at 14 bits gives at most 2441 Hz) and above 1023.99
    EXPECT_EQ(l::divider({.source_hz = 40'000'000, .frequency_hz = 5'000, .resolution_bits = 14}), 0u);
    EXPECT_EQ(l::divider({.source_hz = 80'000'000, .frequency_hz = 10, .resolution_bits = 1}), 0u);
    EXPECT_EQ(l::divider({.source_hz = 80'000'000, .frequency_hz = 1'000, .resolution_bits = 15}), 0u);
    // register value: divider [21:4], resolution [3:0]
    EXPECT_EQ(l::timer_conf({.source_hz = 80'000'000, .frequency_hz = 1'000, .resolution_bits = 10}), 20'000u << 4 | 10u);
    // 100 % duty except at 14 bits (the erratum)
    EXPECT_EQ(l::max_duty(10), 1024u);
    EXPECT_EQ(l::max_duty(14), 16'383u);
}

// ---- SPI master -----------------------------------------------------------------------------------

TEST(Esp32s3Spi, ClockDivider) {
    namespace s = rtos::port::esp32s3;
    // 10 MHz from 80: 8 = pre 1 * n 8; the larger n among equal ones (pre 1, n 8 vs pre 2, n 4)
    EXPECT_EQ(s::spi_clock(80'000'000, 10'000'000).pre, 1u);
    EXPECT_EQ(s::spi_clock(80'000'000, 10'000'000).n, 8u);
    // 40 MHz: n 2
    EXPECT_EQ(s::spi_clock(80'000'000, 40'000'000).hz(80'000'000), 40'000'000u);
    // never faster than asked: 3 MHz -> 80 / 27 = 2.96 MHz (n 27) or pre 2 * n 14 = 2.857: 2.96
    EXPECT_EQ(s::spi_clock(80'000'000, 3'000'000).hz(80'000'000), 2'962'962u);
    // 1 MHz: 80 = pre 2 * n 40 (n 64 needs pre 1.25)
    EXPECT_EQ(s::spi_clock(80'000'000, 1'000'000).pre, 2u);
    EXPECT_EQ(s::spi_clock(80'000'000, 1'000'000).n, 40u);
    // slowest: 80 MHz / (16 * 64) = 78125 Hz; below that none
    EXPECT_EQ(s::spi_clock(80'000'000, 78'125).hz(80'000'000), 78'125u);
    EXPECT_EQ(s::spi_clock(80'000'000, 78'000).n, 0u);
    // register: n 8 -> L 7, H 3 (50 %), N 7, PRE 0
    EXPECT_EQ(s::spi_clock_reg({1, 8}), 7u | 3u << 6 | 7u << 12 | 0u << 18);
}

// What the GDMA receives is whole words; the bytes before and behind them go through the SPI's buffer.
TEST(Esp32s3Spi, DmaReceivesWholeWords) {
    namespace s = rtos::port::esp32s3;
    for (std::uintptr_t address = 0x3FC9'0000; address < 0x3FC9'0004; ++address) {
        for (std::size_t n = 8; n < 80; ++n) {
            const s::SpiDmaSplit split = s::spi_dma_split(address, n);
            EXPECT_EQ((address + split.head) % 4, 0u);
            EXPECT_EQ(split.body % 4, 0u);
            EXPECT_GE(split.body, 4u);
            EXPECT_LT(split.head, 4u);
            EXPECT_LT(n - split.head - split.body, 4u);
        }
    }
    EXPECT_EQ(s::spi_dma_split(0x3FC9'0000, 1514).body, 1512u) << "a frame at a word boundary: 2 bytes behind it";
}

// GDMA descriptors as dma_types.h lays them out; a chain splits at 4092 bytes and ends in suc_eof.
TEST(Esp32s3Gdma, DescriptorChain) {
    namespace gdma = rtos::port::esp32s3::gdma;
    static_assert(gdma::descriptor_word(4092, 4092, false) == (1u << 31 | 4092u << 12 | 4092u));
    static_assert(gdma::descriptor_word(8, 8, true) == (1u << 31 | 1u << 30 | 8u << 12 | 8u));
    static std::array<std::byte, 9000> buf{};
    static gdma::Chain<9000> chain;
    const gdma::Descriptor* d = chain.link(buf);
    std::vector<std::uint32_t> lengths;
    const std::byte* expect = buf.data();
    for (; d != nullptr; d = d->next) {
        EXPECT_EQ(d->buffer, expect);
        lengths.push_back(d->dw0 >> 12 & 0xFFF);
        expect += d->dw0 & 0xFFF;
        EXPECT_EQ((d->dw0 & gdma::suc_eof) != 0, d->next == nullptr);
    }
    EXPECT_EQ(lengths, (std::vector<std::uint32_t>{4092, 4092, 816}));
}

// RMT symbols as rmt_types.h packs them; the channel divider is a whole 1..256.
TEST(Esp32s3Rmt, SymbolsAndDivider) {
    namespace rmt = rtos::port::esp32s3::rmt;
    static_assert(rmt::symbol(true, 8, false, 4) == (8u | 1u << 15 | 4u << 16));
    static_assert(rmt::symbol(false, 0x7FFF, true, 1) == (0x7FFFu | 1u << 16 | 1u << 31));
    constexpr rmt::Symbol s = rmt::symbol(true, 300, true, 12);
    static_assert(rmt::level0(s) && rmt::duration0(s) == 300 && rmt::level1(s) && rmt::duration1(s) == 12);
    EXPECT_EQ(rmt::channel_divider(80'000'000, 10'000'000), 8u);
    EXPECT_EQ(rmt::channel_divider(80'000'000, 312'500), 256u);
    EXPECT_EQ(rmt::channel_divider(80'000'000, 80'000'000), 1u);
    EXPECT_EQ(rmt::channel_divider(80'000'000, 300'000), 0u);  // below 80 MHz / 256
    EXPECT_EQ(rmt::channel_divider(80'000'000, 3'000'000), 0u);  // not a whole divider
}

// LED line on the RMT (led_rmt.hpp): one symbol per bit, high 300/700 ns of 1300 ns, and one
// symbol that holds the reset low; 20 MHz meets the chipset, 2 MHz (500 ns ticks) does not.
TEST(Esp32s3Rmt, LedSymbols) {
    namespace rmt = rtos::port::esp32s3::rmt;
    constexpr rmt::LedTicks t = rmt::led_ticks(rtos::led::ws2812, 20'000'000);
    static_assert(t.t0h == 6 && t.t0l == 20 && t.t1h == 14 && t.t1l == 12 && t.reset == 6000);
    static_assert(rmt::led_ticks_ok(rtos::led::ws2812, 20'000'000));
    static_assert(rmt::led_ticks_ok(rtos::led::ws2812, 10'000'000));
    static_assert(!rmt::led_ticks_ok(rtos::led::ws2812, 2'000'000));
    const std::array<std::uint8_t, 1> byte{0xA0};
    std::array<rmt::Symbol, 9> out{};
    ASSERT_EQ(rmt::led_symbols(byte, t, out), 9u);
    EXPECT_EQ(out[0], rmt::symbol(true, 14, false, 12));
    EXPECT_EQ(out[1], rmt::symbol(true, 6, false, 20));
    EXPECT_EQ(out[2], out[0]);
    EXPECT_EQ(out[7], out[1]);
    EXPECT_EQ(out[8], rmt::symbol(false, 3000, false, 3000));
    std::array<rmt::Symbol, 8> small{};
    EXPECT_EQ(rmt::led_symbols(byte, t, small), 0u);
    // capacity: one RGB LED per block of 48 words, seven with four blocks
    using One = rmt::LedLine<{.channel = 0, .pin = {48}, .source_hz = 80'000'000, .resolution_hz = 20'000'000},
                             rtos::led::ws2812>;
    using Four = rmt::LedLine<{.channel = 0, .pin = {48}, .source_hz = 80'000'000, .resolution_hz = 20'000'000,
                               .mem_blocks = 4},
                              rtos::led::ws2812>;
    static_assert(One::max_bytes == 5 && Four::max_bytes == 23);
    static_assert(rtos::led::LedLine<One>);
}

// PCNT: the glitch filter counts APB cycles (pulse_cnt.c: apb_hz / 1e6 * ns / 1000, at most
// 1023), CONF0 packs NEG/POS/HCTRL/LCTRL per channel at 16 and 24 (pcnt_struct.h)
TEST(Esp32s3Pcnt, FilterAndConf0) {
    namespace pcnt = rtos::port::esp32s3::pcnt;
    EXPECT_EQ(pcnt::filter_threshold(80'000'000, 0), 0u);
    EXPECT_EQ(pcnt::filter_threshold(80'000'000, 1000), 80u);
    EXPECT_EQ(pcnt::filter_threshold(80'000'000, 12'787), 1022u);
    EXPECT_EQ(pcnt::filter_threshold(80'000'000, 20'000), ~0u);
    EXPECT_EQ(pcnt::filter_threshold(80'000'000, 10), ~0u);  // shorter than one APB cycle
    const pcnt::Channel up_or_down{.pulse = 10, .control = 11, .rising = pcnt::Edge::increase, .low = pcnt::Level::inverse};
    EXPECT_EQ(pcnt::conf0(up_or_down, {}, pcnt::event_threshold0, 0), 0x0044'4000u);
    const pcnt::Channel quad{.rising = pcnt::Edge::decrease, .falling = pcnt::Edge::increase, .high = pcnt::Level::hold,
                             .low = pcnt::Level::keep};
    EXPECT_EQ(pcnt::conf0({}, quad, 0, 80), 0x2900'0000u | 1u << 10 | 80u);
}

// Temperature sensor: the most accurate range that holds the wanted one
// (temperature_sensor_choose_best_range), the eFuse calibration's sign bit, and the conversion
// 0.4386 raw - 27.88 offset - 20.52 (temperature_sensor_ll.h)
TEST(Esp32s3Temperature, RangeCalibrationConversion) {
    namespace ts = rtos::port::esp32s3::tsens;
    EXPECT_EQ(ts::best_range(-10, 80), 2);    // offset 0, within 1 C
    EXPECT_EQ(ts::best_range(20, 100), 1);    // offset -1
    EXPECT_EQ(ts::best_range(50, 125), 0);
    EXPECT_EQ(ts::best_range(-40, 20), 4);
    EXPECT_EQ(ts::best_range(-30, 50), 3);    // -30 is outside -10..80: offset 1
    EXPECT_EQ(ts::best_range(-40, 125), -1);
    EXPECT_EQ(ts::calibration_tenths(0x0000'0050u), 0);          // block version 0: not calibrated
    EXPECT_EQ(ts::calibration_tenths(5u << 4 | 1u), 5);
    EXPECT_EQ(ts::calibration_tenths((0x100u | 7u) << 4 | 1u), -7);
    EXPECT_EQ(ts::tenths_c(104, 0, 0), 251);                    // 0.4386 * 104 - 20.52 = 25.09
    EXPECT_EQ(ts::tenths_c(104, 0, 5), 246);
    EXPECT_EQ(ts::tenths_c(0, 0, 0), -205);
    EXPECT_EQ(ts::tenths_c(200, -2, 0), 1230);                  // 87.72 + 55.76 - 20.52 = 122.96
}

// ADC self-calibration (adc_hal_self_calibration): the binary search ends on the smallest code
// that reads 0, and ten results give the mean of the eight middle ones, rounded up from a
// remainder of 4
TEST(Esp32s3Adc, SelfCalibrationSearchAndMean) {
    namespace adc = rtos::port::esp32s3::adc;
    for (const std::uint32_t edge : {1u, 7u, 2272u, 2048u, 4095u}) {
        EXPECT_EQ(adc::search_code([edge](std::uint32_t code) { return code >= edge; }), edge) << edge;
    }
    EXPECT_EQ(adc::calibration_code({2272, 2272, 2272, 2272, 2272, 2272, 2272, 2272, 2272, 2272}), 2272u);
    // without 1000 and 3000: 8 * 2270 + 3 -> remainder 3, down; + 4 -> up
    EXPECT_EQ(adc::calibration_code({1000, 2270, 2270, 2270, 2270, 2270, 2270, 2270, 2273, 3000}), 2270u);
    EXPECT_EQ(adc::calibration_code({1000, 2270, 2270, 2270, 2270, 2270, 2270, 2271, 2273, 3000}), 2271u);
}

// MCPWM prescales: 160 MHz / resolution split into a group and a timer prescale of 1..256 each,
// the smallest group prescale that works; unreachable resolutions give 0
TEST(Esp32s3Mcpwm, Prescale) {
    namespace m = rtos::port::esp32s3::mcpwm;
    auto check = [](std::uint32_t hz, std::uint32_t g, std::uint32_t t) {
        const m::Prescale p = m::prescale(hz);
        EXPECT_EQ(p.group, g) << hz;
        EXPECT_EQ(p.timer, t) << hz;
    };
    check(160'000'000, 1, 1);
    check(1'000'000, 1, 160);
    check(10'000'000, 1, 16);
    check(500'000, 2, 160);       // 320: 256 too small for the timer alone
    check(10'000, 64, 250);       // 16000 = 64 * 250
    check(3'000'000, 0, 0);       // 160/3 not whole
    check(1'000, 0, 0);           // 160000 > 256 * 256
    check(0, 0, 0);
}

// I2S MCLK divider (hal_utils_calc_clk_div_frac_accurate, max fraction 512) and its register
// encoding (i2s_ll_tx_set_mclk): 160 MHz / 12.288 MHz = 13 + 1/48; a whole division has no
// fraction; a remainder close to 1 carries into the integer
TEST(Esp32s3I2s, MclkDivision) {
    namespace i = rtos::port::esp32s3::i2s;
    const i::MclkDivision d = i::mclk_division(160'000'000, 12'288'000);
    EXPECT_EQ(d.integer, 13u);
    EXPECT_EQ(d.numerator, 1u);
    EXPECT_EQ(d.denominator, 48u);
    EXPECT_EQ(i::mclk_hz(160'000'000, d), 12'288'000u);
    // yn1 0 (1 * 2 <= 48), z = 1, x = 47, y = 0
    EXPECT_EQ(i::clkm_div_conf(d), 47u << 18 | 1u);
    const i::MclkDivision w = i::mclk_division(160'000'000, 10'000'000);
    EXPECT_EQ(w.integer, 16u);
    EXPECT_EQ(w.numerator, 0u);
    EXPECT_EQ(i::clkm_div_conf(w), 0u);
    EXPECT_EQ(i::mclk_division(160'000'000, 80'000'001).integer, 2u);     // 1.99999998: the remainder carries
    EXPECT_EQ(i::mclk_division(160'000'000, 80'000'001).numerator, 0u);
    EXPECT_EQ(i::mclk_division(160'000'000, 100'000).integer, 0u);        // 1600 > 255
    // 44.1 kHz * 256 = 11.2896 MHz: 14 + b/a, b/a near 0.1724
    const i::MclkDivision c = i::mclk_division(160'000'000, 11'289'600);
    EXPECT_EQ(c.integer, 14u);
    EXPECT_NEAR(static_cast<double>(c.numerator) / c.denominator, 0.17234, 0.0005);
    // yn1 for a fraction above one half: 3/5 -> z = 2, x = 1, y = 1
    EXPECT_EQ(i::clkm_div_conf({.integer = 4, .numerator = 3, .denominator = 5}), 1u << 27 | 1u << 18 | 1u << 9 | 2u);
    // TX_CONF1 for 16 bits, BCK divider 8: BCK_NO_DLY, MSB_SHIFT, 15 in the three widths, 7, WS 15
    EXPECT_EQ(i::conf1(16, 8, true), 1u << 30 | 1u << 29 | 15u << 24 | 15u << 18 | 15u << 13 | 7u << 7 | 15u);
}

// Touch sensor fields (touch_sensor_ll.h): the upper voltage limit index splits into DREFH (its
// two low bits, at 6) and DRANGE (the rest, at 2); the charge speed of channel n sits at 29 - 3n
// in TOUCH_DAC (0..9) or TOUCH_DAC1 (10..14)
TEST(Esp32s3Touch, Fields) {
    namespace t = rtos::port::esp32s3::touch;
    EXPECT_EQ(t::high_limit_bits(11), 3u << 6 | 2u << 2);   // 2.2 V
    EXPECT_EQ(t::high_limit_bits(0), 0u);                   // 0.9 V
    EXPECT_EQ(t::high_limit_bits(15), 3u << 6 | 3u << 2);   // 2.7 V: the reset value
    EXPECT_EQ(t::speed_shift(0), 29u);
    EXPECT_EQ(t::speed_shift(9), 2u);
    EXPECT_EQ(t::speed_shift(10), 29u);
    EXPECT_EQ(t::speed_shift(14), 17u);
}

// RTC watchdog: the timeout in RTC_SLOW cycles rounded up, too short or too long refused; the
// stage-0 configuration word (rwdt_ll: EN, STG0, reset lengths 3.2 us, both CPUs, paused in sleep)
TEST(Esp32s3RtcWdt, CyclesAndConfig) {
    namespace w = rtos::port::esp32s3::rwdt;
    using rtos::port::esp32s3::RtcWatchdogAction;
    EXPECT_EQ(w::cycles({.timeout_ms = 20}), 2720u);
    EXPECT_EQ(w::cycles({.timeout_ms = 1, .slow_hz = 150'001}), 151u);
    EXPECT_EQ(w::cycles({.timeout_ms = 0}), 0u);
    EXPECT_EQ(w::cycles({.timeout_ms = 40'000'000}), 0u);  // 5.44e9 cycles
    EXPECT_EQ(w::config0(RtcWatchdogAction::Interrupt), 0x9007'EE00u);
    EXPECT_EQ(w::config0(RtcWatchdogAction::ResetSystem), 0xB007'EE00u);
}

// LCD i80: LCD_CLOCK for WR rates that divide 80 MHz (PLL_F160M / 2): CLKCNT_N = prescale - 1, or
// CLK_EQU_SYSCLK for 80 MHz itself; rates that do not divide or need more than 64 refused
TEST(Esp32s3LcdI80, ClockRegister) {
    namespace l = rtos::port::esp32s3::lcd;
    constexpr std::uint32_t base = 1u << 31 | 3u << 29 | 2u << 9 | 1u << 7;
    EXPECT_EQ(l::clock_reg(2'000'000), base | 39u);
    EXPECT_EQ(l::clock_reg(10'000'000), base | 7u);
    EXPECT_EQ(l::clock_reg(40'000'000), base | 1u);
    EXPECT_EQ(l::clock_reg(80'000'000), base | 1u << 6 | 1u);
    EXPECT_EQ(l::clock_reg(1'250'000), base | 63u);
    EXPECT_EQ(l::clock_reg(1'000'000), 0u);     // prescale 80
    EXPECT_EQ(l::clock_reg(3'000'000), 0u);     // does not divide
    EXPECT_EQ(l::clock_reg(0), 0u);
}

// PSRAM: the MSPI clock words (mspi_ll.h: N = div - 1, H = div / 2 - 1, L = div - 1; div 1 =
// EQU_SYSCLK), the ID fields (the board's chip 0x1B5D0D: AP Memory, good die, 2 MB; QEMU's model
// 0x005DFF; a bad die), the window at the top of the data bus
TEST(Esp32s3Psram, ClockIdAndWindow) {
    namespace p = rtos::port::esp32s3::psram;
    EXPECT_EQ(p::clock_reg(1), 1u << 31);
    EXPECT_EQ(p::clock_reg(2), 0x0001'0001u);
    EXPECT_EQ(p::clock_reg(4), 0x0003'0103u);
    EXPECT_TRUE(p::id_valid(0x1B5D0D));
    EXPECT_EQ(p::id_size(0x1B5D0D), 2u * 1024 * 1024);
    EXPECT_EQ(p::id_size(0x005DFF), 2u * 1024 * 1024);
    EXPECT_EQ(p::id_size(0x405D0D), 8u * 1024 * 1024);
    EXPECT_EQ(p::id_size(0x265D0D), 8u * 1024 * 1024);
    EXPECT_EQ(p::id_size(0x6A5DFF), 16u * 1024 * 1024);
    EXPECT_FALSE(p::id_valid(0x1B550D));
    using Ram = rtos::port::esp32s3::Psram<{.size_bytes = 2 * 1024 * 1024}>;
    EXPECT_EQ(Ram::base, 0x3DE0'0000u);
}

// UHCI: CONF0 for a UART and the receive end conditions (CLK_EN, UARTn_CE, LEN_EOF / IDLE_EOF;
// separator, header and CRC off); a receive chain counts the bytes up to its suc_eof descriptor
TEST(Esp32s3Uhci, Conf0AndReceivedBytes) {
    namespace u = rtos::port::esp32s3::uhci;
    EXPECT_EQ(u::conf0(1, true, false), 1u << 11 | 1u << 3 | 1u << 9);
    EXPECT_EQ(u::conf0(0, false, true), 1u << 11 | 1u << 2 | 1u << 8);
    EXPECT_EQ(u::conf0(2, true, true), 1u << 11 | 1u << 4 | 1u << 9 | 1u << 8);
    static std::array<std::byte, 5000> buffer{};
    rtos::port::esp32s3::gdma::Chain<5000> chain;
    chain.link(buffer);
    EXPECT_EQ(chain.received(), 5000u);  // as linked: 4092 + 908, the last with suc_eof
}

// Sigma-delta: the prescaler from APB 80 MHz (integer, 1..256) and SIGMADELTAn (PRESCALE - 1 in
// 15:8, the density as an 8-bit two's complement in 7:0)
TEST(Esp32s3Sdm, PrescaleAndChannelRegister) {
    namespace sd = rtos::port::esp32s3::sdm;
    EXPECT_EQ(sd::prescale(1'000'000), 80u);
    EXPECT_EQ(sd::prescale(80'000'000), 1u);
    EXPECT_EQ(sd::prescale(312'500), 256u);
    EXPECT_EQ(sd::prescale(300'000), 0u);   // not an integer divider
    EXPECT_EQ(sd::prescale(100'000), 0u);   // 800 > 256
    EXPECT_EQ(sd::channel_reg(80, 0), 79u << 8);
    EXPECT_EQ(sd::channel_reg(80, -64), 79u << 8 | 0xC0u);
    EXPECT_EQ(sd::channel_reg(256, 127), 0xFF7Fu);
}

// Camera side of LCD_CAM: CAM_CTRL (PLL_F160M / 2, no VSYNC EOF) and CAM_CTRL1 (REC_DATA_BYTELEN =
// bytes - 1, nothing inverted, 8 bits, DE mode)
TEST(Esp32s3Camera, ControlRegisters) {
    namespace c = rtos::port::esp32s3::cam;
    EXPECT_EQ(c::ctrl_value, 3u << 29 | 2u << 9);
    EXPECT_EQ(c::ctrl1_value(20), 19u);
    EXPECT_EQ(c::ctrl1_value(65536), 0xFFFFu);
}

// SD/MMC clock dividers as ESP-IDF picks them (sd_host_slot_get_clk_dividers), the clock generator
// register (sdmmc_struct.h clock) and the command register (sdmmc_hw_cmd_t)
TEST(Esp32s3Sdmmc, DividersAndCommand) {
    namespace m = rtos::port::esp32s3::sdmmc;
    static_assert(m::dividers(400'000).host_div == 10 && m::dividers(400'000).card_div == 20);
    EXPECT_EQ(m::dividers(400'000).hz(), 400'000u);
    EXPECT_EQ(m::dividers(20'000'000).hz(), 20'000'000u);
    EXPECT_EQ(m::dividers(50'000'000).hz(), 40'000'000u);
    // 160 / 10 = 16 > 15: host 2, card ceil(80 MHz / (2 * 10 MHz)) = 4, 160 / 2 / 8 = 10 MHz
    EXPECT_EQ(m::dividers(10'000'000).host_div, 2u);
    EXPECT_EQ(m::dividers(10'000'000).card_div, 4u);
    EXPECT_EQ(m::dividers(15'000'000).host_div, 11u);  // 160 / 15 = 10.67: up to 11 (14.5 MHz)
    EXPECT_LE(m::dividers(15'000'000).hz(), 15'000'000u);
    EXPECT_EQ(m::dividers(100).host_div, 0u);          // below what the dividers reach
    // div 10: N = L = 9, H = 4, PLL, phase_dout 90 degrees
    EXPECT_EQ(m::clock_reg(10), 1u << 23 | 9u << 17 | 9u << 13 | 4u << 9 | 1u);
    // CMD8 with a short response and CRC on slot 0; CMD0 with the init clocks; a clock update on slot 1
    EXPECT_EQ(m::cmd_reg(8, m::Response::short_crc, false, 0), 8u | 1u << 6 | 1u << 8 | 1u << 13 | 1u << 29 | 1u << 31);
    EXPECT_EQ(m::cmd_reg(0, m::Response::none, true, 0), 1u << 13 | 1u << 15 | 1u << 29 | 1u << 31);
    EXPECT_EQ(m::clock_update_cmd(1), 1u << 13 | 1u << 16 | 1u << 21 | 1u << 29 | 1u << 31);
}

// Dedicated GPIO pad list: an input channel on an output channel's pad shares its entry (the pad
// reads itself), one on another pad gets an input entry; signals PRO_ALONEGPIO 221 + channel
TEST(Esp32s3DedicGpio, PinList) {
    namespace g = rtos::port::esp32s3::gpio;
    constexpr rtos::port::esp32s3::DedicGpioConfig c{.outputs = 2, .out = {{{10}, {11}}}, .inputs = 3, .in = {{{10}, {4}, {11}}}};
    constexpr auto pins = rtos::port::esp32s3::dedic_gpio::pins<c>();
    static_assert(pins.size() == 3);
    static_assert(g::valid(pins));
    EXPECT_EQ(pins[0].pin.number, 10);
    EXPECT_EQ(static_cast<unsigned>(pins[0].out_signal), 221u);
    EXPECT_TRUE(pins[0].has_in_signal);
    EXPECT_EQ(static_cast<unsigned>(pins[0].in_signal), 221u);
    EXPECT_EQ(pins[1].pin.number, 11);
    EXPECT_EQ(static_cast<unsigned>(pins[1].out_signal), 222u);
    EXPECT_EQ(static_cast<unsigned>(pins[1].in_signal), 223u);
    EXPECT_EQ(pins[2].pin.number, 4);
    EXPECT_EQ(pins[2].mode, g::Mode::Input);
    EXPECT_FALSE(pins[2].has_out_signal);
    EXPECT_EQ(static_cast<unsigned>(pins[2].in_signal), 222u);
}

// Debug assistant event bits (assist_debug_reg.h CORE_0_INTERRUPT_ENA): area n read 2n, write
// 2n + 1, SP_SPILL_MIN 8, SP_SPILL_MAX 9; the interrupt source from ASSIST_DEBUG_INTR_MAP (0x14C)
TEST(Esp32s3AssistDebug, EventBits) {
    namespace ad = rtos::port::esp32s3::assist_debug;
    static_assert(ad::area_bits(ad::Area::dram0_0, true, true) == (ad::dram0_0_read | ad::dram0_0_write));
    EXPECT_EQ(ad::area_bits(ad::Area::dram0_1, false, true), 1u << 3);
    EXPECT_EQ(ad::area_bits(ad::Area::pif_1, true, false), 1u << 6);
    EXPECT_EQ(ad::area_bits(ad::Area::pif_0, false, false), 0u);
    EXPECT_EQ(ad::sp_below, 1u << 8);
    EXPECT_EQ(ad::sp_above, 1u << 9);
    EXPECT_EQ(ad::irq_source * 4, 0x14Cu);
}

// USB-Serial-JTAG: interrupt source from USB_DEVICE_INT_MAP (0x180), the INT bits of
// usb_serial_jtag_reg.h (SOF 1, SERIAL_OUT_RECV_PKT 2, SERIAL_IN_EMPTY 3)
TEST(Esp32s3UsbSerialJtag, Constants) {
    namespace usj = rtos::port::esp32s3::usb_serial_jtag;
    EXPECT_EQ(usj::irq_source * 4, 0x180u);
    EXPECT_EQ(usj::int_sof | usj::int_out_recv_pkt | usj::int_in_empty, 0xEu);
    EXPECT_EQ(usj::packet_bytes, 64u);
}

// Light sleep: the XTAL buffer wait in RTC_SLOW ticks (rtc_time_us_to_slowclk, rounded up), the
// TIMER1 fields of rtc_cntl_reg.h, the sleep LDO fields of regi2c_dig_reg.h
TEST(Esp32s3Sleep, WaitTimesAndFields) {
    namespace sl = rtos::port::esp32s3::sleep;
    EXPECT_EQ(sl::us_to_slow_ticks(250, sl::rc_slow_hz), 34u);  // 250 us at 136 kHz: 34.0
    EXPECT_EQ(sl::us_to_slow_ticks(1, 136'000), 1u);
    EXPECT_EQ(sl::us_to_slow_ticks(0, 136'000), 0u);
    EXPECT_EQ(sl::reg::pll_buf_wait_mask | sl::reg::xtl_buf_wait_mask | sl::reg::ck8m_wait_mask, 0xFFFF'FFC0u);
    EXPECT_EQ(sl::reg::wakeup_cause - sl::reg::base, 0x130u);
    EXPECT_EQ(sl::dig_reg_ext_rtc_dreg_sleep.reg, 5);
    EXPECT_EQ(sl::dig_reg_ext_dig_dreg_sleep.reg, 7);
    // deep sleep: PD_CUR/BIAS_SLEEP deep and monitor 1, DBG_ATTEN_DEEP_SLP 14, DBG_ATTEN_MONITOR 0
    EXPECT_EQ(sl::bias_conf_deep, 0x003B'C000u);
    EXPECT_EQ(sl::bias_conf_deep & ~sl::reg::bias_conf_sleep_mask, 0u);
    EXPECT_EQ(sl::reg::reset_state - sl::reg::base, 0x38u);
    EXPECT_EQ(sl::reg::store6 - sl::reg::base, 0xC8u);
    EXPECT_EQ(sl::reg::dig_iso - sl::reg::base, 0x94u);
}

// eFuse read fields (efuse_ll.h): the wafer version from two registers (MINOR = HI << 3 | LO), the
// package, BLOCK2's version; the MAC address with the field's most significant byte first
TEST(Esp32s3Efuse, Fields) {
    namespace e = rtos::port::esp32s3::efuse;
    // the board's chip: v0.2, QFN56, BLOCK2 v1.2
    constexpr std::uint32_t sys3 = 2u << 18 | 0u << 21 | 2u << 24, sys5 = 0u << 23 | 0u << 24, part1_4 = 1;
    static_assert(e::chip_version(sys3, sys5) == e::ChipVersion{0, 2});
    EXPECT_EQ(e::chip_version(1u << 18, 1u << 23 | 1u << 24), (e::ChipVersion{1, 9}));
    EXPECT_EQ(e::package(1u << 21), 1u);
    EXPECT_EQ(e::block_version(sys3, part1_4), (e::ChipVersion{1, 2}));
    static_assert(e::mac_from_words(0xE2D25D64, 0x4827) == std::array<std::uint8_t, 6>{0x48, 0x27, 0xE2, 0xD2, 0x5D, 0x64});
}
