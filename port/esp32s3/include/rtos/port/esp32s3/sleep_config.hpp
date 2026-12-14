// SPDX-License-Identifier: MIT
//
// ESP32-S3 light sleep (sleep.hpp): the RTC_CNTL registers and values it writes, and the wait-time
// computation, apart from the run-time code (host tests: tests/port_config_esp32s3_test.cpp).
// Register fields: components/soc/esp32s3/register/soc/rtc_cntl_reg.h; values: ESP-IDF v6.0
// esp_hw_support/port/esp32s3/include/soc/rtc.h, regi2c_dig_reg.h.
#pragma once

#include <cstdint>

#include "rtos/port/esp32s3/clock.hpp"

namespace rtos::port::esp32s3::sleep {

namespace reg {
inline constexpr std::uintptr_t base = 0x6000'8000;
inline constexpr std::uintptr_t options0 = base + 0x00, slp_timer0 = base + 0x04, slp_timer1 = base + 0x08,
                                time_update = base + 0x0C, time0 = base + 0x10, time1 = base + 0x14,
                                state0 = base + 0x18, timer1 = base + 0x1C, timer2 = base + 0x20,
                                wakeup_state = base + 0x3C, int_raw = base + 0x44, int_clr = base + 0x4C,
                                slp_reject_conf = base + 0x68, clk_conf = base + 0x74, sdio_conf = base + 0x7C,
                                bias_conf = base + 0x80, rtc = base + 0x84, pwc = base + 0x88,
                                regulator_drv_ctrl = base + 0x8C, dig_pwc = base + 0x90, wakeup_cause = base + 0x130;
// OPTIONS0
inline constexpr std::uint32_t xtl_force_pu = 1u << 13;
// SLP_TIMER1
inline constexpr std::uint32_t main_timer_alarm_en = 1u << 16;
// TIME_UPDATE
inline constexpr std::uint32_t time_update_bit = 1u << 31;
// STATE0
inline constexpr std::uint32_t sleep_en = 1u << 31, slp_reject_cause_clr = 1u << 1;
// TIMER1: PLL_BUF_WAIT [31:24], XTL_BUF_WAIT [23:14], CK8M_WAIT [13:6]
inline constexpr std::uint32_t pll_buf_wait_shift = 24, xtl_buf_wait_shift = 14, ck8m_wait_shift = 6;
inline constexpr std::uint32_t pll_buf_wait_mask = 0xFFu << 24, xtl_buf_wait_mask = 0x3FFu << 14,
                               ck8m_wait_mask = 0xFFu << 6;
// TIMER2: ULPCP_TOUCH_START_WAIT [23:15]
inline constexpr std::uint32_t touch_start_wait_shift = 15, touch_start_wait_mask = 0x1FFu << 15;
// WAKEUP_STATE: WAKEUP_ENA [31:15]
inline constexpr std::uint32_t wakeup_ena_shift = 15, wakeup_ena_mask = 0x1FFFFu << 15;
// INT_RAW / INT_CLR
inline constexpr std::uint32_t slp_wakeup_int = 1u << 0, slp_reject_int = 1u << 1, main_timer_int = 1u << 10;
// SLP_REJECT_CONF: SLEEP_REJECT_ENA [29:12], LIGHT_SLP_REJECT_EN [30], DEEP_SLP_REJECT_EN [31]
inline constexpr std::uint32_t sleep_reject_ena_mask = 0x3FFFFu << 12, light_slp_reject_en = 1u << 30,
                               deep_slp_reject_en = 1u << 31;
// CLK_CONF
inline constexpr std::uint32_t ck8m_force_pu = 1u << 26, xtal_global_force_nogating = 1u << 28;
// SDIO_CONF
inline constexpr std::uint32_t sdio_pd_en = 1u << 21, sdio_force = 1u << 22;
// BIAS_CONF: PD_CUR_DEEP_SLP 14, PD_CUR_MONITOR 15, BIAS_SLEEP_DEEP_SLP 16, BIAS_SLEEP_MONITOR 17,
// DBG_ATTEN_DEEP_SLP [21:18], DBG_ATTEN_MONITOR [25:22]
inline constexpr std::uint32_t bias_conf_sleep_mask = 0xFu << 14 | 0xFu << 18 | 0xFu << 22;
// RTC (RTC_CNTL_REG)
inline constexpr std::uint32_t regulator_force_pu = 1u << 31;
// PWC
inline constexpr std::uint32_t fastmem_force_lpu = 1u << 8, slowmem_force_lpu = 1u << 11, pd_en = 1u << 20;
// REGULATOR_DRV_CTRL: DG_VDD_DRV_B_SLP [19:12]
inline constexpr std::uint32_t dg_vdd_drv_b_slp_shift = 12, dg_vdd_drv_b_slp_mask = 0xFFu << 12;
// DIG_PWC
inline constexpr std::uint32_t lslp_mem_force_pu = 1u << 4, dg_peri_pd_en = 1u << 28, cpu_top_pd_en = 1u << 29,
                               wifi_pd_en = 1u << 30, dg_wrap_pd_en = 1u << 31;
}  // namespace reg

// rtc.h (esp_hw_support/port/esp32s3/include/soc)
inline constexpr std::uint32_t dbias_1v10 = 23;              // RTC_CNTL_DBIAS_1V10
inline constexpr std::uint32_t dg_vdd_drv_b_slp_default = 0xF;
inline constexpr std::uint32_t pll_buf_wait_slp_cycles = 1, ck8m_wait_slp_cycles = 4, xtl_buf_wait_slp_us = 250;
inline constexpr std::uint32_t touch_start_wait_in_sleep = 0xFF, touch_start_wait_default = 0x10;
inline constexpr std::uint32_t rtc_timer_trig_en = 1u << 3;  // RTC_TIMER_TRIG_EN
// the analog bus (regi2c_dig_reg.h): the core LDOs' sleep voltages
inline constexpr clock::regi2c::Field dig_reg_ext_rtc_dreg_sleep{0x6D, 1, 5, 4, 0};
inline constexpr clock::regi2c::Field dig_reg_ext_dig_dreg_sleep{0x6D, 1, 7, 4, 0};

/// RTC_SLOW ticks for a time (rtc_time_us_to_slowclk with an uncalibrated period): rounded up.
[[nodiscard]] constexpr std::uint32_t us_to_slow_ticks(std::uint32_t us, std::uint32_t slow_hz) noexcept {
    return static_cast<std::uint32_t>((static_cast<std::uint64_t>(us) * slow_hz + 999'999u) / 1'000'000u);
}

/// The RC_SLOW oscillator's nominal rate, the RTC timer's clock after reset (soc_caps.h
/// SOC_CLK_RC_SLOW_FREQ_APPROX); the real one varies by chip and temperature.
inline constexpr std::uint32_t rc_slow_hz = 136'000;

}  // namespace rtos::port::esp32s3::sleep
