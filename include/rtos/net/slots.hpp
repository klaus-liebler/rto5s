// SPDX-License-Identifier: MIT
//
// The stack's fixed tables (TCP listeners, UDP sockets, event handlers) counted at compile time.
//
// Only the start() of a service in the NetRuntime's list (service.hpp) can take a place in them:
//   * a service names what it takes in its NetParts: the slots below and the services it owns
//         using NetParts = NetPartList<UdpSocketSlot, EventHandlerSlot>;               // a DHCP client
//         using NetParts = NetPartList<decltype(tcp_), decltype(redirect_)>;           // HTTPS + redirect
//     without NetParts it takes nothing;
//   * Tcp::listen(), Stack::udp_bind(), Stack::subscribe() and the start() of every service want a
//     NetGrant. Only NetRuntime::start() makes one, for a service of its list; the service hands
//     parts of it on: grant.part(tcp_), grant.part(UdpSocketSlot{});
//   * a part that is not in NetParts does not compile. So a service cannot take a place it does not
//     declare, and the sum the NetRuntime compares with the stack's configuration is complete.
// A grant is an empty type: nothing of this is left at run time.
#pragma once

#include <concepts>
#include <cstddef>

namespace rtos::net {

/// Places in the stack's tables.
struct NetSlots {
    std::size_t tcp_listeners = 0;
    std::size_t udp_sockets = 0;
    std::size_t event_handlers = 0;

    friend constexpr NetSlots operator+(const NetSlots& a, const NetSlots& b) noexcept {
        return {a.tcp_listeners + b.tcp_listeners, a.udp_sockets + b.udp_sockets, a.event_handlers + b.event_handlers};
    }
    friend constexpr NetSlots operator*(std::size_t n, const NetSlots& s) noexcept {
        return {n * s.tcp_listeners, n * s.udp_sockets, n * s.event_handlers};
    }
    bool operator==(const NetSlots&) const = default;
};

struct TcpListenerSlot {
    static constexpr NetSlots net_slots{.tcp_listeners = 1};
};
struct UdpSocketSlot {
    static constexpr NetSlots net_slots{.udp_sockets = 1};
};
struct EventHandlerSlot {
    static constexpr NetSlots net_slots{.event_handlers = 1};
};

/// The places the service or slot `S` takes: its net_slots, the sum of its NetParts, or none.
template <class S>
[[nodiscard]] consteval NetSlots net_slots_of() noexcept {
    static_assert(sizeof(S) != 0, "a complete type is needed");
    if constexpr (requires { S::net_slots; }) {
        return S::net_slots;
    } else if constexpr (requires { typename S::NetParts; }) {
        return S::NetParts::slots();
    } else {
        return {};
    }
}

/// What a service takes: slots and the services it owns, each once per start.
template <class... Parts>
struct NetPartList {
    [[nodiscard]] static consteval NetSlots slots() noexcept { return (NetSlots{} + ... + net_slots_of<Parts>()); }
    template <class Part>
    static constexpr bool contains = (std::same_as<Part, Parts> || ...);
};

/// `N` parts of the same type (the DNS resolver: one socket per query).
template <class Part, std::size_t N>
struct NetPartArray {
    [[nodiscard]] static consteval NetSlots slots() noexcept { return N * net_slots_of<Part>(); }
    template <class P>
    static constexpr bool contains = std::same_as<P, Part>;
};

/// The right to take the places of `Owner` (see above).
template <class Owner>
class NetGrant {
public:
    /// The grant for a slot or service in Owner::NetParts.
    template <class Part>
    [[nodiscard]] constexpr NetGrant<Part> part(const Part&) const noexcept {
        static_assert(requires { typename Owner::NetParts; },
                      "rtos::net: a service that starts another one or takes a slot of the stack must declare it "
                      "in a public NetParts (rtos/net/slots.hpp)");
        if constexpr (requires { typename Owner::NetParts; }) {
            static_assert(Owner::NetParts::template contains<Part>,
                          "rtos::net: this part is not in the service's NetParts: its slots would not be counted "
                          "(rtos/net/slots.hpp)");
        }
        return NetGrant<Part>{};
    }

private:
    constexpr NetGrant() noexcept = default;
    template <class>
    friend class NetGrant;
    template <class, class...>
    friend class NetRuntime;
    friend struct NetGrantForTests;  // tests/net_grant.hpp: a service or the stack without a runtime
};

}  // namespace rtos::net
