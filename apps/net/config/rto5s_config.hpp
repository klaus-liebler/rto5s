// SPDX-License-Identifier: MIT
//
// rto5s configuration of fcu_net and fcu_net_wsecho (rtos/app_config.hpp, docs/configuration.md):
// only the values that differ from the defaults.
#pragma once

namespace rto5s_config::kernel {
inline constexpr std::size_t max_threads = 4;
inline constexpr std::size_t notify_slots = 2;
}  // namespace rto5s_config::kernel

namespace rto5s_config::net {
inline constexpr std::size_t udp_sockets = 7;  // DHCP, mDNS, SNTP, 2 DNS queries, BACnet, DHCPv6
// Browsers open several connections per page (spare sockets, keep-alive, the
// WebSocket); closing ones linger in TIME_WAIT. Plus Modbus and OPC UA clients.
// On the FCU (hwtest load test with OPC UA Basic256Sha256 before it, 13.12.2026) 12 were
// too few: the stack gave the slots of half-open connections to newer SYNs and reset 3
// of the 5 downloads; with 16 the peak was 15 (tcp: peak in the 10 s report).
inline constexpr std::size_t tcp_connections = 20;
inline constexpr std::size_t tcp_listeners = 5;  // HTTPS and its redirect from HTTP, Modbus TCP, OPC UA, SSH
// At most 2 downloads (bulk connections) send at a time, holding at most 2 x 5
// transmit buffers: with the RX ring (8) and the receive reserve (8) that leaves
// 10 of the 36 buffers for the replies of interactive connections, however many
// downloads run.
inline constexpr std::size_t tcp_bulk_connections = 2;
inline constexpr bool ipv6 = true;
}  // namespace rto5s_config::net
