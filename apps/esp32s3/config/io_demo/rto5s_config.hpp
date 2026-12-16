// SPDX-License-Identifier: MIT
//
// rto5s configuration of esp32s3_io (io_demo.cpp, rtos/app_config.hpp).
#pragma once

namespace rto5s_config::kernel {
inline constexpr std::size_t max_threads = 12;
}

namespace rto5s_config::net {
inline constexpr std::size_t tcp_listeners = 3;    // HTTPS and its redirect from HTTP, OPC UA
inline constexpr std::size_t tcp_connections = 5;
}  // namespace rto5s_config::net
