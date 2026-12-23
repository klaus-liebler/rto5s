// SPDX-License-Identifier: MIT
//
// The configuration of the app_config test (override_test.cpp): what an application writes into its
// rto5s_config.hpp. Only some values are set; the others keep their defaults (rtos/app_config.hpp).
#pragma once

namespace rto5s_config::kernel {
inline constexpr std::size_t max_threads = 6;
inline constexpr bool run_statistics = false;
}  // namespace rto5s_config::kernel

namespace rto5s_config::port {
inline constexpr unsigned kernel_interrupt_priority = 3;
inline constexpr bool stack_guard = false;
}

namespace rto5s_config::net {
inline constexpr auto address_check = rtos::net::AddressCheck::none;
inline constexpr int tcp_connections = 9;  // another type than the default's: converted
inline constexpr bool tcp_keepalive = true;
inline constexpr std::uint32_t tcp_keepalive_idle_ms = 60'000;
inline constexpr bool ipv6 = true;
inline constexpr std::uint8_t ipv6_dad_transmits = 0;
}  // namespace rto5s_config::net

namespace rto5s_config::wifi {
inline constexpr auto power_save = rtos::wifi::PowerSave::max_modem;
inline constexpr std::uint8_t listen_interval = 5;
}  // namespace rto5s_config::wifi

namespace rto5s_config::spi {
inline constexpr std::size_t dma_min_bytes = 32;
}  // namespace rto5s_config::spi

namespace rto5s_config::w5500 {
inline constexpr std::size_t tx_frames = 4;
inline constexpr auto filter = rtos::devices::W5500Filter::own;
}  // namespace rto5s_config::w5500

namespace rto5s_config::onewire {
inline constexpr std::uint32_t uart_slot_baud = 100'000;
inline constexpr int reset_low_us = 600;
}  // namespace rto5s_config::onewire
