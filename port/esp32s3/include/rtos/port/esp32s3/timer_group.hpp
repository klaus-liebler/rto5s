// SPDX-License-Identifier: MIT
//
// ESP32-S3 timer groups TIMG0/TIMG1: two 54-bit general-purpose timers each (GpTimer) and the main
// system watchdog (Watchdog, MWDT). The configuration is a template argument: the prescaler comes
// from the clock and the tick rate, the watchdog's hold time from the timeout, at compile time.
//
//   using Tick = GpTimer<TimgId::Timg0, 0, {.source_hz = clocks.apb_hz(), .tick_hz = 1'000'000}>;
//   Tick::init();
//   Tick::start();
//   Tick::set_alarm(Tick::now() + 500);        // interrupt in 500 us (route Tick::source)
//   using Wdt = Watchdog<TimgId::Timg1, {.apb_hz = clocks.apb_hz(), .timeout_ms = 2000}>;
//   Wdt::start(); ... Wdt::feed();
//
// GpTimer: counts up from the clock (APB or XTAL) divided by 2..65536; the alarm raises the
// timer's interrupt (level, source TGn_Tm) once (or, with auto-reload, restarts the count at the
// reload value). Reading the count latches it first (UPDATE, which the hardware clears when the
// value has crossed clock domains: timer_ll_trigger_soft_capture).
// Watchdog: stage 0 resets the system after the timeout unless fed (or raises the WDT interrupt:
// WatchdogAction::Interrupt); its clock is the APB divided by a prescaler (ESP-IDF's 40000: 500 us
// per tick at 80 MHz). Every write is behind the write protection (WDTWPROTECT, key 0x50D83AA1).
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/timer_group_reg.h, reg_base.h
// (DR_REG_TIMERGROUP0/1_BASE), interrupt_core0_reg.h (TG_T0_INT_MAP 0xC8 .. TG1_WDT_INT_MAP 0xDC:
// sources 50..55), system_reg.h (PERIP_CLK_EN0: TIMERGROUP_CLK_EN bit 13, TIMERGROUP1_CLK_EN bit
// 15, the same bits in PERIP_RST_EN0); sequences: esp_hal_timg/esp32s3/include/hal/timer_ll.h,
// esp_hal_wdt/esp32s3/include/hal/mwdt_ll.h and esp_hal_wdt/wdt_hal_iram.c (wdt_hal_init,
// wdt_hal_config_stage).
#pragma once

#include <cstdint>

namespace rtos::port::esp32s3 {

enum class TimgId : std::uint8_t { Timg0, Timg1 };

struct TimgHw {
    std::uintptr_t base;
    std::uint32_t gate_bit;  ///< SYSTEM_PERIP_CLK_EN0 / RST_EN0
    std::uint8_t source_t0, source_t1, source_wdt;
};

[[nodiscard]] constexpr TimgHw timg_hw(TimgId id) noexcept {
    return id == TimgId::Timg0 ? TimgHw{0x6001'F000, 1u << 13, 50, 51, 52} : TimgHw{0x6002'0000, 1u << 15, 53, 54, 55};
}

namespace timg_detail {
inline constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
// per timer (T1 at +0x24)
inline constexpr std::uintptr_t config = 0x00, lo = 0x04, hi = 0x08, update = 0x0C, alarm_lo = 0x10,
                                alarm_hi = 0x14, load_lo = 0x18, load_hi = 0x1C, load = 0x20, timer_stride = 0x24;
// group
inline constexpr std::uintptr_t wdtconfig0 = 0x48, wdtconfig1 = 0x4C, wdtconfig2 = 0x50, wdtfeed = 0x60,
                                wdtwprotect = 0x64, int_ena = 0x70, int_raw = 0x74, int_st = 0x78, int_clr = 0x7C,
                                regclk = 0xFC;
// TnCONFIG
inline constexpr std::uint32_t use_xtal = 1u << 9, alarm_en = 1u << 10, divcnt_rst = 1u << 12,
                               autoreload = 1u << 29, increase = 1u << 30, enable = 1u << 31;
inline constexpr unsigned divider_shift = 13;
// WDTCONFIG0
inline constexpr std::uint32_t wdt_en = 1u << 31, wdt_appcpu_reset_en = 1u << 12, wdt_procpu_reset_en = 1u << 13;
inline constexpr unsigned wdt_stg0_shift = 29, wdt_sys_reset_length_shift = 15, wdt_cpu_reset_length_shift = 18;
inline constexpr std::uint32_t reset_length_3200ns = 7;
inline constexpr unsigned wdt_prescale_shift = 16;
inline constexpr std::uint32_t wkey = 0x50D8'3AA1;
inline constexpr std::uint32_t int_wdt = 1u << 2;

inline volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }

inline void clock_on(const TimgHw& hw) noexcept {
    if ((reg(perip_clk_en0) & hw.gate_bit) == 0) {
        reg(perip_clk_en0) = reg(perip_clk_en0) | hw.gate_bit;
        reg(perip_rst_en0) = reg(perip_rst_en0) & ~hw.gate_bit;
    }
}
}  // namespace timg_detail

struct GpTimerConfig {
    std::uint32_t source_hz;   ///< APB (clocks.apb_hz()) or, with xtal, the crystal (40 MHz)
    std::uint32_t tick_hz;     ///< counting rate: source_hz / tick_hz must be 2..65536
    bool xtal = false;         ///< TnUSE_XTAL
};

/// The prescaler for a GpTimerConfig (0: none fits).
[[nodiscard]] constexpr std::uint32_t gptimer_divider(const GpTimerConfig& c) noexcept {
    if (c.tick_hz == 0 || c.source_hz % c.tick_hz != 0) {
        return 0;
    }
    const std::uint32_t d = c.source_hz / c.tick_hz;
    return d >= 2 && d <= 65536 ? d : 0;
}

template <TimgId Id, unsigned Index, GpTimerConfig Config>
class GpTimer {
    static_assert(Index < 2, "two timers per group");
    static constexpr TimgHw hw = timg_hw(Id);
    static constexpr std::uint32_t divider = gptimer_divider(Config);
    static_assert(divider != 0, "tick rate: the source clock divided by an integer 2..65536");
    static constexpr std::uintptr_t t = hw.base + Index * timg_detail::timer_stride;
    static constexpr std::uint32_t int_bit = 1u << Index;

public:
    static constexpr unsigned source = Index == 0 ? hw.source_t0 : hw.source_t1;
    static constexpr std::uint32_t tick_hz = Config.tick_hz;

    /// Stopped, count 0, prescaler and clock set, alarm and interrupt off.
    static void init() noexcept {
        using namespace timg_detail;
        clock_on(hw);
        r(t + config) = 0;
        r(t + config) = (Config.xtal ? use_xtal : 0u) | increase | (divider == 65536 ? 0u : divider) << divider_shift;
        r(t + config) = r(t + config) | divcnt_rst;
        reload_to(0);
        g(int_ena) = g(int_ena) & ~int_bit;
        g(int_clr) = int_bit;
    }
    static void start() noexcept { r(t + timg_detail::config) = r(t + timg_detail::config) | timg_detail::enable; }
    static void stop() noexcept { r(t + timg_detail::config) = r(t + timg_detail::config) & ~timg_detail::enable; }

    /// The count (54 bits).
    [[nodiscard]] static std::uint64_t now() noexcept {
        using namespace timg_detail;
        r(t + update) = 1u << 31;
        while ((r(t + update) & (1u << 31)) != 0) {
        }
        return std::uint64_t{r(t + hi)} << 32 | r(t + lo);
    }

    /// Sets the count (via the reload value).
    static void reload_to(std::uint64_t value) noexcept {
        using namespace timg_detail;
        r(t + load_hi) = static_cast<std::uint32_t>(value >> 32);
        r(t + load_lo) = static_cast<std::uint32_t>(value);
        r(t + load) = 1;
    }

    /// Interrupt when the count reaches `at`; with `auto_reload` the count then restarts at the
    /// reload value (0 after init: a period of `at` ticks). The alarm stays armed for the next
    /// period only with auto-reload (the hardware clears ALARM_EN at the alarm otherwise).
    static void set_alarm(std::uint64_t at, bool auto_reload = false, bool interrupt = true) noexcept {
        using namespace timg_detail;
        r(t + alarm_hi) = static_cast<std::uint32_t>(at >> 32);
        r(t + alarm_lo) = static_cast<std::uint32_t>(at);
        r(t + config) = (r(t + config) & ~autoreload) | (auto_reload ? autoreload : 0u) | alarm_en;
        g(int_clr) = int_bit;
        g(int_ena) = interrupt ? g(int_ena) | int_bit : g(int_ena) & ~int_bit;
    }
    /// The alarm happened (raw, interrupt enabled or not).
    [[nodiscard]] static bool alarmed() noexcept { return (g(timg_detail::int_raw) & int_bit) != 0; }
    /// From the interrupt handler: acknowledge; with auto-reload re-arm (ALARM_EN).
    static void acknowledge() noexcept {
        using namespace timg_detail;
        g(int_clr) = int_bit;
        if ((r(t + config) & autoreload) != 0) {
            r(t + config) = r(t + config) | alarm_en;
        }
    }

private:
    static volatile std::uint32_t& r(std::uintptr_t a) noexcept { return timg_detail::reg(a); }
    static volatile std::uint32_t& g(std::uintptr_t offset) noexcept { return timg_detail::reg(hw.base + offset); }
};

enum class WatchdogAction : std::uint32_t { Interrupt = 1, ResetCpu = 2, ResetSystem = 3 };

struct WatchdogConfig {
    std::uint32_t apb_hz;                ///< clocks.apb_hz()
    std::uint32_t timeout_ms;
    WatchdogAction action = WatchdogAction::ResetSystem;
    std::uint32_t prescaler = 40'000;    ///< MWDT_LL_DEFAULT_CLK_PRESCALER: 500 us per tick at 80 MHz
};

/// Watchdog ticks for a timeout (0: does not fit).
[[nodiscard]] constexpr std::uint32_t watchdog_ticks(const WatchdogConfig& c) noexcept {
    if (c.prescaler < 1 || c.prescaler > 0xFFFF) {
        return 0;
    }
    const std::uint64_t ticks = (std::uint64_t{c.timeout_ms} * c.apb_hz + std::uint64_t{c.prescaler} * 1000 - 1) /
                                (std::uint64_t{c.prescaler} * 1000);
    return ticks >= 1 && ticks <= 0xFFFF'FFFFu ? static_cast<std::uint32_t>(ticks) : 0;
}

template <TimgId Id, WatchdogConfig Config>
class Watchdog {
    static constexpr TimgHw hw = timg_hw(Id);
    static constexpr std::uint32_t ticks = watchdog_ticks(Config);
    static_assert(ticks != 0, "watchdog timeout: 1 .. 2^32 prescaled APB ticks, prescaler 1..65535");

public:
    static constexpr unsigned source = hw.source_wdt;

    /// Starts stage 0 with the timeout (wdt_hal_init + wdt_hal_config_stage + wdt_hal_enable).
    static void start() noexcept {
        using namespace timg_detail;
        clock_on(hw);
        unlocked([] {
            g(wdtconfig0) = 0;  // off, all stages off, no flash-boot mode
            g(wdtconfig1) = Config.prescaler << wdt_prescale_shift;
            g(wdtconfig2) = ticks;  // stage 0 hold
            g(int_clr) = int_wdt;
            g(int_ena) = Config.action == WatchdogAction::Interrupt ? g(int_ena) | int_wdt : g(int_ena) & ~int_wdt;
            g(wdtfeed) = 1;
            g(wdtconfig0) = wdt_en | static_cast<std::uint32_t>(Config.action) << wdt_stg0_shift |
                            reset_length_3200ns << wdt_sys_reset_length_shift |
                            reset_length_3200ns << wdt_cpu_reset_length_shift | wdt_appcpu_reset_en | wdt_procpu_reset_en;
        });
    }
    static void feed() noexcept {
        unlocked([] { g(timg_detail::wdtfeed) = 1; });
    }
    static void stop() noexcept {
        unlocked([] { g(timg_detail::wdtconfig0) = 0; });
    }
    /// Stage 0 timed out (WDT interrupt raw); clear with acknowledge().
    [[nodiscard]] static bool expired() noexcept { return (g(timg_detail::int_raw) & timg_detail::int_wdt) != 0; }
    static void acknowledge() noexcept {
        unlocked([] { g(timg_detail::int_clr) = timg_detail::int_wdt; });
    }

private:
    template <class F>
    static void unlocked(F f) noexcept {
        g(timg_detail::wdtwprotect) = timg_detail::wkey;
        f();
        g(timg_detail::wdtwprotect) = 0;
    }
    static volatile std::uint32_t& g(std::uintptr_t offset) noexcept { return timg_detail::reg(hw.base + offset); }
};

}  // namespace rtos::port::esp32s3
