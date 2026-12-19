// SPDX-License-Identifier: MIT
//
// Configuration of esp32s3_w5500 (apps/w5500, rtos/app_config.hpp): rto5s's values that differ from
// the defaults, and the demo's own - where the W5500 is connected.
#pragma once

namespace rto5s_config::kernel {
inline constexpr std::size_t max_threads = 1;
inline constexpr std::size_t notify_slots = 1;
}  // namespace rto5s_config::kernel

namespace rto5s_config::net {
inline constexpr std::size_t interfaces = 1;
inline constexpr std::size_t udp_sockets = 1;  // DHCP
inline constexpr std::size_t tcp_listeners = 1;
inline constexpr std::size_t tcp_connections = 6;  // 3 HTTP sessions, closing ones linger in TIME_WAIT
}  // namespace rto5s_config::net

namespace w5500_demo {
// GPIO numbers, as on the sensact HS Nano3 board
inline constexpr unsigned char sck = 12, mosi = 11, miso = 13, chip_select = 10, interrupt = 14, reset = 21;
inline constexpr std::uint32_t spi_max_hz = 33'000'000;  // 80 MHz / 3 = 26.7 MHz
}  // namespace w5500_demo
