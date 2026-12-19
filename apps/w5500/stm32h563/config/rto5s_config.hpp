// SPDX-License-Identifier: MIT
//
// Configuration of fcu_w5500 (apps/w5500, rtos/app_config.hpp): rto5s's values that differ from the
// defaults, and the demo's own - where the W5500 is connected.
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
struct PinName {
    char port;
    unsigned char number;
};
// SPI1 on the pins of the NUCLEO-H563ZI's Arduino header that apps/display_demo uses too; PA6, PE9
// and PE11 are this demo's choice
inline constexpr PinName sck{'A', 5}, mosi{'B', 5}, miso{'A', 6}, chip_select{'D', 14};
inline constexpr PinName reset{'E', 11}, interrupt{'E', 9};
inline constexpr std::uint32_t spi_max_hz = 33'000'000;  // 100 MHz / 4 = 25 MHz
}  // namespace w5500_demo
