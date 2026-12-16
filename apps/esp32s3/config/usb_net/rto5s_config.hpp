// SPDX-License-Identifier: MIT
//
// rto5s configuration of esp32s3_usb_net (usb_net.cpp, rtos/app_config.hpp).
#pragma once

namespace rto5s_config::kernel {
inline constexpr std::size_t max_threads = 2;
inline constexpr std::size_t notify_slots = 1;
}  // namespace rto5s_config::kernel

namespace rto5s_config::net {
inline constexpr std::size_t interfaces = 1;
inline constexpr std::size_t tcp_listeners = 3;  // HTTPS and its redirect from HTTP, SSH
}  // namespace rto5s_config::net
