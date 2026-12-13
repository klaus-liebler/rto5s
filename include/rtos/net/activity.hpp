// SPDX-License-Identifier: EUPL-1.2
//
// What a server did on each interface, for a monitoring page: messages of its protocol
// received and sent, errors, the last message and who sent it. Every server has the same
// counters, so one table can show Modbus on the LAN next to OPC UA over USB; the details
// stay in the server's own stats().
//
// Written by the network thread; read there too (a WebSocket handler, a service).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/net/address.hpp"
#include "rtos/net/interface.hpp"

namespace rtos::net {

struct Activity {
    std::uint32_t received = 0;  ///< messages of the protocol (requests), malformed ones included
    std::uint32_t sent = 0;      ///< responses, notifications
    std::uint32_t errors = 0;    ///< refused or malformed messages, failed sends and handshakes
    std::uint32_t last_ms = 0;   ///< stack time of the last received message (valid if received != 0)
    Ipv4Address peer{};          ///< who sent it

    void message(Ipv4Address from, std::uint32_t now) noexcept {
        ++received;
        last_ms = now;
        peer = from;
    }
};

/// One Activity per interface. An id beyond them (any_interface: no route) counts in none.
template <std::size_t Interfaces>
class InterfaceActivity {
public:
    [[nodiscard]] Activity& at(InterfaceId id) noexcept { return table_[id < Interfaces ? id : Interfaces]; }
    [[nodiscard]] const Activity& operator[](InterfaceId id) const noexcept {
        contract_assert(id < Interfaces);
        return table_[id];
    }

private:
    std::array<Activity, Interfaces + 1> table_{};  // the last one: no interface
};

}  // namespace rtos::net
