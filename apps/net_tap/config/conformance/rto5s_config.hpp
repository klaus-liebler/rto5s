// SPDX-License-Identifier: MIT
//
// rto5s configuration of net_tap_conformance (the conformance suites' configuration: RFC 4861 learning from every NS and unsolicited NA).
#pragma once

namespace rto5s_config::net {
inline constexpr std::size_t interfaces = 1;
inline constexpr bool ipv6 = true;
inline constexpr bool nd_trust_unsolicited = true;
}  // namespace rto5s_config::net
