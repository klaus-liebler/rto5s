// SPDX-License-Identifier: MIT
//
// rto5s configuration of net_tap (the product configuration: NDP hardened like ARP).
#pragma once

namespace rto5s_config::net {
inline constexpr std::size_t interfaces = 1;
inline constexpr bool ipv6 = true;
inline constexpr bool nd_trust_unsolicited = false;
}  // namespace rto5s_config::net
