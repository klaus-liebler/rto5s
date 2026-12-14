// SPDX-License-Identifier: MIT
//
// Tickless idle on the ESP32-S3: when the kernel has nothing to run until a timeout at least
// `min_ms` away, the idle thread light-sleeps until shortly before it (sleep.hpp: CPU clock gated,
// PLL off, XTAL kept), or until a wake-up source of `W` (GPIO level, UART RX) fires.
//
//   using Idle = s3::IdleSleep<decltype(kernel), clocks, 1000, s3::sleep::WakeSources{...}>;
//   Idle::install(kernel);        // after XtensaPort::configure(cpu_hz, tick_hz), before start
//
// The tick (CCOMPARE0, CPU cycles) stops with the CPU clock. The systimer (16 MHz from XTAL) keeps
// counting in this sleep, so the hook measures the time asleep with it, reports the ticks that
// passed to the kernel (Kernel::announce_ticks) and puts the next tick where it belongs: the kernel
// clock keeps the systimer's pace. The alarm is in RC_SLOW ticks, whose rate (about 136 kHz) the
// hook measures against the systimer at install().
//
// What does not survive a light sleep: everything clocked from the PLL stops - USB (Serial-JTAG
// and OTG drop off the bus), the PLL-clocked peripherals, Wi-Fi. A firmware that needs them does
// not install the hook (or only while it does not). Interrupts other than the wake-up sources wait
// until the alarm. Core 0 only (the APP CPU keeps its own idle).
#pragma once

#include <cstdint>

#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/esp32s3/sleep.hpp"
#include "rtos/port/xtensa/core.hpp"
#include "rtos/port/xtensa/port.hpp"

namespace rtos::port::esp32s3 {

struct IdleSleepStats {
    std::uint32_t sleeps = 0;     ///< light sleeps entered
    std::uint32_t rejected = 0;   ///< refused at once (a wake-up source was active)
    std::uint32_t early = 0;      ///< ended by a GPIO or UART wake-up
    std::uint64_t slept_us = 0;   ///< time in the sleep calls (systimer)
};

template <class Kernel, clock::ClockTree T, std::uint32_t TickHz, sleep::WakeSources W = sleep::WakeSources{},
          std::uint32_t MinMs = 3>
class IdleSleep {
    static_assert(TickHz >= 100 && TickHz <= 10'000);
    static constexpr std::uint32_t tick_us = 1'000'000 / TickHz;
    static constexpr std::uint32_t min_ticks = (MinMs * 1000 + tick_us - 1) / tick_us;
    /// Entry and exit cost (board: 2080 RTC ticks for 2000 requested, about 0.6 ms): the alarm is
    /// set this much earlier, so the CPU is awake when the timeout falls due.
    static constexpr std::uint32_t margin_us = 1000;
    static constexpr std::uint32_t max_ticks = 60 * TickHz;  ///< one sleep: at most a minute
    static constexpr std::uint32_t sys_per_us = systimer::hz / 1'000'000;

public:
    /// Measures RC_SLOW, sets the wake-up sources up and makes the hook the kernel's idle step.
    static void install(Kernel& kernel) noexcept {
        sleep::configure_wake<W>();
        // RC_SLOW against the systimer over about 10 ms
        const std::uint64_t r0 = sleep::rtc_time();
        const std::uint32_t s0 = systimer::now32();
        while (systimer::now32() - s0 < 10 * 1000 * sys_per_us) {
        }
        const std::uint64_t r1 = sleep::rtc_time();
        const std::uint32_t s1 = systimer::now32();
        rtc_hz_ = static_cast<std::uint32_t>((r1 - r0) * systimer::hz / (s1 - s0));
        kernel.set_idle_hook(&hook, &kernel);
    }

    [[nodiscard]] static const IdleSleepStats& stats() noexcept { return stats_; }
    [[nodiscard]] static std::uint32_t rtc_slow_hz() noexcept { return rtc_hz_; }

private:
    static void hook(void* context) noexcept {
        auto& kernel = *static_cast<Kernel*>(context);
        using Port = typename Kernel::PortType;
        const auto state = Port::lock();
        const auto ticks = kernel.idle_may_sleep() ? kernel.ticks_until_timeout(max_ticks) : 0;
        if (ticks < min_ticks) {
            Port::unlock(state);
            Port::idle_wait();
            return;
        }
        // until the timeout's tick: the pending one, then ticks - 1 periods
        const std::uint32_t period = rtos_xtensa_tick_period[0];
        // cycles to the next tick (0: it is pending already, masked by the lock)
        const auto to_tick = static_cast<std::int32_t>(xtensa::read_ccompare0() - xtensa::read_ccount());
        const std::uint32_t due = to_tick > 0 ? static_cast<std::uint32_t>(to_tick) : 0u;
        const std::uint32_t s0 = systimer::now32();
        const std::uint64_t until_us =
            static_cast<std::uint64_t>(due) / T.cpu_mhz + static_cast<std::uint64_t>(ticks - 1) * tick_us;
        const std::uint64_t sleep_us = until_us > margin_us ? until_us - margin_us : 0;
        const auto rtc_ticks = static_cast<std::uint32_t>(sleep_us * rtc_hz_ / 1'000'000);
        const sleep::Result r = sleep::light_sleep<T, W>(rtc_ticks);
        const std::uint32_t elapsed_us = (systimer::now32() - s0) / sys_per_us;

        // the ticks that fell due while the CPU clock was stopped, and the next one's place
        const std::uint64_t elapsed = static_cast<std::uint64_t>(elapsed_us) * T.cpu_mhz;
        std::uint32_t passed = 0, next = 0;
        if (elapsed < due) {
            next = static_cast<std::uint32_t>(due - elapsed);
        } else {
            const std::uint64_t after = elapsed - due;
            passed = 1 + static_cast<std::uint32_t>(after / period);
            next = period - static_cast<std::uint32_t>(after % period);
        }
        xtensa::write_ccompare0(xtensa::read_ccount() + next);  // also clears a tick that came while masked
        ++stats_.sleeps;
        stats_.rejected += r.rejected ? 1 : 0;
        stats_.early += !r.rejected && (r.cause & W.triggers()) != 0 ? 1 : 0;
        stats_.slept_us += elapsed_us;
        Port::unlock(state);
        if (passed != 0) {
            kernel.announce_ticks(passed);
        }
    }

    static inline std::uint32_t rtc_hz_ = sleep::rc_slow_hz;
    static inline IdleSleepStats stats_{};
};

}  // namespace rtos::port::esp32s3
