// SPDX-License-Identifier: MIT
//
// rto5s configuration of the lean kernel benchmarks (performance_comparisons, RTOS_PERFCMP_LEAN):
// those of config/rto5s_config.hpp without per-thread run statistics, the feature set of the
// FreeRTOS configuration they are compared with.
#pragma once

namespace rto5s_config::kernel {
inline constexpr std::size_t max_threads = 10;
inline constexpr std::size_t notify_slots = 1;
inline constexpr bool run_statistics = false;
}  // namespace rto5s_config::kernel

#ifdef PERFCMP_NO_PORT_GUARDS  // RTOS_PERFCMP_NO_PORT_GUARDS: FreeRTOS runs without a stack check, too
namespace rto5s_config::port {
inline constexpr bool stack_guard = false;
inline constexpr bool fault_record = false;
}  // namespace rto5s_config::port
#endif
