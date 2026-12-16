// SPDX-License-Identifier: MIT
//
// ESP32-S3 RTC watchdog (RWDT) in RTC_CNTL: it runs on RTC_SLOW and survives what the timer
// groups' watchdogs do not (a hung APB, a CPU stuck with its clocks off); its last stage can reset
// the whole chip including the RTC domain. Stage 0 with one action here, as `Watchdog` in
// timer_group.hpp:
//
//   using Rwdt = RtcWatchdog<{.timeout_ms = 2000}>;     // system reset after 2 s without feed
//   Rwdt::start(); ... Rwdt::feed();
//
// The timeout counts RTC_SLOW cycles: the internal RC_SLOW oscillator (ESP-IDF's
// SOC_CLK_RC_SLOW_FREQ_APPROX 136 kHz, uncalibrated: give the timeout margin; measured on the
// board: see docs/esp32s3.md). Stage 0's hold register holds half the cycles (rwdt_ll_config_stage
// writes timeout >> 1: the hardware counts it twice).
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/rtc_cntl_reg.h (WDTCONFIG0 0x98:
// EN 31, STG0 [30:28], CPU/SYS_RESET_LENGTH [18:16]/[15:13], FLASHBOOT_MOD_EN 12, PROCPU/APPCPU
// RESET_EN 11/10, PAUSE_IN_SLP 9; WDTCONFIG1 0x9C; WDTFEED 0xAC bit 31; WDTWPROTECT 0xB0;
// INT_ENA 0x40 / INT_RAW 0x44 / INT_CLR 0x4C bit 3 WDT); sequences: esp_hal_wdt/wdt_hal_iram.c
// (wdt_hal_init/enable/feed/disable for WDT_RWDT), esp32s3/include/hal/rwdt_ll.h (key 0x50D83AA1,
// stage actions).
#pragma once

#include <cstdint>

namespace rtos::port::esp32s3 {

enum class RtcWatchdogAction : std::uint32_t { Interrupt = 1, ResetCpu = 2, ResetSystem = 3, ResetRtc = 4 };

struct RtcWatchdogConfig {
    std::uint32_t timeout_ms;
    RtcWatchdogAction action = RtcWatchdogAction::ResetSystem;
    std::uint32_t slow_hz = 136'000;    ///< RTC_SLOW (RC_SLOW nominal)
};

namespace rwdt {
/// RTC_SLOW cycles for a timeout, rounded up (0: does not fit 32 bits).
[[nodiscard]] constexpr std::uint32_t cycles(const RtcWatchdogConfig& c) noexcept {
    const std::uint64_t n = (std::uint64_t{c.timeout_ms} * c.slow_hz + 999) / 1000;
    return n >= 2 && n <= 0xFFFF'FFFFu ? static_cast<std::uint32_t>(n) : 0;
}
/// WDTCONFIG0 for stage 0 with an action: reset lengths 3.2 us, both CPUs reset, paused in sleep.
[[nodiscard]] constexpr std::uint32_t config0(RtcWatchdogAction a) noexcept {
    return 1u << 31 | static_cast<std::uint32_t>(a) << 28 | 7u << 16 | 7u << 13 | 1u << 11 | 1u << 10 | 1u << 9;
}

namespace detail {
inline constexpr std::uintptr_t rtc = 0x6000'8000;
inline constexpr std::uintptr_t int_ena = rtc + 0x40, int_raw = rtc + 0x44, int_clr = rtc + 0x4C,
                                config0 = rtc + 0x98, config1 = rtc + 0x9C, wdtfeed = rtc + 0xAC, wprotect = rtc + 0xB0;
inline constexpr std::uint32_t int_wdt = 1u << 3, feed_bit = 1u << 31, key = 0x50D8'3AA1;
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
template <class F>
void unlocked(F f) noexcept {
    at(wprotect) = key;
    f();
    at(wprotect) = 0;
}
}  // namespace detail
}  // namespace rwdt

template <RtcWatchdogConfig Config>
class RtcWatchdog {
    static constexpr std::uint32_t ticks = rwdt::cycles(Config);
    static_assert(ticks != 0, "RTC watchdog timeout: 2 .. 2^32 RTC_SLOW cycles");

public:
    /// Stage 0 with the timeout and action, the others off (wdt_hal_init + config_stage + enable).
    static void start() noexcept {
        using namespace rwdt::detail;
        unlocked([] {
            at(config0) = 0;
            at(config1) = ticks >> 1;
            at(int_clr) = int_wdt;
            at(int_ena) = Config.action == RtcWatchdogAction::Interrupt ? at(int_ena) | int_wdt : at(int_ena) & ~int_wdt;
            at(wdtfeed) = feed_bit;
            at(config0) = rwdt::config0(Config.action);
        });
    }
    static void feed() noexcept {
        rwdt::detail::unlocked([] { rwdt::detail::at(rwdt::detail::wdtfeed) = rwdt::detail::feed_bit; });
    }
    static void stop() noexcept {
        rwdt::detail::unlocked([] { rwdt::detail::at(rwdt::detail::config0) = 0; });
    }
    /// Stage 0 timed out (WDT interrupt raw); clear with acknowledge().
    [[nodiscard]] static bool expired() noexcept { return (rwdt::detail::at(rwdt::detail::int_raw) & rwdt::detail::int_wdt) != 0; }
    static void acknowledge() noexcept {
        rwdt::detail::unlocked([] { rwdt::detail::at(rwdt::detail::int_clr) = rwdt::detail::int_wdt; });
    }
};

}  // namespace rtos::port::esp32s3
