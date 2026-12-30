// SPDX-License-Identifier: MIT
//
// Stateless DHCPv6 client (RFC 8415 6.1, 18.2.6): other configuration - DNS servers
// (RFC 3646), the domain search list is not kept, SNTP servers (RFC 4075) - for hosts that
// form their addresses with SLAAC.
//
//   * an interface asks once a router advertisement set the O flag (or M: a host without
//     stateful DHCPv6 still takes the other configuration) and its link-local address is
//     usable: Information-Request to All_DHCP_Relay_Agents_and_Servers (ff02::1:2), port 547,
//     after a random delay of up to INF_MAX_DELAY (1 s)
//   * retransmission (15): INF_TIMEOUT 1 s, doubled with +-10 % jitter up to INF_MAX_RT
//     (3600 s, or the server's SOL/INF_MAX_RT option 83), no limit on the count
//   * a Reply is accepted only with our transaction ID, from port 547, with a Server
//     Identifier and our Client Identifier (DUID-LL from the interface MAC, 11.4), and
//     without an error status
//   * refresh (21.23): after the server's Information Refresh Time (default 86400 s, at
//     least IRT_MINIMUM 600 s), and at once when the link comes back
// Not implemented: stateful DHCPv6 (IA_NA, IA_PD - only on demand, docs/ipv6.md),
// reconfigure, authentication.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/time.hpp"
#include "rtos/net/stack.hpp"

namespace rtos::net {

/// What a DHCPv6 server told an interface (unset entries: ::).
struct Dhcpv6Info {
    std::array<Ipv6Address, 2> dns{};
    std::array<Ipv6Address, 2> sntp{};
    std::uint32_t refresh_s = 0;
};

namespace dhcp6 {
inline constexpr std::uint16_t client_port = 546, server_port = 547;
inline constexpr Ipv6Address all_servers = Ipv6Address::from(0xff02, 0, 0, 0, 0, 0, 1, 2);
inline constexpr std::uint8_t msg_reply = 7, msg_information_request = 11;
inline constexpr std::uint16_t opt_client_id = 1, opt_server_id = 2, opt_oro = 6, opt_elapsed_time = 8,
                               opt_status_code = 13, opt_dns_servers = 23, opt_domain_list = 24,
                               opt_sntp_servers = 31, opt_information_refresh_time = 32, opt_inf_max_rt = 83;
inline constexpr std::uint32_t inf_max_delay_ms = 1000, inf_timeout_ms = 1000, inf_max_rt_s = 3600;
inline constexpr std::uint32_t irt_default_s = 86'400, irt_minimum_s = 600;
}  // namespace dhcp6

template <class Stack>
    requires(Stack::has_ipv6)
class Dhcpv6Client {
public:
    using NetParts = NetPartList<UdpSocketSlot, EventHandlerSlot>;
    using Callback = void (*)(void* context, InterfaceId interface, const Dhcpv6Info& info) noexcept;

    explicit Dhcpv6Client(Stack& stack) noexcept : stack_(stack) {}
    Dhcpv6Client(const Dhcpv6Client&) = delete;
    Dhcpv6Client& operator=(const Dhcpv6Client&) = delete;

    /// Serve the interfaces in `on`; `callback` gets every accepted Reply.
    [[nodiscard]] bool start(NetGrant<Dhcpv6Client> grant, Callback callback, void* context,
                             InterfaceSet on = InterfaceSet::all()) noexcept {
        callback_ = callback;
        context_ = context;
        on_ = on;
        return stack_.udp_bind(grant.part(UdpSocketSlot{}), dhcp6::client_port, handler_, on) &&
               stack_.subscribe(grant.part(EventHandlerSlot{}), events_);
    }

    void service() noexcept {
        const std::uint32_t now = stack_.now_ms();
        for (std::size_t n = 0; n < stack_.interface_count(); ++n) {
            const auto id = static_cast<InterfaceId>(n);
            State& s = states_[n];
            if (!on_.contains(id)) {
                continue;
            }
            const auto& link = stack_.ipv6().link(id);
            const bool wanted = (link.other || link.managed) && !stack_.ipv6().link_local(id).is_unspecified();
            switch (s.phase) {
                case Phase::Idle:
                    if (wanted) {
                        s.phase = Phase::Delay;
                        s.next_ms = now + stack_.random32() % dhcp6::inf_max_delay_ms;
                    }
                    break;
                case Phase::Delay:
                case Phase::Requesting:
                case Phase::Done:
                    if (!wanted) {
                        s = State{};
                    } else if (rtos::reached(now, s.next_ms)) {
                        send(id, s);
                    }
                    break;
            }
        }
    }

    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        std::uint32_t best = 0;
        for (std::size_t n = 0; n < stack_.interface_count(); ++n) {
            const State& s = states_[n];
            if (s.phase != Phase::Idle && (best == 0 || rtos::earlier(s.next_ms, best))) {
                best = s.next_ms;
            }
        }
        return best;
    }

    /// The last information of `id` (all :: before the first Reply).
    [[nodiscard]] const Dhcpv6Info& info(InterfaceId id) const noexcept { return states_[id].info; }
    [[nodiscard]] std::uint32_t requests() const noexcept { return requests_; }

private:
    enum class Phase : std::uint8_t { Idle, Delay, Requesting, Done };
    struct State {
        Phase phase = Phase::Idle;
        std::uint32_t next_ms = 0;
        std::uint32_t first_ms = 0;   ///< the first transmission (Elapsed Time)
        std::uint32_t rt_ms = 0;      ///< current retransmission timeout
        std::uint32_t max_rt_s = dhcp6::inf_max_rt_s;
        std::uint32_t xid = 0;        ///< 24 bits
        Dhcpv6Info info{};
    };

    /// DUID-LL (type 3, hardware type 1 = Ethernet) from the interface MAC.
    void put_client_id(std::byte* o, InterfaceId id) const noexcept {
        store_be16(o, dhcp6::opt_client_id);
        store_be16(o + 2, 10);
        store_be16(o + 4, 3);
        store_be16(o + 6, 1);
        stack_.mac(id).store(o + 8);
    }

    std::uint32_t jitter(std::uint32_t ms) noexcept {  // RAND in -0.1 .. +0.1 (15)
        const std::uint32_t range = ms / 5;
        return range == 0 ? ms : ms - ms / 10 + stack_.random32() % (range + 1);
    }

    void send(InterfaceId id, State& s) noexcept {
        const std::uint32_t now = stack_.now_ms();
        if (s.phase != Phase::Requesting) {  // a new exchange
            s.phase = Phase::Requesting;
            s.xid = stack_.random32() & 0xFF'FFFF;
            s.first_ms = now;
            s.rt_ms = jitter(dhcp6::inf_timeout_ms);
        } else {
            const std::uint32_t max_ms = s.max_rt_s * 1000;
            s.rt_ms = std::min(2 * s.rt_ms, max_ms);
            s.rt_ms = jitter(s.rt_ms);
        }
        s.next_ms = now + s.rt_ms;
        PacketRef p = stack_.allocate();
        if (!p) {
            return;
        }
        std::byte* m = p->append(4 + 14 + 6 + 4 + 10);
        store_be32(m, static_cast<std::uint32_t>(dhcp6::msg_information_request) << 24 | s.xid);
        put_client_id(m + 4, id);
        store_be16(m + 18, dhcp6::opt_elapsed_time);
        store_be16(m + 20, 2);
        const std::uint32_t elapsed = (now - s.first_ms) / 10;
        store_be16(m + 22, static_cast<std::uint16_t>(std::min<std::uint32_t>(elapsed, 0xFFFF)));
        store_be16(m + 24, dhcp6::opt_oro);
        store_be16(m + 26, 8);
        store_be16(m + 28, dhcp6::opt_dns_servers);
        store_be16(m + 30, dhcp6::opt_sntp_servers);
        store_be16(m + 32, dhcp6::opt_information_refresh_time);
        store_be16(m + 34, dhcp6::opt_inf_max_rt);
        ++requests_;
        stack_.udp_send_on(id, std::move(p), IpAddress{dhcp6::all_servers}, dhcp6::server_port, dhcp6::client_port);
    }

    static void received(void* self, const UdpDatagram& d) noexcept { static_cast<Dhcpv6Client*>(self)->reply(d); }

    void reply(const UdpDatagram& d) noexcept {
        const auto m = d.payload;
        if (d.interface >= stack_.interface_count() || !d.source.is_v6() || d.source_port != dhcp6::server_port ||
            m.size() < 4) {
            return;
        }
        State& s = states_[d.interface];
        const std::uint32_t head = load_be32(m.data());
        if (s.phase != Phase::Requesting || head >> 24 != dhcp6::msg_reply || (head & 0xFF'FFFF) != s.xid) {
            return;
        }
        std::array<std::byte, 14> ours{};
        put_client_id(ours.data(), d.interface);
        bool server_id = false, client_id = false;
        Dhcpv6Info info{};
        info.refresh_s = dhcp6::irt_default_s;
        std::uint32_t max_rt_s = 0;
        for (std::size_t pos = 4; pos < m.size();) {
            if (pos + 4 > m.size()) {
                return;
            }
            const std::uint16_t code = load_be16(m.data() + pos);
            const std::size_t length = load_be16(m.data() + pos + 2);
            if (pos + 4 + length > m.size()) {
                return;  // truncated: the whole message is invalid (16)
            }
            const std::byte* v = m.data() + pos + 4;
            switch (code) {
                case dhcp6::opt_server_id: server_id = length != 0; break;
                case dhcp6::opt_client_id:
                    client_id = length == 10 && std::equal(v, v + 10, ours.begin() + 4);
                    break;
                case dhcp6::opt_status_code:
                    if (length < 2 || load_be16(v) != 0) {
                        return;  // an error (21.13): no information from this server
                    }
                    break;
                case dhcp6::opt_dns_servers:
                case dhcp6::opt_sntp_servers: {
                    auto& list = code == dhcp6::opt_dns_servers ? info.dns : info.sntp;
                    for (std::size_t i = 0; i < list.size() && (i + 1) * 16 <= length; ++i) {
                        list[i] = Ipv6Address::load(v + i * 16);
                    }
                    break;
                }
                case dhcp6::opt_information_refresh_time:
                    if (length == 4) {
                        info.refresh_s = std::max(load_be32(v), dhcp6::irt_minimum_s);
                    }
                    break;
                case dhcp6::opt_inf_max_rt:
                    if (length == 4) {
                        max_rt_s = load_be32(v);
                    }
                    break;
                default: break;
            }
            pos += 4 + length;
        }
        if (!server_id || !client_id) {
            return;  // 16.10: a Reply must identify the server and be for us
        }
        if (max_rt_s >= 60 && max_rt_s <= 86'400) {  // 21.25: values outside are ignored
            s.max_rt_s = max_rt_s;
        }
        s.info = info;
        s.phase = Phase::Done;
        // Refresh; a refresh time beyond the tick range waits for the next link change.
        s.next_ms = stack_.now_ms() + std::min<std::uint32_t>(info.refresh_s, 0x7FFF'FFFF / 1000) * 1000;
        if (callback_ != nullptr) {
            callback_(context_, d.interface, s.info);
        }
    }

    static void on_link(void* self, InterfaceId id, bool) noexcept {
        auto& c = *static_cast<Dhcpv6Client*>(self);
        if (id < c.stack_.interface_count()) {
            c.states_[id] = State{};  // ask again on the (possibly other) network
        }
    }

    Stack& stack_;
    Callback callback_ = nullptr;
    void* context_ = nullptr;
    InterfaceSet on_ = InterfaceSet::none();
    std::array<State, Stack::max_interfaces> states_{};
    std::uint32_t requests_ = 0;
    UdpHandler handler_{this, &Dhcpv6Client::received};
    NetEventHandler events_{this, &Dhcpv6Client::on_link, nullptr, nullptr, nullptr};
};

}  // namespace rtos::net
