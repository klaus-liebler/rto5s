// SPDX-License-Identifier: MIT
//
// Compile-time configuration of the ESP32-S3 chip drivers: the register fields and analog values
// the drivers write are computed here exactly as on the target (they are constexpr). Expected
// values: ESP-IDF v6.0 (system_reg.h, clk_tree_ll.h clk_ll_bbpll_set_config, rtc_clk.c
// rtc_clk_cpu_freq_to_pll_mhz, rtc_init.c rtc_set_stored_dbias); the core-voltage vectors come
// from a literal transcription of rtc_init.c's C code (unsigned arithmetic included).
#include <gtest/gtest.h>

#include <array>
#include <vector>

#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/i2c.hpp"
#include "rtos/port/esp32s3/mpi.hpp"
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
