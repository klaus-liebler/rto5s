// SPDX-License-Identifier: MIT
//
// ESP32-S3 capacitive touch sensor: channels T1..T14 on GPIO1..14. A measurement charges and
// discharges the pad `charge_times` times between two voltage limits and counts the RTC_FAST
// clock cycles that takes: more capacitance (a finger) gives a larger raw value. This driver
// measures one channel at a time by software start (ESP-IDF's oneshot scanning), with the
// sensor's timeout: a pad that cannot reach the limits (shorted, or driven) gives nothing - or
// lets the FSM timer scan all its channels continuously in the background (ESP-IDF's
// touch_sensor_start_continuous_scanning): one channel every `interval_cycles` RTC_SLOW cycles,
// the latest raw value of each in its status register, SCAN_DONE after each round.
//
//   using Touch = TouchSensor<{.channels = 1u << 9}>;   // T9 = GPIO9
//   Touch::init();
//   if (auto raw = Touch::read(9)) { ... }              // one measurement now
//   Touch::start_scanning();                            // or: the timer measures all channels
//   if (Touch::scan_done()) { auto v = Touch::last(9); }
//
// Defaults as ESP-IDF's examples for the S3 (TOUCH_SENSOR_V2_DEFAULT_SAMPLE_CONFIG(500, 0.5 V,
// 2.2 V), charge speed 7, initial charge voltage floating, idle channels to ground, self bias).
// No benchmark/threshold/filter logic, no sleep wake-up, no waterproof or proximity functions:
// raw counts only. FSM timer: touch_ll_start_fsm / touch_ll_stop_fsm (TOUCH_START_FORCE 0,
// TOUCH_SLP_TIMER_EN [13] of TOUCH_CTRL2, TOUCH_SLEEP_CYCLES [15:0] of TOUCH_CTRL1 the interval).
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/rtc_cntl_reg.h (TOUCH_CTRL1 0x108,
// TOUCH_CTRL2 0x10C, TOUCH_SCAN_CTRL 0x110, TOUCH_SLP_THRES 0x114, TOUCH_TIMEOUT_CTRL 0x124,
// TOUCH_DAC 0x14C, TOUCH_DAC1 0x150, INT_RAW 0x44 TOUCH_DONE bit 6 / TOUCH_TIMEOUT bit 18,
// INT_CLR 0x4C), sens_reg.h (SAR_TOUCH_CONF 0x5C, SAR_TOUCH_CHN_ST 0x9C, SAR_TOUCH_STATUSn
// 0xA0 + 4n), rtc_io_reg.h (TOUCH_PADn 0x84 + 4n: RUE 27, RDE 28, TIE_OPT 21, XPD 20, MUX_SEL 19,
// FUN_IE 13); sequences: esp_hal_touch_sens/esp32s3/include/hal/touch_sensor_ll.h,
// touch_sens_hal.c (touch_hal_config_controller), esp_driver_touch_sens/common/
// touch_sens_common.c and hw_ver2/touch_version_specific.c (enable, oneshot scanning, channel
// configuration), esp_driver_gpio gpio_config_as_analog (the pad).
#pragma once

#include <cstdint>
#include <optional>

#include "rtos/port/esp32s3/gpio.hpp"

namespace rtos::port::esp32s3::touch {

/// TOUCH_DREFH/DRANGE from ESP-IDF's touch_volt_lim_h_t index (0.9 V .. 2.7 V: 0..15).
[[nodiscard]] constexpr std::uint32_t high_limit_bits(unsigned index) noexcept {
    return (index & 3u) << 6 | (index >> 2) << 2;
}

/// TOUCH_DAC (channels 0..9) or TOUCH_DAC1 (10..14): the charge speed's three bits at 29 - 3 n.
[[nodiscard]] constexpr unsigned speed_shift(unsigned channel) noexcept { return 29 - 3 * (channel % 10); }

namespace detail {
inline constexpr std::uintptr_t rtc = 0x6000'8000, sens = 0x6000'8800, rtcio = 0x6000'8400;
inline constexpr std::uintptr_t int_raw = rtc + 0x44, int_clr = rtc + 0x4C, ctrl1 = rtc + 0x108, ctrl2 = rtc + 0x10C,
                                scan_ctrl = rtc + 0x110, slp_thres = rtc + 0x114, timeout_ctrl = rtc + 0x124,
                                dac = rtc + 0x14C, dac1 = rtc + 0x150;
inline constexpr std::uintptr_t touch_conf = sens + 0x5C, chn_st = sens + 0x9C;
[[nodiscard]] constexpr std::uintptr_t status(unsigned ch) noexcept { return sens + 0xA0 + 4 * ch; }
[[nodiscard]] constexpr std::uintptr_t pad(unsigned ch) noexcept { return rtcio + 0x84 + 4 * ch; }
inline constexpr std::uint32_t int_done = 1u << 6, int_timeout = 1u << 18, int_scan_done = 1u << 4;
// TOUCH_CTRL2
inline constexpr std::uint32_t clkgate_en = 1u << 31, timer_force_done = 3u << 27, start_force = 1u << 16,
                               start_en = 1u << 15, slp_timer_en = 1u << 13, dbias = 1u << 12, xpd_wait_mask = 0xFFu << 17,
                               lim_mask = 3u << 6 | 3u << 4 | 3u << 2;
// TOUCH_SCAN_CTRL
inline constexpr std::uint32_t pad_map_mask = 0x7FFFu << 10, inactive_gnd = 1u << 8;
// TOUCH_PADn
inline constexpr std::uint32_t pad_rde = 1u << 28, pad_rue = 1u << 27, pad_tie = 1u << 21, pad_xpd = 1u << 20,
                               pad_mux = 1u << 19, pad_fun_ie = 1u << 13;
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace detail

}  // namespace rtos::port::esp32s3::touch

namespace rtos::port::esp32s3 {

struct TouchConfig {
    std::uint16_t channels;                 ///< bit n: channel Tn = GPIOn, n = 1..14
    std::uint16_t charge_times = 500;       ///< charge/discharge cycles per measurement
    std::uint8_t high_limit = 11;           ///< touch_volt_lim_h_t: 11 = 2.2 V
    std::uint8_t low_limit = 0;             ///< touch_volt_lim_l_t: 0 = 0.5 V
    std::uint8_t charge_speed = 7;          ///< 1 (slowest) .. 7
    std::uint32_t timeout_cycles = 200'000; ///< RTC_FAST cycles (about 11 ms at 17.5 MHz)
    std::uint16_t interval_cycles = 4;      ///< scanning: RTC_SLOW cycles between two channels (ESP-IDF: 32 us)
};

template <TouchConfig Config>
class TouchSensor {
    static_assert(Config.channels != 0 && (Config.channels & ~0x7FFEu) == 0, "touch channels: T1..T14");
    static_assert(Config.high_limit < 16 && Config.low_limit < 4, "touch voltage limits: 0..15 and 0..3");
    static_assert(Config.charge_speed >= 1 && Config.charge_speed <= 7, "touch charge speed: 1..7");
    static_assert(Config.timeout_cycles > 0 && Config.timeout_cycles <= 0x3F'FFFF, "touch timeout: 22 bits");
    static_assert(Config.charge_times > 0, "touch: at least one charge cycle");
    static_assert(Config.interval_cycles > 0, "touch: an interval of at least one RTC_SLOW cycle");

    static void force_done() noexcept {
        using namespace touch::detail;
        at(ctrl2) = at(ctrl2) | timer_force_done;
        at(ctrl2) = at(ctrl2) & ~timer_force_done;
    }

public:
    /// Pads to analog (no pulls, no digital input/output), the controller configured, software start.
    static void init() noexcept {
        using namespace touch::detail;
        std::uint32_t speed0 = at(dac), speed1 = at(dac1);
        for (unsigned ch = 1; ch < 15; ++ch) {
            if ((Config.channels >> ch & 1u) == 0) {
                continue;
            }
            gpio::analog(gpio::Pin{static_cast<std::uint8_t>(ch)});
            at(pad(ch)) = at(pad(ch)) & ~(pad_rde | pad_rue | pad_mux | pad_fun_ie | pad_xpd | pad_tie);
            auto& s = ch < 10 ? speed0 : speed1;
            s = (s & ~(7u << touch::speed_shift(ch))) | std::uint32_t{Config.charge_speed} << touch::speed_shift(ch);
        }
        at(dac) = speed0;
        at(dac1) = speed1;
        at(ctrl2) = at(ctrl2) | clkgate_en;
        at(chn_st) = 0x7FFFu << 15;  // TOUCH_CHANNEL_CLR: benchmarks
        at(ctrl2) = (at(ctrl2) & ~(xpd_wait_mask | lim_mask)) | 0xFFu << 17 | touch::high_limit_bits(Config.high_limit) |
                    std::uint32_t{Config.low_limit} << 4 | dbias;
        at(ctrl1) = std::uint32_t{Config.charge_times} << 16 | Config.interval_cycles;  // TOUCH_SLEEP_CYCLES
        at(slp_thres) = at(slp_thres) & ~(0x1Fu << 27);  // no sleep channel
        at(timeout_ctrl) = 1u << 22 | Config.timeout_cycles;
        at(scan_ctrl) = (at(scan_ctrl) & ~pad_map_mask) | inactive_gnd;
        at(touch_conf) = (at(touch_conf) & ~(3u << 16 | 0x7FFFu)) | Config.channels;  // raw data, outputs
        force_done();
        at(ctrl2) = at(ctrl2) | start_force;  // software start, no FSM timer
        at(int_clr) = int_done | int_timeout;
    }

    /// The FSM timer scans all configured channels from now on, one every interval_cycles,
    /// round after round (touch_ll_enable_fsm_timer(true), touch_ll_start_fsm). read() not
    /// until stop_scanning().
    static void start_scanning() noexcept {
        using namespace touch::detail;
        at(scan_ctrl) = (at(scan_ctrl) & ~pad_map_mask) | std::uint32_t{Config.channels} << 10;
        at(int_clr) = int_done | int_timeout | int_scan_done;
        force_done();
        at(ctrl2) = at(ctrl2) & ~start_force;
        force_done();
        at(ctrl2) = at(ctrl2) | slp_timer_en;
    }

    /// Scanning ends, software start again (touch_ll_stop_fsm, touch_ll_enable_fsm_timer(false)).
    static void stop_scanning() noexcept {
        using namespace touch::detail;
        at(ctrl2) = at(ctrl2) & ~(start_en | slp_timer_en);
        force_done();
        at(ctrl2) = at(ctrl2) | start_force;
        at(int_clr) = int_done | int_timeout | int_scan_done;
    }

    /// A scan round finished since the last call (TOUCH_SCAN_DONE, cleared here).
    [[nodiscard]] static bool scan_done() noexcept {
        using namespace touch::detail;
        if ((at(int_raw) & int_scan_done) == 0) {
            return false;
        }
        at(int_clr) = int_scan_done;
        return true;
    }

    /// Channel `ch`'s latest raw count from scanning (0 before its first measurement).
    [[nodiscard]] static std::uint32_t last(unsigned ch) noexcept {
        contract_assert(ch >= 1 && ch < 15 && (Config.channels >> ch & 1u) != 0);
        return touch::detail::at(touch::detail::status(ch)) & 0x3F'FFFF;
    }

    /// One measurement of channel `ch`: the raw count, nothing on timeout.
    [[nodiscard]] static std::optional<std::uint32_t> read(unsigned ch) noexcept {
        using namespace touch::detail;
        contract_assert(ch >= 1 && ch < 15 && (Config.channels >> ch & 1u) != 0);
        at(scan_ctrl) = (at(scan_ctrl) & ~pad_map_mask) | 1u << (10 + ch);
        at(int_clr) = int_done | int_timeout;
        at(ctrl2) = at(ctrl2) | start_en;
        at(ctrl2) = at(ctrl2) & ~start_en;
        std::uint32_t raw;
        while (((raw = at(int_raw)) & (int_done | int_timeout)) == 0) {
        }
        at(int_clr) = int_done | int_timeout;
        if ((raw & int_timeout) != 0) {
            force_done();
            return std::nullopt;
        }
        return at(status(ch)) & 0x3F'FFFF;
    }
};

}  // namespace rtos::port::esp32s3
