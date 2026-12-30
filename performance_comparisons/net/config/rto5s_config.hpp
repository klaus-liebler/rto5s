// SPDX-License-Identifier: MIT
//
// rto5s configuration of the on-the-wire images (performance_comparisons, perfcmp_netbench_rto5s*):
// the defaults, the port's checks switchable.
#pragma once

#ifdef PERFCMP_NO_PORT_GUARDS  // RTOS_PERFCMP_NO_PORT_GUARDS: FreeRTOS runs without a stack check, too
namespace rto5s_config::port {
inline constexpr bool stack_guard = false;
inline constexpr bool fault_record = false;
}  // namespace rto5s_config::port
#endif
