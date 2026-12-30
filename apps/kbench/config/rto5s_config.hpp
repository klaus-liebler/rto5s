// SPDX-License-Identifier: MIT
//
// rto5s configuration of the kernel benchmarks: kbench (fcu_kbench, perfcmp_rto5s_kbench) and the
// rto5s Thread-Metric images (performance_comparisons). The lean variant: config/lean.
#pragma once

namespace rto5s_config::kernel {
inline constexpr std::size_t max_threads = 10;
inline constexpr std::size_t notify_slots = 1;
}  // namespace rto5s_config::kernel

#ifdef PERFCMP_NO_PORT_GUARDS  // RTOS_PERFCMP_NO_PORT_GUARDS: FreeRTOS runs without a stack check, too
namespace rto5s_config::port {
inline constexpr bool stack_guard = false;
inline constexpr bool fault_record = false;
}  // namespace rto5s_config::port
#endif
