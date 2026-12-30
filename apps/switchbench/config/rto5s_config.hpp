// SPDX-License-Identifier: MIT
//
// rto5s configuration of switchbench: the settings of kbench; only the stack guard differs between
// its images.
#pragma once

namespace rto5s_config::kernel {
inline constexpr std::size_t max_threads = 10;
inline constexpr std::size_t notify_slots = 1;
}  // namespace rto5s_config::kernel

namespace rto5s_config::port {
inline constexpr bool stack_guard = SWITCHBENCH_STACK_GUARD != 0;
inline constexpr bool fault_record = true;
}  // namespace rto5s_config::port
