// SPDX-License-Identifier: MIT
//
// rto5s configuration of esp32s3_wifi_web and esp32s3_weather (wifi_web.cpp, rtos/app_config.hpp).
#pragma once

namespace rto5s_config::kernel {
inline constexpr std::size_t max_threads = 12;
}

namespace rto5s_config::net {
inline constexpr std::size_t interfaces = 1;
inline constexpr std::size_t tcp_connections = 5;  // four HTTPS sessions and the redirect from HTTP
}  // namespace rto5s_config::net
