// SPDX-License-Identifier: MIT
//
// Compile-time kernel configuration. `rtos::Kernel<Port>` uses DefaultConfig, whose values come
// from the application's rto5s_config.hpp (namespace rto5s_config::kernel, rtos/app_config.hpp);
// a program with several kernels or a test may still pass its own config type to
// `rtos::Kernel<Port, Config>`. The `KernelConfig` concept rejects invalid values at compile
// time, so no configuration error can survive to run time.
#pragma once

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>

#include "rtos/app_config.hpp"

namespace rtos {

using Tick = std::uint32_t;

/// Timeout value: block until the event arrives.
inline constexpr Tick wait_forever = 0xFFFF'FFFFu;
/// Timeout value: poll, never block.
inline constexpr Tick no_wait = 0;

/// The application's kernel configuration (rto5s_config::kernel, defaults in rtos/app_config.hpp).
struct DefaultConfig {
    static constexpr std::size_t max_threads = config::kernel::max_threads;
    static constexpr std::size_t priority_levels = config::kernel::priority_levels;
    static constexpr std::size_t notify_slots = config::kernel::notify_slots;
    static constexpr std::size_t timer_wheel_slots = config::kernel::timer_wheel_slots;
    static constexpr std::size_t idle_stack_bytes = config::kernel::idle_stack_bytes;
    static constexpr Tick initial_tick = config::kernel::initial_tick;
    static constexpr bool run_statistics = config::kernel::run_statistics;
};

/// C::run_statistics if the config has one, else the application's (default true): per-thread run_count and run_cycles,
/// updated on every context switch (a task monitor reads them). false saves that work.
template <class C>
constexpr bool run_statistics_of() noexcept {
    if constexpr (requires { C::run_statistics; }) {
        return C::run_statistics;
    } else {
        return config::kernel::run_statistics;
    }
}

/// C::initial_tick if the config has one, else the application's (default 0).
template <class C>
constexpr Tick initial_tick_of() noexcept {
    if constexpr (requires { C::initial_tick; }) {
        return C::initial_tick;
    } else {
        return config::kernel::initial_tick;
    }
}

template <class C>
concept KernelConfig = requires {
    { C::max_threads } -> std::convertible_to<std::size_t>;
    { C::priority_levels } -> std::convertible_to<std::size_t>;
    { C::notify_slots } -> std::convertible_to<std::size_t>;
    { C::timer_wheel_slots } -> std::convertible_to<std::size_t>;
    { C::idle_stack_bytes } -> std::convertible_to<std::size_t>;
}
    // One 32-bit word holds the ready bitmap -> O(1) via a single CLZ/CTZ.
    && (C::priority_levels >= 2 && C::priority_levels <= 32)
    // Thread ids are uint8_t; id 0xFF is never handed out.
    && (C::max_threads >= 1 && C::max_threads + 1 < 0xFF)
    && (C::notify_slots >= 1 && C::notify_slots <= 32)
    && std::has_single_bit(C::timer_wheel_slots)
    && (C::idle_stack_bytes >= 256);

static_assert(KernelConfig<DefaultConfig>, "rto5s_config::kernel: a value is out of range (see KernelConfig)");

}  // namespace rtos
