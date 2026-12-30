// SPDX-License-Identifier: MIT
//
// rtos::net::Ipv6 - the IPv6 part of the dual-stack Stack (stack.hpp, Cfg::ipv6): the IPv6
// header and its extension headers (RFC 8200), ICMPv6 (RFC 4443), Neighbor Discovery
// (RFC 4861), stateless address autoconfiguration with Duplicate Address Detection
// (RFC 4862), stable interface identifiers (RFC 7217) and the MLDv2 listener (RFC 3810,
// with MLDv1 compatibility). Plan and state: docs/ipv6.md.
//
// Like the rest of the stack: one thread, no allocation, fixed tables (sizes in Cfg), zero
// copy (an echo reply reuses the request's buffer).
//
// Per interface:
//   * Addresses (Cfg::ipv6_addresses): the link-local one (fe80::/64 + a stable opaque
//     interface identifier, RFC 7217, made at link-up), autoconfigured ones from the routers'
//     prefixes (SLAAC, RFC 4862 5.5.3, the same kind of identifier) and static ones
//     (add_address). Every address is tentative until DAD has passed; a duplicate is dropped
//     (the link-local one is made again with the next DAD counter, RFC 7217 5).
//   * Router discovery (RFC 4861 6.3): Router Solicitations after link-up, Router
//     Advertisements set the default routers, on-link prefixes, hop limit, reachable and
//     retransmission time, link MTU and the DNS servers (RDNSS, RFC 8106).
//   * Neighbor cache (Cfg::neighbor_entries) with the states of RFC 4861 7.3.2 and one
//     packet parked per INCOMPLETE entry (like the ARP cache).
//   * On-link prefixes (Cfg::ipv6_prefixes) and default routers (Cfg::ipv6_routers).
//   * Multicast groups (Cfg::ipv6_groups): the solicited-node groups of the addresses and
//     the joined ones (mDNS); MLD reports them, so MLD-snooping switches forward NS to us.
//
// Neighbor cache and spoofing: by default (Cfg::nd_trust_unsolicited = false) the cache
// learns a link-layer address only from a solicited Neighbor Advertisement (S flag) to a
// solicitation of ours (entry INCOMPLETE, DELAY or PROBE), the same policy as the ARP
// cache. RFC 4861 7.2.3/7.2.5 also creates STALE entries from every NS and lets unsolicited
// NAs with the O flag override the cache - any station on the link can redirect our traffic.
// Answers to an NS go straight to the solicitor's link-layer address without a cache entry.
// Cfg::nd_trust_unsolicited = true restores the RFC behaviour (conformance tests).
//
// Lifetimes count in seconds of the layer's own clock (the stack's milliseconds summed up),
// so they may exceed the 24 days a millisecond deadline can express.
//
// Fragments (RFC 8200 4.5): datagrams up to one packet buffer (1482 bytes of fragmentable part)
// are reassembled in Cfg::ipv6_reassembly slots, overlapping fragments discard the datagram
// (RFC 5722). Packets larger than the path MTU (RFC 8201, from Packet Too Big, in the
// destination cache, Cfg::ipv6_destinations) are sent in fragments - TCP segments built for the
// old MSS too; new segments use the smaller MSS. The destination cache also keeps the next hops
// of Redirects (RFC 4861 8).
//
// Not implemented: IPv6 forwarding, Optimistic DAD, temporary addresses (RFC 8981).
#pragma once

#include <algorithm>
#include <array>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "rtos/time.hpp"
#include "rtos/net/address.hpp"
#include "rtos/net/bytes.hpp"
#include "rtos/net/checksum.hpp"
#include "rtos/net/interface.hpp"
#include "rtos/net/packet.hpp"

namespace rtos::net {

inline constexpr std::uint16_t ethertype_ipv6 = 0x86DD;
inline constexpr std::size_t ipv6_header_size = 40;
/// The minimum link MTU of IPv6 (RFC 8200 5): ICMPv6 errors never exceed it.
inline constexpr std::size_t ipv6_min_mtu = 1280;

namespace ip6 {
// Next header values (IANA protocol numbers).
inline constexpr std::uint8_t hop_by_hop = 0, tcp = 6, udp = 17, routing = 43, fragment = 44, icmp = 58,
                              no_next = 59, destination_options = 60;
// ICMPv6 types (RFC 4443, 4861, 2710, 3810).
inline constexpr std::uint8_t destination_unreachable = 1, packet_too_big = 2, time_exceeded = 3,
                              parameter_problem = 4, echo_request = 128, echo_reply = 129, mld_query = 130,
                              mld_report_v1 = 131, mld_done = 132, router_solicitation = 133,
                              router_advertisement = 134, neighbor_solicitation = 135, neighbor_advertisement = 136,
                              redirect = 137, mld_report_v2 = 143;
// Neighbor Discovery options (RFC 4861 4.6, RFC 8106).
inline constexpr std::uint8_t opt_source_lladdr = 1, opt_target_lladdr = 2, opt_prefix_information = 3, opt_mtu = 5,
                              opt_rdnss = 25;
// Router Advertisement flags (byte 5) and Prefix Information flags.
inline constexpr std::uint8_t ra_managed = 0x80, ra_other = 0x40, prefix_on_link = 0x80, prefix_autonomous = 0x40;
// Neighbor Advertisement flags (byte 4).
inline constexpr std::uint8_t na_router = 0x80, na_solicited = 0x40, na_override = 0x20;
/// ff02::16, the MLDv2 routers (RFC 3810 5.2.14).
inline constexpr Ipv6Address all_mldv2_routers = Ipv6Address::from(0xff02, 0, 0, 0, 0, 0, 0, 0x16);

/// Events of an address (NetEventHandler::ipv6_address).
enum class AddressEvent : std::uint8_t {
    Added,      ///< DAD passed, the address is in use
    Removed,    ///< link down, lifetime over or removed by the application
    Duplicate,  ///< DAD found another station with the address
};

/// SipHash-2-4 (Aumasson, Bernstein 2012): the pseudorandom function F() of RFC 7217 5.
[[nodiscard]] constexpr std::uint64_t siphash24(const std::array<std::uint8_t, 16>& key,
                                                std::span<const std::uint8_t> data) noexcept {
    const auto le64 = [](const std::uint8_t* p) noexcept {
        std::uint64_t v = 0;
        for (int i = 7; i >= 0; --i) {
            v = v << 8 | p[i];
        }
        return v;
    };
    const auto rotl = [](std::uint64_t x, int b) noexcept { return x << b | x >> (64 - b); };
    const std::uint64_t k0 = le64(key.data()), k1 = le64(key.data() + 8);
    std::uint64_t v0 = k0 ^ 0x736f6d6570736575ull, v1 = k1 ^ 0x646f72616e646f6dull, v2 = k0 ^ 0x6c7967656e657261ull,
                  v3 = k1 ^ 0x7465646279746573ull;
    const auto round = [&]() noexcept {
        v0 += v1, v1 = rotl(v1, 13), v1 ^= v0, v0 = rotl(v0, 32);
        v2 += v3, v3 = rotl(v3, 16), v3 ^= v2;
        v0 += v3, v3 = rotl(v3, 21), v3 ^= v0;
        v2 += v1, v1 = rotl(v1, 17), v1 ^= v2, v2 = rotl(v2, 32);
    };
    const std::size_t n = data.size();
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        const std::uint64_t m = le64(data.data() + i);
        v3 ^= m;
        round();
        round();
        v0 ^= m;
    }
    std::uint64_t last = static_cast<std::uint64_t>(n & 0xFF) << 56;
    for (std::size_t j = 0; i + j < n; ++j) {
        last |= static_cast<std::uint64_t>(data[i + j]) << (8 * j);
    }
    v3 ^= last;
    round();
    round();
    v0 ^= last;
    v2 ^= 0xFF;
    round();
    round();
    round();
    round();
    return v0 ^ v1 ^ v2 ^ v3;
}

/// RFC 7217 5: the interface identifier for `prefix` (its first 64 bits) on the interface
/// `net_iface` (here: InterfaceId and MAC) after `dad_counter` collisions. Never one of the
/// reserved identifiers of RFC 5453 (0 and the subnet-router anycast range).
[[nodiscard]] constexpr std::uint64_t stable_iid(const std::array<std::uint8_t, 16>& secret, const Ipv6Address& prefix,
                                                 InterfaceId interface, const MacAddress& mac,
                                                 std::uint8_t dad_counter) noexcept {
    std::array<std::uint8_t, 16> in{};
    for (std::size_t i = 0; i < 8; ++i) {
        in[i] = prefix.octets[i];
    }
    in[8] = interface;
    for (std::size_t i = 0; i < 6; ++i) {
        in[9 + i] = std::to_integer<std::uint8_t>(mac.octets[i]);
    }
    in[15] = dad_counter;
    for (std::uint8_t salt = 0;; ++salt) {
        in[8] ^= salt;  // only after a reserved value (2^-56)
        const std::uint64_t iid = siphash24(secret, in);
        if (iid != 0 && (iid >> 8) != 0xFDFF'FFFF'FFFF'FFull) {
            return iid;
        }
    }
}

}  // namespace ip6

/// The IPv6 layer of `Owner` (Stack): the stack hands it the frames of type 0x86DD and the
/// IPv6 traffic of TCP and UDP; it uses the stack's buffers, drivers and transport layers
/// (it is the stack's friend).
template <class Owner, class Cfg>
class Ipv6 {
public:
    static constexpr std::size_t max_addresses = Cfg::ipv6_addresses;
    static constexpr std::uint32_t retrans_timer_ms = 1000;      ///< RFC 4861 10 RETRANS_TIMER (default)
    static constexpr std::uint32_t reachable_time_ms = 30'000;   ///< REACHABLE_TIME (default base)
    static constexpr std::uint8_t max_rtr_solicitations = 3;
    static constexpr std::uint32_t rtr_solicitation_interval_ms = 4000;
    static constexpr std::uint32_t two_hours_s = 7200;           ///< RFC 4862 5.5.3 e)
    static constexpr std::uint32_t forever = 0xFFFF'FFFFu;       ///< an infinite lifetime
    static constexpr std::size_t max_dns_servers = 2;
    static constexpr std::uint32_t delay_first_probe_ms = 5000;  ///< DELAY_FIRST_PROBE_TIME
    static constexpr std::uint8_t max_multicast_solicit = 3, max_unicast_solicit = 3;
    /// RFC 4862 5.1 DupAddrDetectTransmits (Cfg::ipv6_dad_transmits); 0: an address is usable at once.
    static constexpr std::uint8_t dup_addr_detect_transmits = Cfg::ipv6_dad_transmits;
    static constexpr std::uint32_t max_dad_delay_ms = 1000;       ///< MAX_RTR_SOLICITATION_DELAY (RFC 4862 5.4.2)
    static constexpr std::uint8_t idgen_retries = 3;              ///< RFC 7217 7
    static constexpr std::uint8_t mld_robustness = 2;              ///< RFC 3810 9.1
    static constexpr std::uint32_t mld_unsolicited_interval_ms = 1000;  ///< 9.11
    static constexpr std::uint32_t mld_v1_querier_timeout_ms = 260'000;  ///< 9.12 with the defaults
    /// ICMPv6 error rate limit (RFC 4443 2.4 f): a token bucket.
    static constexpr std::uint32_t icmp_error_burst = 10, icmp_error_interval_ms = 100;
    static constexpr std::uint8_t default_hop_limit = 64;

    enum class AddressState : std::uint8_t { Free, Tentative, Preferred, Deprecated };
    enum class NeighborState : std::uint8_t { Free, Incomplete, Reachable, Stale, Delay, Probe };

    struct AddressInfo {
        Ipv6Address address{};
        std::uint8_t prefix_length = 64;
        AddressState state = AddressState::Free;
        std::uint32_t valid_s = forever;      ///< remaining valid lifetime (s)
        std::uint32_t preferred_s = forever;  ///< remaining preferred lifetime (s)
    };

    /// What the routers of a link said (RFC 4861 6.3.4).
    struct LinkParameters {
        std::uint8_t hop_limit = default_hop_limit;
        std::uint32_t base_reachable_ms = reachable_time_ms;
        std::uint32_t retrans_ms = retrans_timer_ms;
        std::uint16_t mtu = 1500;
        bool managed = false;  ///< M: addresses from DHCPv6
        bool other = false;    ///< O: other configuration (DNS) from DHCPv6
    };

    struct Stats {
        std::uint32_t rx_dropped = 0;       ///< malformed, not for us, or unsupported (fragments)
        std::uint32_t icmp_errors_sent = 0;
        std::uint32_t icmp_errors_limited = 0;  ///< not sent: rate limit
        std::uint32_t nd_ignored = 0;       ///< NS/NA that would have changed the cache (hardened policy)
        std::uint32_t dad_failures = 0;
        std::uint32_t ra_received = 0;      ///< valid Router Advertisements
    };

    explicit Ipv6(Owner& owner) noexcept : owner_(owner) {}

    // ---- configuration -------------------------------------------------------------------

    /// Key of the stable interface identifiers (RFC 7217 5 secret_key): the board sets one
    /// from its unique ID, so the addresses survive a reboot but say nothing about the device.
    void set_secret(const std::array<std::uint8_t, 16>& secret) noexcept { secret_ = secret; }

    /// Add a static address; it is used once DAD has passed (ipv6_address Added). Its prefix
    /// is on-link. false: table full or address invalid.
    bool add_address(InterfaceId id, const Ipv6Address& address, std::uint8_t prefix_length) noexcept {
        if (address.is_unspecified() || address.is_multicast() || address.is_loopback() || prefix_length > 128) {
            return false;
        }
        if (find_address(id, address) != nullptr) {
            return true;
        }
        Address* a = free_address(id);
        if (a == nullptr) {
            return false;
        }
        a->address = address;
        a->prefix_length = prefix_length;
        a->origin = Origin::Static;
        if (!address.is_link_local()) {
            set_prefix(id, address, prefix_length, forever);
        }
        start_dad(id, *a, true);
        return true;
    }

    void remove_address(InterfaceId id, const Ipv6Address& address) noexcept {
        if (Address* a = find_address(id, address); a != nullptr) {
            drop_address(id, *a, ip6::AddressEvent::Removed);
        }
    }

    /// A static default router (a link-local address normally, RFC 4861 8).
    bool add_router(InterfaceId id, const Ipv6Address& router) noexcept { return set_router(id, router, forever); }

    /// Receive traffic for multicast `group` on interface `id` (and report it with MLD).
    bool join(InterfaceId id, const Ipv6Address& group) noexcept {
        contract_assert(group.is_multicast());
        return join_group(id, group, false);
    }

    void leave(InterfaceId id, const Ipv6Address& group) noexcept { leave_group(id, group, false); }

    [[nodiscard]] std::size_t addresses(InterfaceId id, std::span<AddressInfo> out) const noexcept {
        std::size_t n = 0;
        for (const auto& a : iface(id).addresses) {
            if (a.state != AddressState::Free && n < out.size()) {
                out[n++] = {a.address, a.prefix_length, a.state, remaining(a.valid_until), remaining(a.preferred_until)};
            }
        }
        return n;
    }
    /// The default routers in use (:: in unused slots).
    [[nodiscard]] std::size_t routers(InterfaceId id, std::span<Ipv6Address> out) const noexcept {
        std::size_t n = 0;
        for (const auto& r : iface(id).routers) {
            if (!r.address.is_unspecified() && n < out.size()) {
                out[n++] = r.address;
            }
        }
        return n;
    }
    /// DNS servers announced in Router Advertisements (RDNSS, RFC 8106), newest first.
    [[nodiscard]] std::size_t dns_servers(InterfaceId id, std::span<Ipv6Address> out) const noexcept {
        std::size_t n = 0;
        for (const auto& d : iface(id).dns) {
            if (!d.address.is_unspecified() && n < out.size()) {
                out[n++] = d.address;
            }
        }
        return n;
    }
    [[nodiscard]] const LinkParameters& link(InterfaceId id) const noexcept { return iface(id).link; }
    /// Current ReachableTime (RFC 4861 6.3.2: BaseReachableTime x a random factor 0.5 to 1.5).
    [[nodiscard]] std::uint32_t reachable_ms(InterfaceId id) const noexcept { return iface(id).reachable_ms; }
    /// The link-local address once DAD has passed (:: before).
    [[nodiscard]] Ipv6Address link_local(InterfaceId id) const noexcept {
        for (const auto& a : iface(id).addresses) {
            if (usable(a) && a.address.is_link_local()) {
                return a.address;
            }
        }
        return {};
    }
    [[nodiscard]] NeighborState neighbor_state(InterfaceId id, const Ipv6Address& ip) const noexcept {
        for (const auto& n : iface(id).neighbors) {
            if (n.state != NeighborState::Free && n.ip == ip) {
                return n.state;
            }
        }
        return NeighborState::Free;
    }
    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }

    // ---- routing (used by the stack) -----------------------------------------------------

    /// Interface for `destination`: link-local and on-link destinations on their interface,
    /// anything else on the first one with a default router (any_interface: no route).
    [[nodiscard]] InterfaceId route(const Ipv6Address& destination) const noexcept {
        const std::size_t count = owner_.interface_count();
        for (std::size_t n = 0; n < count; ++n) {
            const auto id = static_cast<InterfaceId>(n);
            if (!has_source(id)) {
                continue;
            }
            if (destination.is_link_local() || (destination.is_multicast() && destination.multicast_scope() <= 2) ||
                on_link(id, destination)) {
                return id;
            }
        }
        for (std::size_t n = 0; n < count; ++n) {
            const auto id = static_cast<InterfaceId>(n);
            if (has_source(id) && default_router(id) != nullptr) {
                return id;
            }
        }
        return any_interface;
    }

    /// Source address for `destination` on interface `id` (RFC 6724 5, reduced: the same
    /// scope, preferred before deprecated, then the longest common prefix). :: if none.
    [[nodiscard]] Ipv6Address source_for(InterfaceId id, const Ipv6Address& destination) const noexcept {
        const bool link_scope = destination.is_link_local() ||
                                (destination.is_multicast() && destination.multicast_scope() <= 2);
        const Address* best = nullptr;
        std::size_t best_rank = 0;
        for (const auto& a : iface(id).addresses) {
            if (!usable(a)) {
                continue;
            }
            if (a.address == destination) {
                return a.address;  // rule 1
            }
            const bool same_scope = a.address.is_link_local() == link_scope;
            std::size_t common = 0;
            while (common < 128 && a.address.same_prefix(destination, common + 1)) {
                ++common;
            }
            const std::size_t rank = (same_scope ? 1000u : 0u) + (a.state == AddressState::Preferred ? 500u : 0u) + common;
            if (best == nullptr || rank > best_rank) {
                best = &a;
                best_rank = rank;
            }
        }
        if (best == nullptr || (!link_scope && best->address.is_link_local())) {
            return {};  // a link-local source would not get an answer from beyond the link
        }
        return best->address;
    }

    /// The interface that owns `address` (any_interface: none).
    [[nodiscard]] InterfaceId owner_of(const Ipv6Address& address) const noexcept {
        for (std::size_t n = 0; n < owner_.interface_count(); ++n) {
            for (const auto& a : interfaces_[n].addresses) {
                if (usable(a) && a.address == address) {
                    return static_cast<InterfaceId>(n);
                }
            }
        }
        return any_interface;
    }

    // ---- called by the stack ---------------------------------------------------------------

    void link_changed(InterfaceId id, bool up) noexcept {
        Iface& i = iface(id);
        if (!up) {
            for (auto& a : i.addresses) {
                if (a.state == AddressState::Preferred || a.state == AddressState::Deprecated) {
                    notify(id, a.address, ip6::AddressEvent::Removed);
                }
                if (a.state != AddressState::Free) {
                    a.state = AddressState::Tentative;  // DAD again when the link comes back (RFC 4862 5.4)
                    a.dad_sent = 0;
                }
            }
            for (auto& n : i.neighbors) {
                n.parked.reset();
                n = Neighbor{};
            }
            // What the routers said may not hold on the link we come back to (another network):
            // only the static configuration stays.
            for (auto& router : i.routers) {
                if (router.until != forever) {
                    router = Router{};
                }
            }
            for (auto& p : i.prefixes) {
                if (p.until != forever) {
                    p = Prefix{};
                }
            }
            i.dns = {};
            i.rs_ms = 0;
            for (auto& d : destinations_) {
                if (d.interface == id) {
                    d = Destination{};
                }
            }
            return;
        }
        if (i.reachable_ms == 0) {
            i.reachable_ms = random_reachable(i.link.base_reachable_ms);
        }
        if (find_link_local(id) == nullptr) {
            make_link_local(id, 0);
        }
        i.rs_sent = 0;
        i.rs_ms = owner_.now_ms() + 1 + owner_.random32() % max_dad_delay_ms;  // 6.3.7: after a random delay
        for (auto& a : i.addresses) {
            if (a.state != AddressState::Free) {
                start_dad(id, a, false);
            }
        }
        for (auto& g : i.groups) {
            if (g.refs != 0) {
                schedule_unsolicited(g);
            }
        }
    }

    void service(InterfaceId id) noexcept {
        Iface& i = iface(id);
        const std::uint32_t now = owner_.now_ms();
        tick(now);
        service_reassembly(now);
        for (auto& d : destinations_) {
            if (d.pmtu != 0 && expired(d.pmtu_until)) {
                d.pmtu = 0;  // RFC 8201 5.3: probe the link MTU again
            }
        }
        if (!owner_.link_up(id)) {
            return;
        }
        expire(id);
        if (i.rs_ms != 0 && rtos::reached(now, i.rs_ms)) {
            // 6.3.7: from the link-local address once it is usable (with our link-layer address).
            if (const Ipv6Address src = link_local(id); !src.is_unspecified()) {
                send_rs(id, src);
                ++i.rs_sent;
            }
            i.rs_ms = i.rs_sent < max_rtr_solicitations ? now + (i.rs_sent == 0 ? 100 : rtr_solicitation_interval_ms) : 0;
        }
        for (auto& a : i.addresses) {
            if (a.state == AddressState::Tentative && a.dad_armed && rtos::reached(now, a.dad_ms)) {
                if (a.dad_sent < dup_addr_detect_transmits) {
                    send_ns(id, a.address, Ipv6Address::any(), a.address.solicited_node(), nullptr);
                    ++a.dad_sent;
                    a.dad_ms = now + i.link.retrans_ms;
                } else {
                    a.state = AddressState::Preferred;
                    a.dad_armed = false;
                    notify(id, a.address, ip6::AddressEvent::Added);
                    // MLD reports from the unspecified address may have been dropped by snooping
                    // switches: report the groups again with the link-local source.
                    if (a.address.is_link_local()) {
                        for (auto& g : i.groups) {
                            if (g.refs != 0) {
                                schedule_unsolicited(g);
                            }
                        }
                    }
                }
            }
        }
        for (auto& n : i.neighbors) {
            if (n.state == NeighborState::Free || !rtos::reached(now, n.timer_ms)) {
                continue;
            }
            switch (n.state) {
                case NeighborState::Incomplete:
                    if (n.probes < max_multicast_solicit) {
                        solicit(id, n, true);
                    } else {
                        n.parked.reset();
                        n = Neighbor{};
                    }
                    break;
                case NeighborState::Reachable:
                    n.state = NeighborState::Stale;
                    n.timer_ms = 0;
                    break;
                case NeighborState::Delay:
                    n.state = NeighborState::Probe;
                    n.probes = 0;
                    solicit(id, n, false);
                    break;
                case NeighborState::Probe:
                    if (n.probes < max_unicast_solicit) {
                        solicit(id, n, false);
                    } else {
                        n = Neighbor{};
                    }
                    break;
                default: break;
            }
        }
        if (i.mld_v1_until != 0 && rtos::reached(now, i.mld_v1_until)) {
            i.mld_v1_until = 0;
        }
        for (auto& g : i.groups) {
            if (g.refs != 0 && g.report_ms != 0 && rtos::reached(now, g.report_ms)) {
                send_report(id, g.group, true);
                g.report_ms = --g.reports_left != 0 ? now + 1 + owner_.random32() % mld_unsolicited_interval_ms : 0;
            }
        }
        if (i.general_report_ms != 0 && rtos::reached(now, i.general_report_ms)) {
            i.general_report_ms = 0;
            for (const auto& g : i.groups) {
                if (g.refs != 0) {
                    send_report(id, g.group, false);
                }
            }
        }
    }

    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        std::uint32_t best = 0;
        const auto take = [&best](std::uint32_t t) noexcept {
            if (t != 0 && (best == 0 || rtos::earlier(t, best))) {
                best = t;
            }
        };
        for (const auto& x : reassembly_) {
            if (x.data) {
                take(x.started_ms + reassembly_timeout_ms);
            }
        }
        for (std::size_t n = 0; n < owner_.interface_count(); ++n) {
            const Iface& i = interfaces_[n];
            for (const auto& a : i.addresses) {
                if (a.state == AddressState::Tentative && a.dad_armed) {
                    take(a.dad_ms);
                }
            }
            for (const auto& e : i.neighbors) {
                if (e.state != NeighborState::Free && e.state != NeighborState::Stale) {
                    take(e.timer_ms);
                }
            }
            for (const auto& g : i.groups) {
                if (g.refs != 0) {
                    take(g.report_ms);
                }
            }
            take(i.general_report_ms);
            take(i.mld_v1_until);
            take(i.rs_ms);
            if (const std::uint32_t s = next_expiry(i); s != forever) {
                // the second the earliest lifetime ends, in the stack's milliseconds
                const std::uint32_t ms_left = (s - seconds_) * 1000 - ms_into_second_;
                take(last_ms_ + (ms_left == 0 ? 1 : ms_left));
            }
        }
        return best;
    }

    /// A frame of type 0x86DD, the IPv6 header at data(); `from` is its Ethernet source.
    void input(InterfaceId id, PacketRef packet, const MacAddress& from, bool link_multicast) noexcept {
        // The thread may have slept for minutes: a lifetime in this frame starts now, not when the
        // stack ran last.
        tick(owner_.now_ms());
        PacketBuffer& b = *packet;
        if (b.size() < ipv6_header_size) {
            return drop();
        }
        const std::byte* h = b.data();
        const std::size_t payload = load_be16(h + 4);
        if ((std::to_integer<std::uint8_t>(h[0]) >> 4) != 6 || ipv6_header_size + payload > b.size()) {
            return drop();
        }
        b.truncate(ipv6_header_size + payload);  // strip Ethernet padding
        Received r{};
        r.interface = id;
        r.from = from;
        r.link_multicast = link_multicast;
        r.src = Ipv6Address::load(h + 8);
        r.dst = Ipv6Address::load(h + 24);
        r.hop_limit = std::to_integer<std::uint8_t>(h[7]);
        if (r.src.is_multicast() || !accepts(id, r.dst)) {
            return drop();
        }
        headers(std::move(packet), r, std::to_integer<std::uint8_t>(h[6]), 6, ipv6_header_size);
    }

    /// Prepend the IPv6 header (the transport header at data()) and send it through `id`
    /// (hop limit 0: the link's). Larger than the path MTU: sent in fragments (RFC 8200 4.5).
    bool send(InterfaceId id, PacketRef packet, const Ipv6Address& src, const Ipv6Address& dst,
              std::uint8_t next_header, std::uint8_t hop_limit = 0) noexcept {
        PacketBuffer& b = *packet;
        if (b.headroom() < ipv6_header_size + 14 || b.size() > 0xFFFF - ipv6_header_size) {
            ++owner_.stats_.tx_dropped;
            return false;
        }
        if (hop_limit == 0) {
            hop_limit = iface(id).link.hop_limit;
        }
        const Ipv6Address* next_hop = dst.is_multicast() ? &dst : next_hop_for(id, dst);
        if (next_hop == nullptr) {
            ++owner_.stats_.tx_dropped;
            return false;
        }
        if (const std::size_t mtu = path_mtu(id, dst); ipv6_header_size + b.size() > mtu) {
            return send_fragments(id, b, src, dst, next_header, hop_limit, mtu, *next_hop);
        }
        push_header(b, src, dst, next_header, hop_limit);
        return transmit(id, std::move(packet), *next_hop);
    }

    /// Transport output: from `src` through the interface that owns it, or routed with the
    /// selected source address if `src` is ::.
    bool send_from(PacketRef packet, const Ipv6Address& dst, std::uint8_t next_header, Ipv6Address src) noexcept {
        InterfaceId id = any_interface;
        if (!src.is_unspecified()) {
            id = owner_of(src);
        } else if (id = route(dst); id != any_interface) {
            src = source_for(id, dst);
        }
        if (id == any_interface || src.is_unspecified()) {
            ++owner_.stats_.tx_dropped;
            return false;
        }
        return send(id, std::move(packet), src, dst, next_header);
    }

    /// The path MTU towards `dst` (RFC 8201): the link MTU unless a Packet Too Big said less.
    [[nodiscard]] std::size_t path_mtu(InterfaceId id, const Ipv6Address& dst) const noexcept {
        std::size_t mtu = iface(id).link.mtu;
        if (const Destination* d = find_destination(dst); d != nullptr && d->pmtu != 0) {
            mtu = std::min<std::size_t>(mtu, d->pmtu);
        }
        return mtu;
    }

private:
    enum class Origin : std::uint8_t { LinkLocal, Static, Autoconfigured };

    struct Address {
        Ipv6Address address{};
        std::uint8_t prefix_length = 64;
        AddressState state = AddressState::Free;
        Origin origin = Origin::Static;
        std::uint8_t dad_sent = 0;
        std::uint8_t dad_counter = 0;  ///< RFC 7217: collisions of the link-local identifier
        bool dad_armed = false;
        std::uint32_t dad_ms = 0;
        std::uint32_t valid_until = forever;      ///< second of the layer clock (forever: infinite)
        std::uint32_t preferred_until = forever;
    };

    struct Neighbor {
        Ipv6Address ip{};
        MacAddress mac{};
        NeighborState state = NeighborState::Free;
        bool router = false;
        std::uint8_t probes = 0;
        std::uint32_t timer_ms = 0;
        std::uint32_t created_ms = 0;  ///< when the entry was made (eviction order)
        PacketRef parked;
    };

    struct Prefix {
        Ipv6Address prefix{};
        std::uint8_t length = 0;  ///< 0: free slot
        std::uint32_t until = forever;
    };

    struct Router {
        Ipv6Address address{};  ///< ::: free slot
        std::uint32_t until = forever;
    };

    struct DnsServer {
        Ipv6Address address{};
        std::uint32_t until = 0;
    };

    struct Group {
        Ipv6Address group{};
        std::uint8_t refs = 0;          ///< addresses (solicited-node) and joins
        std::uint8_t reports_left = 0;  ///< unsolicited reports still to send
        std::uint32_t report_ms = 0;    ///< next report (0: none)
    };

    struct Iface {
        std::array<Address, Cfg::ipv6_addresses> addresses{};
        std::array<Neighbor, Cfg::neighbor_entries> neighbors{};
        std::array<Prefix, Cfg::ipv6_prefixes> prefixes{};
        std::array<Router, Cfg::ipv6_routers> routers{};
        std::array<DnsServer, max_dns_servers> dns{};
        LinkParameters link{};
        std::uint32_t reachable_ms = 0;  ///< randomized from link.base_reachable_ms at link-up
        std::uint32_t rs_ms = 0;         ///< next Router Solicitation (0: none)
        std::uint8_t rs_sent = 0;
        std::array<Group, Cfg::ipv6_addresses + Cfg::multicast_groups> groups{};
        std::uint32_t general_report_ms = 0;  ///< answer to a general MLD query (0: none)
        std::uint32_t mld_v1_until = 0;       ///< MLDv1 querier present (RFC 3810 8.2.1; 0: no)
    };

    struct Received {
        InterfaceId interface;
        MacAddress from;
        bool link_multicast;
        Ipv6Address src, dst;
        std::uint8_t hop_limit;
    };

    Iface& iface(InterfaceId id) noexcept {
        contract_assert(id < Cfg::interfaces);
        return interfaces_[id];
    }
    const Iface& iface(InterfaceId id) const noexcept {
        contract_assert(id < Cfg::interfaces);
        return interfaces_[id];
    }

    void drop() noexcept { ++stats_.rx_dropped; }

    static bool usable(const Address& a) noexcept {
        return a.state == AddressState::Preferred || a.state == AddressState::Deprecated;
    }
    bool has_source(InterfaceId id) const noexcept {
        if (!owner_.link_up(id)) {
            return false;
        }
        for (const auto& a : iface(id).addresses) {
            if (usable(a)) {
                return true;
            }
        }
        return false;
    }

    Address* find_address(InterfaceId id, const Ipv6Address& address) noexcept {
        for (auto& a : iface(id).addresses) {
            if (a.state != AddressState::Free && a.address == address) {
                return &a;
            }
        }
        return nullptr;
    }
    Address* free_address(InterfaceId id) noexcept {
        for (auto& a : iface(id).addresses) {
            if (a.state == AddressState::Free) {
                return &a;
            }
        }
        return nullptr;
    }
    Address* find_link_local(InterfaceId id) noexcept {
        for (auto& a : iface(id).addresses) {
            if (a.state != AddressState::Free && a.origin == Origin::LinkLocal) {
                return &a;
            }
        }
        return nullptr;
    }

    void make_link_local(InterfaceId id, std::uint8_t dad_counter) noexcept {
        Address* a = free_address(id);
        if (a == nullptr) {
            return;
        }
        constexpr Ipv6Address prefix = Ipv6Address::from(0xfe80, 0, 0, 0, 0, 0, 0, 0);
        const std::uint64_t iid = ip6::stable_iid(secret(id), prefix, id, owner_.mac(id), dad_counter);
        Ipv6Address address = prefix;
        for (std::size_t i = 0; i < 8; ++i) {
            address.octets[8 + i] = static_cast<std::uint8_t>(iid >> (56 - 8 * i));
        }
        a->address = address;
        a->prefix_length = 64;
        a->origin = Origin::LinkLocal;
        a->dad_counter = dad_counter;
        start_dad(id, *a, true);
    }

    /// RFC 7217 secret: set_secret(), else the MAC (stable, but then the identifier can be
    /// computed from the MAC by anyone who knows this code).
    std::array<std::uint8_t, 16> secret(InterfaceId id) const noexcept {
        if (secret_ != std::array<std::uint8_t, 16>{}) {
            return secret_;
        }
        std::array<std::uint8_t, 16> s{};
        const MacAddress mac = owner_.mac(id);
        for (std::size_t i = 0; i < 6; ++i) {
            s[i] = std::to_integer<std::uint8_t>(mac.octets[i]);
        }
        return s;
    }

    /// Tentative, solicited-node group joined; the first NS after a random delay (RFC 4862 5.4.2).
    void start_dad(InterfaceId id, Address& a, bool new_address) noexcept {
        if (new_address) {
            join_group(id, a.address.solicited_node(), true);
        }
        a.state = AddressState::Tentative;
        a.dad_sent = 0;
        a.dad_armed = owner_.link_up(id);
        a.dad_ms = owner_.now_ms() + (dup_addr_detect_transmits == 0 ? 0 : owner_.random32() % (max_dad_delay_ms + 1));
    }

    void drop_address(InterfaceId id, Address& a, ip6::AddressEvent event) noexcept {
        const bool was_usable = usable(a);
        const Ipv6Address address = a.address;
        leave_group(id, address.solicited_node(), true);
        a = Address{};
        if (was_usable || event == ip6::AddressEvent::Duplicate) {
            notify(id, address, event);
        }
    }

    /// DAD found `address` in use (RFC 4862 5.4.5): give it up; a link-local identifier of
    /// ours is made again with the next DAD counter (RFC 7217 5, at most IDGEN_RETRIES).
    void duplicate(InterfaceId id, Address& a) noexcept {
        ++stats_.dad_failures;
        const bool link_local = a.origin == Origin::LinkLocal;
        const std::uint8_t counter = a.dad_counter;
        drop_address(id, a, ip6::AddressEvent::Duplicate);
        if (link_local && counter < idgen_retries) {
            make_link_local(id, static_cast<std::uint8_t>(counter + 1));
        }
    }

    void notify(InterfaceId id, const Ipv6Address& address, ip6::AddressEvent event) noexcept {
        owner_.ipv6_event(id, address, event);
    }

    /// On-link prefix with a lifetime (0: remove, forever: static).
    void set_prefix(InterfaceId id, const Ipv6Address& address, std::uint8_t length, std::uint32_t lifetime_s) noexcept {
        for (auto& p : iface(id).prefixes) {
            if (p.length == length && p.prefix.same_prefix(address, length)) {
                if (p.until == forever && lifetime_s != forever) {
                    return;  // a static prefix stays
                }
                if (lifetime_s == 0) {
                    p = Prefix{};
                } else {
                    p.until = deadline(lifetime_s);
                }
                return;
            }
        }
        if (lifetime_s == 0) {
            return;
        }
        for (auto& p : iface(id).prefixes) {
            if (p.length == 0) {
                p.prefix = address;
                p.length = length;
                p.until = deadline(lifetime_s);
                return;
            }
        }
    }

    bool set_router(InterfaceId id, const Ipv6Address& address, std::uint32_t lifetime_s) noexcept {
        auto& routers = iface(id).routers;
        for (auto& r : routers) {
            if (r.address == address) {
                if (r.until == forever && lifetime_s != forever) {
                    return true;  // static
                }
                if (lifetime_s == 0) {
                    r = Router{};
                } else {
                    r.until = deadline(lifetime_s);
                }
                return true;
            }
        }
        if (lifetime_s == 0) {
            return true;
        }
        for (auto& r : routers) {
            if (r.address.is_unspecified()) {
                r.address = address;
                r.until = deadline(lifetime_s);
                return true;
            }
        }
        return false;  // the table is full: the router is ignored (6.3.4 allows it)
    }
    [[nodiscard]] bool on_link(InterfaceId id, const Ipv6Address& destination) const noexcept {
        for (const auto& p : iface(id).prefixes) {
            if (p.length != 0 && p.prefix.same_prefix(destination, p.length)) {
                return true;
            }
        }
        return false;
    }
    /// 6.3.6: a router that is (probably) reachable first, else any (round robin is not needed
    /// for the few routers a device sees).
    [[nodiscard]] const Ipv6Address* default_router(InterfaceId id) const noexcept {
        const Ipv6Address* any = nullptr;
        for (const auto& r : iface(id).routers) {
            if (r.address.is_unspecified()) {
                continue;
            }
            for (const auto& n : iface(id).neighbors) {
                if (n.state != NeighborState::Free && n.state != NeighborState::Incomplete && n.ip == r.address) {
                    return &r.address;
                }
            }
            if (any == nullptr) {
                any = &r.address;
            }
        }
        return any;
    }

    /// Our address (any state but free), a joined group, or all-nodes.
    [[nodiscard]] bool accepts(InterfaceId id, const Ipv6Address& dst) const noexcept {
        if (dst.is_multicast()) {
            if (dst == Ipv6Address::all_nodes()) {
                return true;
            }
            for (const auto& g : iface(id).groups) {
                if (g.refs != 0 && g.group == dst) {
                    return true;
                }
            }
            return false;
        }
        for (const auto& a : iface(id).addresses) {
            if (usable(a) && a.address == dst) {
                return true;
            }
        }
        return false;  // tentative addresses receive nothing (RFC 4862 5.4: DAD uses multicast)
    }

    // ---- extension headers and reassembly (RFC 8200 4) ----------------------------------------

    /// Extension headers from `offset` on: `next` names the header at `offset`, `next_at` is
    /// the offset of the field that named it (the pointer of a Parameter Problem, code 1).
    void headers(PacketRef packet, const Received& r, std::uint8_t next, std::size_t next_at,
                 std::size_t offset) noexcept {
        PacketBuffer& b = *packet;
        const std::byte* h = b.data();
        for (;;) {
            switch (next) {
                case ip6::hop_by_hop:
                case ip6::destination_options: {
                    if (next == ip6::hop_by_hop && offset != ipv6_header_size) {
                        return parameter_problem(std::move(packet), r, 1, next_at);  // 4.3: only first
                    }
                    if (offset + 8 > b.size()) {
                        return drop();
                    }
                    const std::size_t len = (std::to_integer<std::size_t>(h[offset + 1]) + 1) * 8;
                    if (offset + len > b.size()) {
                        return drop();
                    }
                    if (!options(packet, r, offset, len)) {
                        return;
                    }
                    next_at = offset;
                    next = std::to_integer<std::uint8_t>(h[offset]);
                    offset += len;
                    continue;
                }
                case ip6::routing: {
                    if (offset + 8 > b.size()) {
                        return drop();
                    }
                    const std::size_t len = (std::to_integer<std::size_t>(h[offset + 1]) + 1) * 8;
                    if (offset + len > b.size()) {
                        return drop();
                    }
                    if (h[offset + 3] != std::byte{0}) {
                        // Segments left: we know no routing type a host must process (type 0 is
                        // deprecated, RFC 5095): 4.4 Parameter Problem at the routing type.
                        return parameter_problem(std::move(packet), r, 0, offset + 2);
                    }
                    next_at = offset;
                    next = std::to_integer<std::uint8_t>(h[offset]);
                    offset += len;
                    continue;
                }
                case ip6::fragment: {
                    if (offset + 8 > b.size()) {
                        return drop();
                    }
                    if ((load_be16(h + offset + 2) & 0xFFF9) == 0) {
                        next_at = offset;  // atomic fragment (RFC 6946): a whole datagram
                        next = std::to_integer<std::uint8_t>(h[offset]);
                        offset += 8;
                        continue;
                    }
                    return reassemble(std::move(packet), r, offset);
                }
                case ip6::no_next: return;
                case ip6::icmp:
                case ip6::udp:
                case ip6::tcp: {
                    b.pull_front(offset);
                    if (next == ip6::icmp) {
                        icmp_input(std::move(packet), r);
                    } else if (next == ip6::udp) {
                        if (!owner_.udp_input(r.interface, packet, r.src, r.dst, true) && !r.dst.is_multicast()) {
                            b.push_front(offset);
                            send_error(packet, r, ip6::destination_unreachable, 4, 0);  // port unreachable
                        }
                    } else if (!r.dst.is_multicast() && !r.link_multicast) {
                        owner_.tcp_.input(std::move(packet), r.src, r.dst, r.interface);
                    }
                    return;
                }
                default: return parameter_problem(std::move(packet), r, 1, next_at);  // 4: unknown next header
            }
        }
    }

    /// The largest datagram we reassemble: its fragmentable part fills one packet buffer.
    static constexpr std::size_t max_reassembled = PacketBuffer::capacity - 14 - ipv6_header_size;
    static constexpr std::uint32_t reassembly_timeout_ms = 60'000;  ///< RFC 8200 4.5

    struct Reassembly {
        PacketRef data;   ///< the IPv6 header + the fragmentable part as it arrives; empty: free slot
        PacketRef first;  ///< the first fragment as received (quoted by Time Exceeded)
        Received r{};
        std::uint32_t id = 0;
        std::uint32_t started_ms = 0;
        std::uint16_t total = 0;  ///< length of the fragmentable part, once the last fragment came
        std::uint8_t next = 0;    ///< its first header (from the first fragment)
        std::uint16_t next_at = 0;  ///< where the first fragment names it (its Fragment header)
        std::array<std::uint8_t, (max_reassembled / 8 + 7) / 8> blocks{};  ///< 8-byte blocks received
    };

    /// RFC 8200 4.5 with RFC 5722 (overlapping fragments discard the datagram).
    void reassemble(PacketRef packet, const Received& r, std::size_t offset) noexcept {
        PacketBuffer& b = *packet;
        const std::byte* h = b.data();
        const std::uint16_t field = load_be16(h + offset + 2);
        const std::size_t frag_offset = field & 0xFFF8u, length = b.size() - offset - 8;
        const bool more = (field & 1) != 0;
        if (more && length % 8 != 0) {
            return parameter_problem(std::move(packet), r, 0, 4);  // the payload length
        }
        if (frag_offset + length > 0xFFFF) {
            return parameter_problem(std::move(packet), r, 0, offset + 2);  // the fragment offset
        }
        if (frag_offset + length > max_reassembled || length == 0) {
            return drop();
        }
        const std::uint32_t id = load_be32(h + offset + 4);
        Reassembly* slot = nullptr;
        for (auto& x : reassembly_) {
            if (x.data && x.id == id && x.r.src == r.src && x.r.dst == r.dst && x.r.interface == r.interface) {
                slot = &x;
            }
        }
        if (slot == nullptr) {
            // A free slot, else the oldest datagram gives way: a lone fragment (lost, or sent to
            // block us) would otherwise hold its slot for the whole 60 s and every datagram
            // after it would be lost (THC-IPv6 implementation6 found this with one slot).
            for (auto& x : reassembly_) {
                if (!x.data) {
                    slot = &x;
                    break;
                }
                if (slot == nullptr || rtos::earlier(x.started_ms, slot->started_ms)) {
                    slot = &x;
                }
            }
            if (slot->data) {
                free_reassembly(*slot);
            }
            PacketRef p = owner_.allocate_tx(14);
            if (!p) {
                return drop();
            }
            p->set_view(14, PacketBuffer::capacity - 14);
            *slot = Reassembly{};
            slot->data = std::move(p);
            slot->r = r;
            slot->id = id;
            slot->started_ms = owner_.now_ms();
        }
        Reassembly& x = *slot;
        const std::size_t first_block = frag_offset / 8, end_block = (frag_offset + length + 7) / 8;
        const auto has = [&x](std::size_t k) noexcept { return (x.blocks[k / 8] >> (k % 8) & 1) != 0; };
        bool overlap = false;
        for (std::size_t k = first_block; k < end_block; ++k) {
            overlap |= has(k);
        }
        const bool bad_end = (!more && x.total != 0 && x.total != frag_offset + length) ||
                             (x.total != 0 && frag_offset + length > x.total);
        if (overlap || bad_end) {
            free_reassembly(x);
            return drop();
        }
        if (!more) {
            for (std::size_t k = end_block; k < x.blocks.size() * 8; ++k) {
                if (has(k)) {
                    free_reassembly(x);
                    return drop();  // data behind the end
                }
            }
            x.total = static_cast<std::uint16_t>(frag_offset + length);
        }
        std::memcpy(x.data->data() + ipv6_header_size + frag_offset, h + offset + 8, length);
        for (std::size_t k = first_block; k < end_block; ++k) {
            x.blocks[k / 8] = static_cast<std::uint8_t>(x.blocks[k / 8] | 1u << (k % 8));
        }
        if (frag_offset == 0) {
            x.next = std::to_integer<std::uint8_t>(h[offset]);
            x.next_at = static_cast<std::uint16_t>(offset);
            x.r.hop_limit = r.hop_limit;
            x.first = std::move(packet);
        }
        if (x.total == 0 || !x.first) {
            return;
        }
        for (std::size_t k = 0; k < (x.total + 7u) / 8; ++k) {
            if (!has(k)) {
                return;
            }
        }
        if (x.next == ip6::hop_by_hop) {
            // 4.3: a Hop-by-Hop header only right after the IPv6 header - here it followed the
            // Fragment header, though after reassembly it would sit at offset 40.
            PacketRef first = std::move(x.first);
            const Received first_r = x.r;
            const std::size_t at = x.next_at;
            free_reassembly(x);
            return parameter_problem(std::move(first), first_r, 1, at);
        }
        // Complete: an IPv6 header in front of the fragmentable part, then on with its headers.
        PacketRef whole = std::move(x.data);
        const Received whole_r = x.r;
        const std::uint8_t next = x.next;
        const std::uint16_t total = x.total;
        free_reassembly(x);
        std::byte* w = whole->data();
        store_be32(w, 0x6000'0000u);
        store_be16(w + 4, total);
        w[6] = std::byte{next};
        w[7] = std::byte{whole_r.hop_limit};
        whole_r.src.store(w + 8);
        whole_r.dst.store(w + 24);
        whole->truncate(ipv6_header_size + total);
        headers(std::move(whole), whole_r, next, 6, ipv6_header_size);
    }

    void free_reassembly(Reassembly& x) noexcept {
        x.data.reset();
        x.first.reset();
        x = Reassembly{};
    }

    /// 4.5: a datagram not complete after 60 s is dropped; Time Exceeded (code 1) if its first
    /// fragment came.
    void service_reassembly(std::uint32_t now) noexcept {
        for (auto& x : reassembly_) {
            if (x.data && now - x.started_ms >= reassembly_timeout_ms) {
                if (x.first) {
                    PacketRef first = std::move(x.first);
                    send_error(first, x.r, ip6::time_exceeded, 1, 0);
                }
                free_reassembly(x);
            }
        }
    }

    /// Fragments of the datagram in `b` (the upper-layer data at data()): each in its own buffer
    /// with a fresh copy, at most `mtu` bytes, an unpredictable identification (RFC 7739).
    bool send_fragments(InterfaceId id, const PacketBuffer& b, const Ipv6Address& src, const Ipv6Address& dst,
                        std::uint8_t next_header, std::uint8_t hop_limit, std::size_t mtu,
                        const Ipv6Address& next_hop) noexcept {
        const std::size_t chunk = (mtu - ipv6_header_size - 8) & ~std::size_t{7};
        const std::uint32_t ident = owner_.random32();
        for (std::size_t at = 0; at < b.size(); at += chunk) {
            const std::size_t n = std::min(chunk, b.size() - at);
            PacketRef f = owner_.allocate_tx(14 + ipv6_header_size + 8);
            if (!f) {
                return false;
            }
            std::memcpy(f->append(n), b.data() + at, n);
            std::byte* fh = f->push_front(8);
            fh[0] = std::byte{next_header};
            fh[1] = std::byte{0};
            store_be16(fh + 2, static_cast<std::uint16_t>(at | (at + n < b.size() ? 1u : 0u)));
            store_be32(fh + 4, ident);
            push_header(*f, src, dst, ip6::fragment, hop_limit);
            if (!transmit(id, std::move(f), next_hop)) {
                return false;
            }
        }
        return true;
    }

    // ---- destination cache: Path MTU (RFC 8201), Redirect (RFC 4861 8) -------------------------

    static constexpr std::uint32_t pmtu_timeout_s = 600;  ///< RFC 8201 5.3: try a larger MTU again

    struct Destination {
        Ipv6Address address{};
        Ipv6Address redirect{};     ///< next hop a Redirect named (::: none)
        InterfaceId interface = any_interface;  ///< any_interface: free slot
        std::uint16_t pmtu = 0;     ///< 0: the link MTU
        std::uint32_t pmtu_until = 0;
        std::uint32_t used_ms = 0;
    };

    [[nodiscard]] const Destination* find_destination(const Ipv6Address& dst) const noexcept {
        for (const auto& d : destinations_) {
            if (d.interface != any_interface && d.address == dst) {
                return &d;
            }
        }
        return nullptr;
    }
    Destination& destination_slot(InterfaceId id, const Ipv6Address& dst) noexcept {
        Destination* victim = nullptr;
        for (auto& d : destinations_) {
            if (d.interface != any_interface && d.address == dst) {
                return d;
            }
            if (victim == nullptr || d.interface == any_interface ||
                (victim->interface != any_interface && rtos::earlier(d.used_ms, victim->used_ms))) {
                victim = &d;
            }
        }
        *victim = Destination{};
        victim->address = dst;
        victim->interface = id;
        victim->used_ms = owner_.now_ms();
        return *victim;
    }

    /// The neighbor a packet to `dst` goes to: a redirect's target, `dst` itself on-link, else
    /// a default router (nullptr: no route).
    const Ipv6Address* next_hop_for(InterfaceId id, const Ipv6Address& dst) noexcept {
        for (auto& d : destinations_) {
            if (d.interface == id && d.address == dst && !d.redirect.is_unspecified()) {
                d.used_ms = owner_.now_ms();
                return &d.redirect;
            }
        }
        if (dst.is_link_local() || on_link(id, dst)) {
            return &dst;
        }
        return default_router(id);
    }

    bool transmit(InterfaceId id, PacketRef packet, const Ipv6Address& next_hop) noexcept {
        if (next_hop.is_multicast()) {
            return owner_.send_frame(id, std::move(packet), next_hop.multicast_mac(), ethertype_ipv6);
        }
        return resolve_and_send(id, std::move(packet), next_hop);
    }

    /// RFC 4443 3.2, RFC 8201 4: a smaller path MTU for the quoted packet's destination.
    void packet_too_big(const PacketBuffer& b) noexcept {
        if (b.size() < 8 + ipv6_header_size) {
            return drop();
        }
        const Ipv6Address src = Ipv6Address::load(b.data() + 8 + 8), dst = Ipv6Address::load(b.data() + 8 + 24);
        const InterfaceId id = owner_of(src);
        if (id == any_interface) {
            return drop();  // not about a packet of ours
        }
        // Below the IPv6 minimum: 1280 (RFC 8201 4 - no atomic fragments any more, RFC 8021).
        const auto mtu = static_cast<std::uint16_t>(
            std::clamp<std::uint32_t>(load_be32(b.data() + 4), ipv6_min_mtu, iface(id).link.mtu));
        if (mtu >= path_mtu(id, dst)) {
            return;  // 4: never increase from a Packet Too Big
        }
        Destination& d = destination_slot(id, dst);
        d.pmtu = mtu;
        d.pmtu_until = deadline(pmtu_timeout_s);
        owner_.tcp_.path_mtu(IpAddress{dst}, mtu);
    }

    /// RFC 4861 8.1 validation, 8.3 processing of a Redirect.
    void redirect_input(PacketRef& packet, const Received& r) noexcept {
        const PacketBuffer& b = *packet;
        if (!r.src.is_link_local() || r.hop_limit != 255 || b.data()[1] != std::byte{0} || b.size() < 40) {
            return drop();
        }
        const Ipv6Address target = Ipv6Address::load(b.data() + 8), dst = Ipv6Address::load(b.data() + 24);
        const std::byte* tlla = nullptr;
        if (dst.is_multicast() || !(target.is_link_local() || target == dst) ||
            !find_lladdr(b.bytes().subspan(40), ip6::opt_target_lladdr, tlla)) {
            return drop();
        }
        const Ipv6Address* current = next_hop_for(r.interface, dst);
        if (current == nullptr || *current != r.src) {
            return drop();  // only the router we use for dst may redirect us
        }
        Destination& d = destination_slot(r.interface, dst);
        d.redirect = target;
        if (tlla != nullptr) {
            const MacAddress mac = MacAddress::load(tlla);
            Neighbor* n = find_neighbor(r.interface, target);
            if (n == nullptr) {
                n = &neighbor_slot(r.interface, target);
                n->state = NeighborState::Stale;
                n->mac = mac;
            } else if (n->state == NeighborState::Incomplete || n->mac != mac) {
                n->mac = mac;
                n->state = NeighborState::Stale;
                n->timer_ms = 0;
                flush(r.interface, *n);
            }
            n->router = target != dst;
        }
    }

    // ---- lifetimes ------------------------------------------------------------------------------

    /// Advance the second clock by the milliseconds since the last call.
    void tick(std::uint32_t now) noexcept {
        if (!clock_started_) {
            clock_started_ = true;
            last_ms_ = now;
            return;
        }
        ms_into_second_ += now - last_ms_;
        last_ms_ = now;
        seconds_ += ms_into_second_ / 1000;
        ms_into_second_ %= 1000;
    }
    /// The second `lifetime_s` from now (forever stays forever).
    [[nodiscard]] std::uint32_t deadline(std::uint32_t lifetime_s) const noexcept {
        return lifetime_s >= forever - seconds_ ? forever : seconds_ + lifetime_s;
    }
    [[nodiscard]] std::uint32_t remaining(std::uint32_t until) const noexcept {
        return until == forever ? forever : (until > seconds_ ? until - seconds_ : 0);
    }
    [[nodiscard]] bool expired(std::uint32_t until) const noexcept { return until != forever && until <= seconds_; }

    [[nodiscard]] std::uint32_t next_expiry(const Iface& i) const noexcept {
        std::uint32_t next = forever;
        const auto take = [&next](std::uint32_t t) noexcept { next = std::min(next, t); };
        for (const auto& a : i.addresses) {
            if (a.state != AddressState::Free) {
                take(a.valid_until);
                if (a.state == AddressState::Preferred) {
                    take(a.preferred_until);
                }
            }
        }
        for (const auto& p : i.prefixes) {
            if (p.length != 0) {
                take(p.until);
            }
        }
        for (const auto& r : i.routers) {
            if (!r.address.is_unspecified()) {
                take(r.until);
            }
        }
        for (const auto& d : i.dns) {
            if (!d.address.is_unspecified()) {
                take(d.until);
            }
        }
        return next;
    }

    /// Lifetimes that ended: addresses deprecated or removed (RFC 4862 5.5.4), prefixes,
    /// routers and DNS servers dropped.
    void expire(InterfaceId id) noexcept {
        Iface& i = iface(id);
        for (auto& a : i.addresses) {
            if (a.state == AddressState::Free) {
                continue;
            }
            if (expired(a.valid_until)) {
                drop_address(id, a, ip6::AddressEvent::Removed);
            } else if (a.state == AddressState::Preferred && expired(a.preferred_until)) {
                a.state = AddressState::Deprecated;
            }
        }
        for (auto& p : i.prefixes) {
            if (p.length != 0 && expired(p.until)) {
                p = Prefix{};
            }
        }
        for (auto& r : i.routers) {
            if (!r.address.is_unspecified() && expired(r.until)) {
                r = Router{};
            }
        }
        for (auto& d : i.dns) {
            if (!d.address.is_unspecified() && expired(d.until)) {
                d = DnsServer{};
            }
        }
    }

    std::uint32_t random_reachable(std::uint32_t base_ms) noexcept {
        return base_ms / 2 + owner_.random32() % (base_ms + 1);  // 0.5 .. 1.5 x base
    }

    // ---- router discovery (RFC 4861 6.3) ----------------------------------------------------------

    void send_rs(InterfaceId id, const Ipv6Address& src) noexcept {
        PacketRef p = owner_.allocate_tx(14 + ipv6_header_size);
        if (!p) {
            return;
        }
        std::byte* m = p->append(16);
        std::memset(m, 0, 16);
        m[0] = std::byte{ip6::router_solicitation};
        m[8] = std::byte{ip6::opt_source_lladdr};
        m[9] = std::byte{1};
        owner_.mac(id).store(m + 10);
        const Ipv6Address dst = Ipv6Address::all_routers();
        store_be16(m + 2, checksum_finish(checksum_add(p->bytes(), pseudo_header_sum(src, dst, ip6::icmp, 16))));
        send(id, std::move(p), src, dst, ip6::icmp, 255);
    }

    /// 6.1.2 validation, 6.3.4 processing of a Router Advertisement.
    void ra_input(PacketRef& packet, const Received& r) noexcept {
        const PacketBuffer& b = *packet;
        const std::byte* m = b.data();
        if (!r.src.is_link_local() || r.hop_limit != 255 || m[1] != std::byte{0} || b.size() < 16) {
            return drop();
        }
        const std::span<const std::byte> opts = b.bytes().subspan(16);
        const std::byte* slla = nullptr;
        if (!find_lladdr(opts, ip6::opt_source_lladdr, slla)) {
            return drop();  // an option of length 0 or one that overruns
        }
        const InterfaceId id = r.interface;
        Iface& i = iface(id);
        ++stats_.ra_received;
        i.rs_ms = 0;  // 6.3.7: solicitations end with the first advertisement
        if (const auto hop = std::to_integer<std::uint8_t>(m[4]); hop != 0) {
            i.link.hop_limit = hop;
        }
        const auto flags = std::to_integer<std::uint8_t>(m[5]);
        i.link.managed = (flags & ip6::ra_managed) != 0;
        i.link.other = (flags & ip6::ra_other) != 0;
        set_router(id, r.src, load_be16(m + 6));
        if (const std::uint32_t reachable = load_be32(m + 8); reachable != 0 && reachable <= 3'600'000) {
            if (reachable != i.link.base_reachable_ms) {
                i.link.base_reachable_ms = reachable;
                i.reachable_ms = random_reachable(reachable);
            }
        }
        if (const std::uint32_t retrans = load_be32(m + 12); retrans != 0) {
            i.link.retrans_ms = retrans;
        }
        if (slla != nullptr) {
            // 6.3.4: the router's link-layer address (an entry is created even when hardened:
            // the advertisement is how a host learns its routers).
            const MacAddress mac = MacAddress::load(slla);
            Neighbor* n = find_neighbor(id, r.src);
            if (n == nullptr) {
                n = &neighbor_slot(id, r.src);
                n->state = NeighborState::Stale;
                n->mac = mac;
            } else if (n->state == NeighborState::Incomplete || n->mac != mac) {
                n->mac = mac;
                n->state = NeighborState::Stale;
                n->timer_ms = 0;
                flush(id, *n);
            }
            n->router = true;
        }
        for (std::size_t o = 0; o + 2 <= opts.size();) {
            const auto type = std::to_integer<std::uint8_t>(opts[o]);
            const std::size_t len = std::to_integer<std::size_t>(opts[o + 1]) * 8;
            const std::byte* v = opts.data() + o;
            if (type == ip6::opt_mtu && len == 8) {
                const std::uint32_t mtu = load_be32(v + 4);
                if (mtu >= ipv6_min_mtu && mtu <= 1500) {
                    i.link.mtu = static_cast<std::uint16_t>(mtu);
                }
            } else if (type == ip6::opt_prefix_information && len == 32) {
                prefix_information(id, v);
            } else if (type == ip6::opt_rdnss && len >= 24) {
                rdnss(id, v, len);
            }
            o += len;
        }
    }

    /// RFC 4861 6.3.4 (on-link) and RFC 4862 5.5.3 (autonomous) for a Prefix Information option.
    void prefix_information(InterfaceId id, const std::byte* v) noexcept {
        const auto length = std::to_integer<std::uint8_t>(v[2]);
        const auto flags = std::to_integer<std::uint8_t>(v[3]);
        const std::uint32_t valid = load_be32(v + 4), preferred = load_be32(v + 8);
        Ipv6Address prefix = Ipv6Address::load(v + 16);
        if (prefix.is_link_local() || length > 128) {
            return;
        }
        for (std::size_t bit = length; bit < 128; ++bit) {  // only the prefix bits count
            prefix.octets[bit / 8] &= static_cast<std::uint8_t>(~(0x80u >> (bit % 8)));
        }
        if ((flags & ip6::prefix_on_link) != 0) {
            set_prefix(id, prefix, length, valid);
        }
        if ((flags & ip6::prefix_autonomous) == 0 || preferred > valid) {
            return;
        }
        if (length != 64) {
            return;  // 5.5.3 d): prefix + interface identifier (64 bits on Ethernet) != 128
        }
        Address* a = nullptr;
        for (auto& x : iface(id).addresses) {
            if (x.state != AddressState::Free && x.origin == Origin::Autoconfigured && x.address.same_prefix(prefix, 64)) {
                a = &x;
            }
        }
        if (a == nullptr) {
            if (valid == 0) {
                return;
            }
            a = free_address(id);
            if (a == nullptr) {
                return;
            }
            const std::uint64_t iid = ip6::stable_iid(secret(id), prefix, id, owner_.mac(id), 0);
            Ipv6Address address = prefix;
            for (std::size_t k = 0; k < 8; ++k) {
                address.octets[8 + k] = static_cast<std::uint8_t>(iid >> (56 - 8 * k));
            }
            a->address = address;
            a->prefix_length = 64;
            a->origin = Origin::Autoconfigured;
            a->valid_until = deadline(valid);
            a->preferred_until = deadline(preferred);
            start_dad(id, *a, true);
            return;
        }
        // 5.5.3 e): the two-hour rule against a forged short valid lifetime.
        const std::uint32_t left = remaining(a->valid_until);
        if (valid > two_hours_s || valid > left) {
            a->valid_until = deadline(valid);
        } else if (left > two_hours_s) {
            a->valid_until = deadline(two_hours_s);
        }
        a->preferred_until = deadline(preferred);
        if (a->state == AddressState::Deprecated && preferred != 0) {
            a->state = AddressState::Preferred;
        } else if (a->state == AddressState::Preferred && preferred == 0) {
            a->state = AddressState::Deprecated;
        }
    }

    /// RFC 8106 5.1: recursive DNS servers with a lifetime (0: remove).
    void rdnss(InterfaceId id, const std::byte* v, std::size_t len) noexcept {
        auto& dns = iface(id).dns;
        const std::uint32_t lifetime = load_be32(v + 4);
        for (std::size_t o = 8; o + 16 <= len; o += 16) {
            const Ipv6Address server = Ipv6Address::load(v + o);
            DnsServer* slot = nullptr;
            for (auto& d : dns) {
                if (d.address == server) {
                    slot = &d;
                }
            }
            if (lifetime == 0) {
                if (slot != nullptr) {
                    *slot = DnsServer{};
                }
                continue;
            }
            if (slot == nullptr) {
                // newest first: the oldest entry falls out (RFC 8106 5.3.1 allows replacing)
                for (std::size_t k = dns.size() - 1; k > 0; --k) {
                    dns[k] = dns[k - 1];
                }
                slot = &dns[0];
                slot->address = server;
            }
            slot->until = deadline(lifetime);
        }
    }

    // ---- extension header options (RFC 8200 4.2) ---------------------------------------------

    /// false: the packet was discarded (and answered with a Parameter Problem if the option
    /// type says so).
    bool options(PacketRef& packet, const Received& r, std::size_t offset, std::size_t len) noexcept {
        const std::byte* h = packet->data();
        std::size_t i = offset + 2;
        while (i < offset + len) {
            const auto type = std::to_integer<std::uint8_t>(h[i]);
            if (type == 0) {  // Pad1
                ++i;
                continue;
            }
            if (i + 2 > offset + len || i + 2 + std::to_integer<std::size_t>(h[i + 1]) > offset + len) {
                parameter_problem(std::move(packet), r, 0, i);  // the option overruns its header
                return false;
            }
            switch (type >> 6) {
                case 0: break;  // skip (PadN, Router Alert, ...)
                case 1: drop(); return false;
                case 2: parameter_problem(std::move(packet), r, 2, i, true); return false;
                default:
                    if (r.dst.is_multicast()) {
                        drop();
                    } else {
                        parameter_problem(std::move(packet), r, 2, i);
                    }
                    return false;
            }
            i += 2 + std::to_integer<std::size_t>(h[i + 1]);
        }
        return true;
    }

    // ---- ICMPv6 -------------------------------------------------------------------------------

    void icmp_input(PacketRef packet, const Received& r) noexcept {
        PacketBuffer& b = *packet;
        if (b.size() < 4 ||
            checksum_finish(checksum_add(b.bytes(), pseudo_header_sum(r.src, r.dst, ip6::icmp, b.size()))) != 0) {
            return drop();
        }
        const auto type = std::to_integer<std::uint8_t>(b.data()[0]);
        switch (type) {
            case ip6::echo_request: return echo(std::move(packet), r);
            case ip6::neighbor_solicitation: return ns_input(std::move(packet), r);
            case ip6::neighbor_advertisement: return na_input(packet, r);
            case ip6::mld_query: return mld_query(packet, r);
            case ip6::router_advertisement: return ra_input(packet, r);
            case ip6::redirect: return redirect_input(packet, r);
            case ip6::packet_too_big: return packet_too_big(*packet);
            default: return;  // errors, echo replies, RA (phase 3), other MLD: nothing to do yet
        }
    }

    /// Echo reply in place (RFC 4443 4.2): a request to a multicast group is answered from
    /// our unicast address.
    void echo(PacketRef packet, const Received& r) noexcept {
        if (r.src.is_unspecified()) {
            return;
        }
        const Ipv6Address src = r.dst.is_multicast() ? source_for(r.interface, r.src) : r.dst;
        if (src.is_unspecified()) {
            return;
        }
        std::byte* m = packet->data();
        m[0] = std::byte{ip6::echo_reply};
        store_be16(m + 2, 0);
        store_be16(m + 2, checksum_finish(checksum_add(packet->bytes(),
                                                       pseudo_header_sum(src, r.src, ip6::icmp, packet->size()))));
        send(r.interface, std::move(packet), src, r.src, ip6::icmp);
    }

    void parameter_problem(PacketRef packet, const Received& r, std::uint8_t code, std::size_t pointer,
                           bool even_to_multicast = false) noexcept {
        send_error(packet, r, ip6::parameter_problem, code, static_cast<std::uint32_t>(pointer), even_to_multicast);
    }

    /// ICMPv6 error about `packet` (data() at its IPv6 header) - RFC 4443 2.4: never about an
    /// error message, a packet to a multicast group (unless `even_to_multicast`: Packet Too
    /// Big, Parameter Problem code 2) or from an unspecified or multicast source; at most as
    /// much of the packet as fits in the minimum MTU; rate limited.
    void send_error(PacketRef& packet, const Received& r, std::uint8_t type, std::uint8_t code,
                    std::uint32_t parameter, bool even_to_multicast = false) noexcept {
        ++stats_.rx_dropped;
        if (r.src.is_unspecified() || ((r.dst.is_multicast() || r.link_multicast) && !even_to_multicast)) {
            return;
        }
        const PacketBuffer& b = *packet;
        // The invoking packet is an ICMPv6 error (or a Redirect) if its last header says so.
        if (is_icmp_error(b)) {
            return;
        }
        if (!take_error_token()) {
            ++stats_.icmp_errors_limited;
            return;
        }
        const Ipv6Address src = r.dst.is_multicast() ? source_for(r.interface, r.src) : r.dst;
        if (src.is_unspecified()) {
            return;
        }
        PacketRef p = owner_.allocate_tx(14 + ipv6_header_size + 8);
        if (!p) {
            return;
        }
        const std::size_t quote = std::min(b.size(), ipv6_min_mtu - ipv6_header_size - 8);
        std::byte* m = p->append(8 + quote);
        m[0] = std::byte{type};
        m[1] = std::byte{code};
        store_be16(m + 2, 0);
        store_be32(m + 4, parameter);
        std::memcpy(m + 8, b.data(), quote);
        store_be16(m + 2, checksum_finish(checksum_add(p->bytes(), pseudo_header_sum(src, r.src, ip6::icmp, p->size()))));
        ++stats_.icmp_errors_sent;
        send(r.interface, std::move(p), src, r.src, ip6::icmp);
    }

    /// The invoking packet (data() at its IPv6 header) carries an ICMPv6 error or a Redirect:
    /// its extension header chain is walked as far as it is intact.
    static bool is_icmp_error(const PacketBuffer& b) noexcept {
        const std::byte* h = b.data();
        std::uint8_t next = std::to_integer<std::uint8_t>(h[6]);
        std::size_t offset = ipv6_header_size;
        while ((next == ip6::hop_by_hop || next == ip6::destination_options || next == ip6::routing ||
                next == ip6::fragment) &&
               offset + 8 <= b.size()) {
            const std::uint8_t header = next;
            if (header == ip6::fragment && (load_be16(h + offset + 2) & 0xFFF8) != 0) {
                return false;  // not the first fragment: the bytes there are no ICMPv6 header
            }
            next = std::to_integer<std::uint8_t>(h[offset]);
            offset += header == ip6::fragment ? 8 : (std::to_integer<std::size_t>(h[offset + 1]) + 1) * 8;
        }
        if (next != ip6::icmp || offset >= b.size()) {
            return false;
        }
        const auto type = std::to_integer<std::uint8_t>(h[offset]);
        return type < 128 || type == ip6::redirect;
    }

    bool take_error_token() noexcept {
        const std::uint32_t now = owner_.now_ms();
        const std::uint32_t earned = (now - error_tokens_ms_) / icmp_error_interval_ms;
        if (earned != 0) {
            error_tokens_ = std::min(icmp_error_burst, error_tokens_ + earned);
            error_tokens_ms_ += earned * icmp_error_interval_ms;
        }
        if (error_tokens_ == 0) {
            return false;
        }
        --error_tokens_;
        return true;
    }

    // ---- Neighbor Discovery (RFC 4861) ----------------------------------------------------------

    /// The link-layer address option of `type` in the options at `opt` (nullptr: none);
    /// false: an option of length 0 or one that overruns (7.1.1/7.1.2: invalid message).
    static bool find_lladdr(std::span<const std::byte> opts, std::uint8_t type, const std::byte*& lladdr) noexcept {
        lladdr = nullptr;
        std::size_t i = 0;
        while (i + 2 <= opts.size()) {
            const std::size_t len = std::to_integer<std::size_t>(opts[i + 1]) * 8;
            if (len == 0 || i + len > opts.size()) {
                return false;
            }
            if (std::to_integer<std::uint8_t>(opts[i]) == type && len >= 8) {
                lladdr = opts.data() + i + 2;
            }
            i += len;
        }
        return i == opts.size();
    }

    /// 7.1.1 validation of a received NS, 7.2.3 / RFC 4862 5.4.3 processing.
    void ns_input(PacketRef packet, const Received& r) noexcept {
        const PacketBuffer& b = *packet;
        if (r.hop_limit != 255 || b.data()[1] != std::byte{0} || b.size() < 24) {
            return drop();
        }
        const Ipv6Address target = Ipv6Address::load(b.data() + 8);
        const std::byte* slla = nullptr;
        if (target.is_multicast() || !find_lladdr(b.bytes().subspan(24), ip6::opt_source_lladdr, slla)) {
            return drop();
        }
        const bool dad = r.src.is_unspecified();
        if (dad && (r.dst != target.solicited_node() || slla != nullptr)) {
            return drop();
        }
        Address* a = find_address(r.interface, target);
        if (a == nullptr) {
            return;  // not ours (no anycast, no proxy)
        }
        if (a->state == AddressState::Tentative) {
            if (dad) {
                duplicate(r.interface, *a);  // someone else probes for it at the same time
            }
            return;  // a non-DAD NS for a tentative address is ignored (RFC 4862 5.4.3)
        }
        const MacAddress solicitor = slla != nullptr ? MacAddress::load(slla) : r.from;
        if (!dad && slla != nullptr) {
            learn_from_solicitation(r.interface, r.src, solicitor);
        }
        // Answer: to the solicitor (S), or to all nodes for a DAD probe of an address we use.
        send_na(r.interface, target, dad ? Ipv6Address::all_nodes() : r.src,
                dad ? Ipv6Address::all_nodes().multicast_mac() : solicitor, !dad);
    }

    /// 7.2.3: create or update a STALE entry for the solicitor - only with nd_trust_unsolicited.
    void learn_from_solicitation(InterfaceId id, const Ipv6Address& ip, const MacAddress& mac) noexcept {
        Neighbor* n = find_neighbor(id, ip);
        if constexpr (Cfg::nd_trust_unsolicited) {
            if (n == nullptr) {
                n = &neighbor_slot(id, ip);
                n->state = NeighborState::Stale;
                n->mac = mac;
            } else if (n->state == NeighborState::Incomplete) {
                n->mac = mac;
                n->state = NeighborState::Stale;
                flush(id, *n);
            } else if (n->mac != mac) {
                n->mac = mac;
                n->state = NeighborState::Stale;
            }
        } else if (n != nullptr && n->state != NeighborState::Incomplete && n->mac != mac) {
            ++stats_.nd_ignored;
        }
    }

    /// 7.1.2 validation of a received NA, 7.2.5 processing, RFC 4862 5.4.4 (DAD).
    void na_input(PacketRef& packet, const Received& r) noexcept {
        const PacketBuffer& b = *packet;
        if (r.hop_limit != 255 || b.data()[1] != std::byte{0} || b.size() < 24) {
            return drop();
        }
        const auto flags = std::to_integer<std::uint8_t>(b.data()[4]);
        const Ipv6Address target = Ipv6Address::load(b.data() + 8);
        const std::byte* tlla = nullptr;
        if (target.is_multicast() || (r.dst.is_multicast() && (flags & ip6::na_solicited) != 0) ||
            !find_lladdr(b.bytes().subspan(24), ip6::opt_target_lladdr, tlla)) {
            return drop();
        }
        if (Address* a = find_address(r.interface, target); a != nullptr) {
            if (a->state == AddressState::Tentative) {
                duplicate(r.interface, *a);
            }
            return;  // an NA for an address we use: nothing to merge (5.4.4: log only)
        }
        Neighbor* n = find_neighbor(r.interface, target);
        if (n == nullptr) {
            return;  // 7.2.5: no entry is created by an advertisement
        }
        const bool solicited = (flags & ip6::na_solicited) != 0, override_ = (flags & ip6::na_override) != 0;
        const MacAddress mac = tlla != nullptr ? MacAddress::load(tlla) : MacAddress{};
        const std::uint32_t now = owner_.now_ms();
        if (n->state == NeighborState::Incomplete) {
            if (tlla == nullptr) {
                return;
            }
            if (!Cfg::nd_trust_unsolicited && !solicited) {
                ++stats_.nd_ignored;
                return;
            }
            n->mac = mac;
            n->router = (flags & ip6::na_router) != 0;
            n->state = solicited ? NeighborState::Reachable : NeighborState::Stale;
            n->timer_ms = solicited ? now + iface(r.interface).reachable_ms : 0;
            flush(r.interface, *n);
            return;
        }
        const bool changed = tlla != nullptr && mac != n->mac;
        if constexpr (!Cfg::nd_trust_unsolicited) {
            // Hardened: a new link-layer address only in the answer to our own probe.
            const bool probing = n->state == NeighborState::Delay || n->state == NeighborState::Probe;
            if (changed && !(solicited && probing)) {
                ++stats_.nd_ignored;
                return;
            }
        }
        if (!override_ && changed) {
            if (n->state == NeighborState::Reachable) {
                n->state = NeighborState::Stale;
                n->timer_ms = 0;
            }
            return;
        }
        if (changed) {
            n->mac = mac;
        }
        if (solicited) {
            n->state = NeighborState::Reachable;
            n->timer_ms = now + iface(r.interface).reachable_ms;
        } else if (changed) {
            n->state = NeighborState::Stale;
            n->timer_ms = 0;
        }
        if (n->router && (flags & ip6::na_router) == 0) {
            for (auto& router : iface(r.interface).routers) {
                if (router.address == n->ip) {
                    router = Router{};  // 7.2.5: no longer a router
                }
            }
        }
        n->router = (flags & ip6::na_router) != 0;
    }

    Neighbor* find_neighbor(InterfaceId id, const Ipv6Address& ip) noexcept {
        for (auto& n : iface(id).neighbors) {
            if (n.state != NeighborState::Free && n.ip == ip) {
                return &n;
            }
        }
        return nullptr;
    }

    /// A free entry, else the least valuable: a STALE one, else the oldest INCOMPLETE.
    /// A free entry, else the one we need least: the oldest STALE or INCOMPLETE entry (unconfirmed),
    /// else the oldest confirmed one; routers' entries last. Not simply the first entry: during a
    /// flood of packets from random sources (a SYN flood: every SYN-ACK needs a resolution) every
    /// new INCOMPLETE entry took the same slot, so a real peer's resolution was evicted before its
    /// answer came and the peer got no reply until the flood's retransmissions ended.
    Neighbor& neighbor_slot(InterfaceId id, const Ipv6Address& ip) noexcept {
        auto& table = iface(id).neighbors;
        const auto rank = [](const Neighbor& n) noexcept {
            const bool unconfirmed = n.state == NeighborState::Stale || n.state == NeighborState::Incomplete;
            return (n.router ? 2 : 0) + (unconfirmed ? 0 : 1);
        };
        Neighbor* victim = nullptr;
        for (auto& n : table) {
            if (n.state == NeighborState::Free) {
                victim = &n;
                break;
            }
            if (victim == nullptr || rank(n) < rank(*victim) ||
                (rank(n) == rank(*victim) && rtos::earlier(n.created_ms, victim->created_ms))) {
                victim = &n;
            }
        }
        victim->parked.reset();
        *victim = Neighbor{};
        victim->ip = ip;
        victim->created_ms = owner_.now_ms();
        return *victim;
    }

    bool resolve_and_send(InterfaceId id, PacketRef packet, const Ipv6Address& next_hop) noexcept {
        Neighbor* n = find_neighbor(id, next_hop);
        if (n == nullptr) {
            n = &neighbor_slot(id, next_hop);
            n->state = NeighborState::Incomplete;
            n->parked = std::move(packet);
            n->probes = 0;
            solicit(id, *n, true);
            return true;
        }
        if (n->state == NeighborState::Incomplete) {
            n->parked = std::move(packet);  // a newer packet replaces an older one
            return true;
        }
        if (n->state == NeighborState::Stale) {
            n->state = NeighborState::Delay;  // 7.3.3
            n->timer_ms = owner_.now_ms() + delay_first_probe_ms;
        }
        return owner_.send_frame(id, std::move(packet), n->mac, ethertype_ipv6);
    }

    void flush(InterfaceId id, Neighbor& n) noexcept {
        if (n.parked) {
            owner_.send_frame(id, std::move(n.parked), n.mac, ethertype_ipv6);
        }
    }

    /// Neighbor solicitation for an entry: multicast to the solicited-node group while
    /// INCOMPLETE, unicast while probing.
    void solicit(InterfaceId id, Neighbor& n, bool multicast) noexcept {
        ++n.probes;
        n.timer_ms = owner_.now_ms() + iface(id).link.retrans_ms;
        const Ipv6Address src = source_for(id, n.ip);
        const Ipv6Address chosen = src.is_unspecified() ? link_local(id) : src;
        if (chosen.is_unspecified()) {
            return;
        }
        const MacAddress mine = owner_.mac(id);
        send_ns(id, n.ip, chosen, multicast ? n.ip.solicited_node() : n.ip, &mine, multicast ? nullptr : &n.mac);
    }

    /// NS for `target` (src :: = a DAD probe, without source link-layer option).
    void send_ns(InterfaceId id, const Ipv6Address& target, const Ipv6Address& src, const Ipv6Address& dst,
                 const MacAddress* slla, const MacAddress* unicast_mac = nullptr) noexcept {
        PacketRef p = owner_.allocate_tx(14 + ipv6_header_size);
        if (!p) {
            return;
        }
        std::byte* m = p->append(slla != nullptr ? 32 : 24);
        std::memset(m, 0, p->size());
        m[0] = std::byte{ip6::neighbor_solicitation};
        target.store(m + 8);
        if (slla != nullptr) {
            m[24] = std::byte{ip6::opt_source_lladdr};
            m[25] = std::byte{1};
            slla->store(m + 26);
        }
        store_be16(m + 2, checksum_finish(checksum_add(p->bytes(), pseudo_header_sum(src, dst, ip6::icmp, p->size()))));
        if (unicast_mac != nullptr) {
            push_header(*p, src, dst, ip6::icmp, 255);
            owner_.send_frame(id, std::move(p), *unicast_mac, ethertype_ipv6);
        } else {
            send(id, std::move(p), src, dst, ip6::icmp, 255);
        }
    }

    /// NA for our `target`, straight to `mac` (no neighbor cache lookup: see the header).
    void send_na(InterfaceId id, const Ipv6Address& target, const Ipv6Address& dst, const MacAddress& mac,
                 bool solicited) noexcept {
        const Ipv6Address src = target;  // 7.2.4: the target address as source
        PacketRef p = owner_.allocate_tx(14 + ipv6_header_size);
        if (!p) {
            return;
        }
        std::byte* m = p->append(32);
        std::memset(m, 0, 32);
        m[0] = std::byte{ip6::neighbor_advertisement};
        m[4] = std::byte{static_cast<std::uint8_t>(ip6::na_override | (solicited ? ip6::na_solicited : 0))};
        target.store(m + 8);
        m[24] = std::byte{ip6::opt_target_lladdr};
        m[25] = std::byte{1};
        owner_.mac(id).store(m + 26);
        store_be16(m + 2, checksum_finish(checksum_add(p->bytes(), pseudo_header_sum(src, dst, ip6::icmp, 32))));
        push_header(*p, src, dst, ip6::icmp, 255);
        owner_.send_frame(id, std::move(p), mac, ethertype_ipv6);
    }

    static void push_header(PacketBuffer& b, const Ipv6Address& src, const Ipv6Address& dst, std::uint8_t next,
                            std::uint8_t hop_limit) noexcept {
        const std::size_t payload = b.size();
        std::byte* h = b.push_front(ipv6_header_size);
        store_be32(h, 0x6000'0000u);
        store_be16(h + 4, static_cast<std::uint16_t>(payload));
        h[6] = std::byte{next};
        h[7] = std::byte{hop_limit};
        src.store(h + 8);
        dst.store(h + 24);
    }

    // ---- MLD (RFC 3810, MLDv1: RFC 2710) -------------------------------------------------------

    /// Groups with link-local or larger scope are reported; all-nodes never (RFC 3810 6).
    static bool reported(const Ipv6Address& group) noexcept {
        return group.multicast_scope() >= 2 && group != Ipv6Address::all_nodes();
    }

    bool join_group(InterfaceId id, const Ipv6Address& group, bool solicited_node) noexcept {
        static_cast<void>(solicited_node);
        auto& groups = iface(id).groups;
        for (auto& g : groups) {
            if (g.refs != 0 && g.group == group) {
                ++g.refs;
                return true;
            }
        }
        for (auto& g : groups) {
            if (g.refs == 0) {
                g = Group{group, 1, 0, 0};
                if (owner_.link_up(id)) {
                    schedule_unsolicited(g);
                }
                return true;
            }
        }
        return false;
    }

    void leave_group(InterfaceId id, const Ipv6Address& group, bool solicited_node) noexcept {
        static_cast<void>(solicited_node);
        for (auto& g : iface(id).groups) {
            if (g.refs != 0 && g.group == group && --g.refs == 0) {
                if (owner_.link_up(id) && reported(group)) {
                    send_leave(id, group);
                }
                g = Group{};
            }
        }
    }

    void schedule_unsolicited(Group& g) noexcept {
        if (!reported(g.group)) {
            return;
        }
        g.reports_left = mld_robustness;
        g.report_ms = owner_.now_ms() + owner_.random32() % (mld_unsolicited_interval_ms + 1);
        if (g.report_ms == 0) {
            g.report_ms = 1;
        }
    }

    /// 5.1 query: general (multicast address ::) or for one group; MLDv1 when 24 bytes long.
    void mld_query(PacketRef& packet, const Received& r) noexcept {
        const PacketBuffer& b = *packet;
        if (!r.src.is_link_local() || r.hop_limit != 1 || b.size() < 24) {
            return drop();  // RFC 3810 5.1.14: from a link-local address, hop limit 1
        }
        Iface& i = iface(r.interface);
        const std::uint32_t now = owner_.now_ms();
        const bool v1 = b.size() == 24;
        std::uint32_t max_delay = load_be16(b.data() + 4);  // ms
        if (!v1 && max_delay >= 0x8000) {
            max_delay = ((max_delay & 0x0FFF) | 0x1000) << (((max_delay >> 12) & 0x7) + 3);  // 5.1.3 exponent
        }
        if (v1) {
            i.mld_v1_until = now + mld_v1_querier_timeout_ms;
        }
        const std::uint32_t delay = 1 + owner_.random32() % (max_delay + 1);
        const Ipv6Address group = Ipv6Address::load(b.data() + 8);
        if (group.is_unspecified()) {
            if (i.general_report_ms == 0 || rtos::earlier(now + delay, i.general_report_ms)) {
                i.general_report_ms = now + delay;
            }
            return;
        }
        for (auto& g : i.groups) {
            if (g.refs != 0 && g.group == group && reported(group)) {
                if (g.report_ms == 0 || rtos::earlier(now + delay, g.report_ms)) {
                    g.report_ms = now + delay;
                    g.reports_left = 1;
                }
            }
        }
    }

    /// A report for `group`: MLDv2 (type 143 to ff02::16) with a change record (state change)
    /// or a current-state record, or MLDv1 (type 131 to the group) while an MLDv1 querier is
    /// present. Hop limit 1, Router Alert, from the link-local address or :: (5.2.13).
    void send_report(InterfaceId id, const Ipv6Address& group, bool change) noexcept {
        if (!reported(group)) {
            return;
        }
        const bool v1 = iface(id).mld_v1_until != 0;
        send_mld(id, v1 ? ip6::mld_report_v1 : ip6::mld_report_v2, group,
                 change ? std::uint8_t{4} : std::uint8_t{2});  // CHANGE_TO_EXCLUDE / MODE_IS_EXCLUDE
    }

    void send_leave(InterfaceId id, const Ipv6Address& group) noexcept {
        if (iface(id).mld_v1_until != 0) {
            send_mld(id, ip6::mld_done, group, 0);
        } else {
            send_mld(id, ip6::mld_report_v2, group, 3);  // CHANGE_TO_INCLUDE with no sources
        }
    }

    void send_mld(InterfaceId id, std::uint8_t type, const Ipv6Address& group, std::uint8_t record) noexcept {
        PacketRef p = owner_.allocate_tx(14 + ipv6_header_size + 8);
        if (!p) {
            return;
        }
        Ipv6Address dst;
        std::byte* m;
        if (type == ip6::mld_report_v2) {
            m = p->append(28);
            std::memset(m, 0, 28);
            store_be16(m + 6, 1);  // one record
            m[8] = std::byte{record};
            group.store(m + 12);
            dst = ip6::all_mldv2_routers;
        } else {
            m = p->append(24);
            std::memset(m, 0, 24);
            group.store(m + 8);
            dst = type == ip6::mld_done ? Ipv6Address::all_routers() : group;
        }
        m[0] = std::byte{type};
        const Ipv6Address src = link_local(id);  // :: while the link-local address is tentative
        store_be16(m + 2, checksum_finish(checksum_add(p->bytes(), pseudo_header_sum(src, dst, ip6::icmp, p->size()))));
        // Hop-by-Hop header with Router Alert (RFC 2711: value 0 = MLD) and PadN.
        std::byte* hbh = p->push_front(8);
        const std::byte options[8] = {std::byte{ip6::icmp}, std::byte{0}, std::byte{5}, std::byte{2},
                                      std::byte{0},         std::byte{0}, std::byte{1}, std::byte{0}};
        std::memcpy(hbh, options, 8);
        send(id, std::move(p), src, dst, ip6::hop_by_hop, 1);
    }

    Owner& owner_;
    std::array<Iface, Cfg::interfaces> interfaces_{};
    std::array<Destination, Cfg::ipv6_destinations> destinations_{};
    std::array<Reassembly, Cfg::ipv6_reassembly> reassembly_{};
    std::array<std::uint8_t, 16> secret_{};
    std::uint32_t error_tokens_ = icmp_error_burst;
    std::uint32_t error_tokens_ms_ = 0;
    std::uint32_t seconds_ = 0;         ///< the lifetime clock
    std::uint32_t ms_into_second_ = 0;
    std::uint32_t last_ms_ = 0;
    bool clock_started_ = false;
    Stats stats_{};
};

}  // namespace rtos::net
