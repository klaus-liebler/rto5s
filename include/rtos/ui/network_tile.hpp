// SPDX-License-Identifier: EUPL-1.2
//
// Dashboard tile with the addresses the device is reachable at: the IPv4 address of every interface of
// the stack (or why there is none yet) and the mDNS name.
//
//   rtos::ui::NetworkTile<Stack> network{stack, [] { return mdns.name(); }};
//
//   Network
//   IP     192.168.1.57        one line per interface ("IP 1", "IP 2" with several)
//   Name   fcu.local
//
// The tile reads the stack from the UI thread while the network thread owns it: single aligned words
// (address, link, claim phase), at worst one picture old.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "rtos/display/fonts/display_symbols.hpp"
#include "rtos/net/address.hpp"
#include "rtos/net/interface.hpp"
#include "rtos/ui/dashboard.hpp"
#include "rtos/ui/text.hpp"

namespace rtos::ui {

/// "192.168.1.57"
template <std::size_t N>
Text<N>& operator<<(Text<N>& t, net::Ipv4Address a) noexcept {
    return t << (a.value >> 24) << '.' << ((a.value >> 16) & 0xFF) << '.' << ((a.value >> 8) & 0xFF) << '.'
             << (a.value & 0xFF);
}

struct NetworkTexts {
    std::string_view title = "Network";
    std::string_view address = "IP";
    std::string_view name = "Name";
    std::string_view no_link = "no link";
    std::string_view checking = "checking";  ///< RFC 5227 probe of the address in progress
    std::string_view waiting = "DHCP ...";
};

template <class Stack>
class NetworkTile final : public Tile {
public:
    /// `host` returns the whole mDNS name as MdnsResponder::name() gives it, ".local" included (empty:
    /// no name line); it may change after a conflict ("fcu-2.local"), so it is asked at every picture.
    using HostName = std::string_view (*)() noexcept;

    constexpr NetworkTile(const Stack& stack, HostName host = nullptr, NetworkTexts texts = {}) noexcept
        : Tile(texts.title, G_LINK), stack_(stack), host_(host), texts_(texts) {}

    [[nodiscard]] std::size_t rows() const override {
        return stack_.interface_count() + (host_ != nullptr && !host_().empty() ? 1 : 0);
    }

    void row(std::size_t i, Line& label, Line& value) const override {
        const std::size_t interfaces = stack_.interface_count();
        if (i >= interfaces) {
            label << texts_.name;
            value << host_();
            return;
        }
        label << texts_.address;
        if (interfaces > 1) {
            label << ' ' << i + 1;
        }
        const auto id = static_cast<net::InterfaceId>(i);
        if (!stack_.link_up(id)) {
            value << texts_.no_link;
        } else if (stack_.claiming(id)) {
            value << texts_.checking;
        } else if (stack_.configured(id)) {
            value << stack_.local_address(id);
        } else {
            value << texts_.waiting;
        }
    }

    /// No address on any interface: drawn as needing attention.
    [[nodiscard]] bool alert() const override {
        for (std::size_t i = 0; i < stack_.interface_count(); ++i) {
            if (stack_.configured(static_cast<net::InterfaceId>(i))) {
                return false;
            }
        }
        return true;
    }

private:
    const Stack& stack_;
    HostName host_;
    NetworkTexts texts_;
};

}  // namespace rtos::ui
