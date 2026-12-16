// SPDX-License-Identifier: MIT
//
// ESP32-S3 light sleep with the RTC timer as wake-up source, the way ESP-IDF v6.0 enters it
// (esp_hw_support/sleep_modes.c esp_sleep_start, port/esp32s3/rtc_sleep.c rtc_sleep_init /
// rtc_sleep_low_init / rtc_sleep_start, esp_hal_rtc_timer rtc_timer_ll.h), with nothing powered
// down: the digital part keeps its state and the CPU continues after the call.
//
//   1. CPU to XTAL (rtc_clk_cpu_freq_set_xtal_for_sleep); the BBPLL is left to the sleep state
//      machine, which powers it down while asleep
//   2. rtc_sleep_get_default_config(0) + rtc_sleep_init: no domain powered down, XTAL and the
//      8 MHz oscillator kept on, regulator on, sleep voltages 1.1 V (RTC_CNTL_DBIAS_1V10)
//   3. rtc_sleep_low_init (light sleep wait times), the alarm in SLP_TIMER0/1
//   4. rtc_sleep_start: WAKEUP_ENA = RTC timer, no reject sources, SLEEP_EN, wait for the wake-up
//      (or reject) flag; rtc_sleep_finish
//   5. the clock tree again (clock::configure, as rtc_clk_cpu_freq_set_config after wake-up)
//
// The sequence runs from IRAM (flatten: nothing it calls is left in flash; the analog bus is the
// ROM's), with interrupts off: the flash clock comes from the PLL, which the sleep state machine
// powers down, until step 5 has configured it again.
// Deep sleep (deep_sleep): the same steps with esp_deep_sleep_start's power-down flags
// (rtc_sleep_init with deep_slp: the digital part, Wi-Fi, RTC peripherals, VDDSDIO, XTAL and the
// 8 MHz oscillator off, the RTC memories and the RTC regulator kept; rtc_sleep_low_init with the
// deep sleep wait times). The wake-up is a reset: the ROM boots the image again, reset_cause()
// says deep_sleep_reset, wakeup_cause() why, and objects marked RTOS_RTC_NOINIT (RTC fast memory,
// not initialised by the start-up) kept their values. No wake stub: STORE6 (the ROM's stub entry)
// is cleared, so the ROM boots normally.
// Registers and values: sleep_config.hpp.
#pragma once

#include <cstdint>

#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/sleep_config.hpp"
#include "rtos/port/xtensa/core.hpp"

/// Objects in the RTC fast memory (esp32s3.ld .rtc_noinit, 0x600FE000, 8 KB): kept across deep
/// sleep, any value after power-on - check a magic word before trusting them.
#define RTOS_RTC_NOINIT [[gnu::section(".rtc_noinit")]]

namespace rtos::port::esp32s3::sleep {

namespace detail {
inline void write(std::uintptr_t a, std::uint32_t v) noexcept { *reinterpret_cast<volatile std::uint32_t*>(a) = v; }
inline std::uint32_t read(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
inline void set(std::uintptr_t a, std::uint32_t bits) noexcept { write(a, read(a) | bits); }
inline void clear(std::uintptr_t a, std::uint32_t bits) noexcept { write(a, read(a) & ~bits); }
inline void field(std::uintptr_t a, std::uint32_t mask, std::uint32_t v) noexcept { write(a, (read(a) & ~mask) | (v & mask)); }
}  // namespace detail

/// The RTC timer (48 bits, RTC_SLOW ticks since power-on).
[[nodiscard]] inline std::uint64_t rtc_time() noexcept {
    detail::set(reg::time_update, reg::time_update_bit);
    const std::uint64_t lo = detail::read(reg::time0);
    return lo | static_cast<std::uint64_t>(detail::read(reg::time1) & 0xFFFF) << 32;
}

/// Why the PRO CPU was reset last (RESET_CAUSE_PROCPU: deep_sleep_reset after a deep sleep).
[[nodiscard]] inline std::uint32_t reset_cause() noexcept { return detail::read(reg::reset_state) & reg::reset_cause_procpu_mask; }
/// What ended the last sleep (SLP_WAKEUP_CAUSE: rtc_timer_trig_en for the timer).
[[nodiscard]] inline std::uint32_t wakeup_cause() noexcept { return detail::read(reg::wakeup_cause) & 0x1FFFF; }

struct Result {
    bool rejected;            ///< the sleep was refused (SLP_REJECT): a wake-up source was active
    std::uint32_t cause;      ///< SLP_WAKEUP_CAUSE (rtc_timer_trig_en, gpio_trig_en, uart*_trig_en)
    std::uint32_t reject_cause = 0;  ///< SLP_REJECT_CAUSE when rejected
};

/// Light sleep wake-up sources besides the RTC timer (a template argument: what wakes the chip is
/// fixed at compile time). GPIO: level only (ESP-IDF gpio_wakeup_enable: GPIO_PINn_INT_TYPE 4/5,
/// GPIO_PINn_WAKEUP_ENABLE, RTC_GPIO_TRIG_EN); the pads' input must be enabled (pad configuration).
/// UART: the RX line's rising edges (esp_sleep_enable_uart_wakeup, uart_ll_set_wakeup_edge_thrd:
/// UART_ACTIVE_THRESHOLD = edges - 3); the characters that wake the chip are lost; the UART's clock
/// must run in sleep (the rto5s UART driver clocks it from XTAL, which stays on). A source that is
/// already active rejects the sleep (ESP-IDF's light sleep: reject = wake-up sources).
struct WakeSources {
    std::uint64_t gpio_high = 0;  ///< bit n: GPIOn high wakes
    std::uint64_t gpio_low = 0;   ///< bit n: GPIOn low wakes
    bool uart0 = false, uart1 = false;
    std::uint16_t uart_edges = 3;  ///< 3..1026

    [[nodiscard]] constexpr std::uint32_t triggers() const noexcept {
        return ((gpio_high | gpio_low) != 0 ? gpio_trig_en : 0u) | (uart0 ? uart0_trig_en : 0u) |
               (uart1 ? uart1_trig_en : 0u);
    }
};

/// The pads' and UARTs' part of `W` (once, before the first sleep with it).
template <WakeSources W>
void configure_wake() noexcept {
    static_assert((W.gpio_high & W.gpio_low) == 0, "a pad wakes on one level");
    static_assert(((W.gpio_high | W.gpio_low) >> 49) == 0, "GPIO0..48");
    static_assert(W.uart_edges >= 3 && W.uart_edges <= 1026, "UART_ACTIVE_THRESHOLD + 3");
    for (unsigned n = 0; n < 49; ++n) {
        const bool high = ((W.gpio_high >> n) & 1) != 0, low = ((W.gpio_low >> n) & 1) != 0;
        if (high || low) {
            detail::field(gpio_pin0 + 4 * n, gpio_int_type_mask | gpio_wakeup_enable,
                          (high ? gpio_int_high_level : gpio_int_low_level) << gpio_int_type_shift |
                              gpio_wakeup_enable);
        }
    }
    if constexpr (W.uart0) {
        detail::field(uart0_sleep_conf, uart_active_threshold_mask, W.uart_edges - 3u);
    }
    if constexpr (W.uart1) {
        detail::field(uart1_sleep_conf, uart_active_threshold_mask, W.uart_edges - 3u);
    }
}

/// Undoes configure_wake<W>(): the pads' interrupt type and wake-up enable back to 0.
template <WakeSources W>
void clear_wake() noexcept {
    for (unsigned n = 0; n < 49; ++n) {
        if ((((W.gpio_high | W.gpio_low) >> n) & 1) != 0) {
            detail::field(gpio_pin0 + 4 * n, gpio_int_type_mask | gpio_wakeup_enable, 0);
        }
    }
}

namespace detail {
/// Steps 1-5, all of it in IRAM: from the switch to the crystal until the PLL runs again nothing
/// may come from flash (its clock is the PLL's).
template <clock::ClockTree T, WakeSources W>
[[gnu::section(".iram1.sleep"), gnu::noinline, gnu::flatten]] Result enter_light(std::uint32_t ticks) noexcept {
    using namespace reg;
    std::uint32_t ps;
    __asm volatile("rsil %0, 15" : "=r"(ps)::"memory");
    const std::uint64_t alarm = rtc_time() + ticks;
    // 1. CPU to the crystal
    clock::detail::cpu_to_xtal(0);
    ets_update_cpu_frequency(clock::xtal_mhz);

    // 2. rtc_sleep_init with nothing powered down
    clear(dig_pwc, wifi_pd_en | cpu_top_pd_en | dg_peri_pd_en);
    clear(pwc, pd_en);
    clock::detail::write(dig_reg_ext_rtc_dreg_sleep, static_cast<std::uint8_t>(dbias_1v10));
    clock::detail::write(dig_reg_ext_dig_dreg_sleep, static_cast<std::uint8_t>(dbias_1v10));
    field(bias_conf, bias_conf_sleep_mask, 0);  // attenuation 0, bias and current monitor on (0)
    field(regulator_drv_ctrl, dg_vdd_drv_b_slp_mask, dg_vdd_drv_b_slp_default << dg_vdd_drv_b_slp_shift);
    clear(dig_pwc, dg_wrap_pd_en);
    set(dig_pwc, lslp_mem_force_pu);
    set(pwc, fastmem_force_lpu | slowmem_force_lpu);
    set(rtc, regulator_force_pu);
    set(clk_conf, ck8m_force_pu);
    clear(sdio_conf, sdio_force | sdio_pd_en);
    set(slp_reject_conf, light_slp_reject_en | deep_slp_reject_en);
    field(timer2, touch_start_wait_mask, touch_start_wait_in_sleep << touch_start_wait_shift);
    set(options0, xtl_force_pu);
    set(clk_conf, xtal_global_force_nogating);

    // 3. rtc_sleep_low_init (light sleep), the alarm
    field(timer1, pll_buf_wait_mask | xtl_buf_wait_mask | ck8m_wait_mask,
          pll_buf_wait_slp_cycles << pll_buf_wait_shift |
              us_to_slow_ticks(xtl_buf_wait_slp_us, rc_slow_hz) << xtl_buf_wait_shift |
              ck8m_wait_slp_cycles << ck8m_wait_shift);
    write(slp_timer0, static_cast<std::uint32_t>(alarm));
    write(slp_timer1, static_cast<std::uint32_t>(alarm >> 32) & 0xFFFF);
    write(int_clr, main_timer_int);
    set(slp_timer1, main_timer_alarm_en);

    // 4. rtc_sleep_start / rtc_sleep_finish
    field(wakeup_state, wakeup_ena_mask, (rtc_timer_trig_en | W.triggers()) << wakeup_ena_shift);
    field(slp_reject_conf, sleep_reject_ena_mask, W.triggers() << sleep_reject_ena_shift);
    write(int_clr, slp_reject_int | slp_wakeup_int);
    set(state0, slp_reject_cause_clr);
    set(state0, sleep_en);
    while ((read(int_raw) & (slp_reject_int | slp_wakeup_int)) == 0) {
    }
    const bool rejected = (read(int_raw) & slp_reject_int) != 0;
    write(int_clr, slp_reject_int | slp_wakeup_int);
    field(timer2, touch_start_wait_mask, touch_start_wait_default << touch_start_wait_shift);
    const Result r{rejected, read(reg::wakeup_cause) & 0x1FFFF, rejected ? read(reject_cause) & 0x3FFFF : 0u};

    // 5. the clock tree again (the PLL was powered down while asleep)
    clock::configure<T>();
    __asm volatile("wsr %0, ps\n rsync" ::"r"(ps) : "memory");
    return r;
}
}  // namespace detail

namespace detail {
/// Deep sleep: steps 1-4 with the deep sleep configuration; returns only if the sleep was rejected
/// (then after step 5).
template <clock::ClockTree T>
[[gnu::section(".iram1.sleep"), gnu::noinline, gnu::flatten]] Result enter_deep(std::uint32_t ticks) noexcept {
    using namespace reg;
    std::uint32_t ps;
    __asm volatile("rsil %0, 15" : "=r"(ps)::"memory");
    const std::uint64_t alarm = rtc_time() + ticks;
    clock::detail::cpu_to_xtal(0);
    ets_update_cpu_frequency(clock::xtal_mhz);
    write(store6, 0);  // no wake stub

    // rtc_sleep_init: Wi-Fi and RTC peripherals powered down, CPU and digital peripherals with the
    // digital wrap (DG_WRAP_PD_EN)
    clear(dig_iso, wifi_force_noiso);
    clear(dig_pwc, wifi_force_pu | cpu_top_pd_en | dg_peri_pd_en);
    set(dig_pwc, wifi_pd_en);
    clear(pwc, pwc_force_noiso | pwc_force_iso | pwc_force_pu);
    set(pwc, pd_en);
    clock::detail::write(dig_reg_ext_rtc_dreg_sleep, static_cast<std::uint8_t>(dbias_1v10));
    clock::detail::write(dig_reg_ext_dig_dreg_sleep, 0);
    field(bias_conf, bias_conf_sleep_mask, bias_conf_deep);
    set(dig_pwc, dg_wrap_pd_en);
    clear(ana_conf, ckgen_i2c_pu | pll_i2c_pu | rfrx_pbus_pu | txrf_i2c_pu);
    clear(options0, bb_i2c_force_pu);
    set(dig_pwc, lslp_mem_force_pu);
    set(pwc, fastmem_force_lpu | slowmem_force_lpu);
    set(rtc, regulator_force_pu);
    clear(clk_conf, ck8m_force_pu);
    clear(sdio_conf, sdio_force);
    set(sdio_conf, sdio_pd_en);
    set(slp_reject_conf, light_slp_reject_en | deep_slp_reject_en);
    field(timer2, touch_start_wait_mask, touch_start_wait_in_sleep << touch_start_wait_shift);
    clear(options0, xtl_force_pu);
    clear(clk_conf, xtal_global_force_nogating);

    // rtc_sleep_low_init (deep sleep), the alarm
    field(timer1, pll_buf_wait_mask | xtl_buf_wait_mask | ck8m_wait_mask,
          pll_buf_wait_default << pll_buf_wait_shift | xtl_buf_wait_default << xtl_buf_wait_shift |
              ck8m_wait_default << ck8m_wait_shift);
    write(slp_timer0, static_cast<std::uint32_t>(alarm));
    write(slp_timer1, static_cast<std::uint32_t>(alarm >> 32) & 0xFFFF);
    write(int_clr, main_timer_int);
    set(slp_timer1, main_timer_alarm_en);

    // rtc_sleep_start: the wake-up is a reset; only a reject comes back here
    field(wakeup_state, wakeup_ena_mask, rtc_timer_trig_en << wakeup_ena_shift);
    field(slp_reject_conf, sleep_reject_ena_mask, 0);
    write(int_clr, slp_reject_int | slp_wakeup_int);
    set(state0, slp_reject_cause_clr);
    set(state0, sleep_en);
    while ((read(int_raw) & slp_reject_int) == 0) {
    }
    write(int_clr, slp_reject_int | slp_wakeup_int);
    clear(dig_pwc, dg_wrap_pd_en);
    const Result r{true, 0};
    clock::configure<T>();
    __asm volatile("wsr %0, ps\n rsync" ::"r"(ps) : "memory");
    return r;
}
}  // namespace detail

/// Deep sleep for `ticks` RTC_SLOW ticks; the wake-up is a reset (see the top). Flush the
/// console and stop the APP CPU's work first. Returns only if the chip refused the sleep.
template <clock::ClockTree T>
Result deep_sleep(std::uint32_t ticks) noexcept {
    return detail::enter_deep<T>(ticks);
}

/// Light sleep for `ticks` RTC_SLOW ticks (about 7.4 us each on RC_SLOW). Interrupts are off for
/// the whole call; the console should be flushed before (its clock changes). Returns how it ended.
/// With wake-up sources `W` (configure_wake<W>() first): ends at the alarm or when one fires.
template <clock::ClockTree T, WakeSources W = WakeSources{}>
Result light_sleep(std::uint32_t ticks) noexcept {
    return detail::enter_light<T, W>(ticks);
}

}  // namespace rtos::port::esp32s3::sleep
