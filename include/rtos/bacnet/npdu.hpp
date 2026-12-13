// SPDX-License-Identifier: EUPL-1.2
//
// BACnet network layer (ANSI/ASHRAE 135-2020 Clause 6) for a non-routing device: the NPDU
// header, BACnet addresses and the network layer messages a device answers.
//
//   Address  where an APDU came from or goes to: the link (interface) it is sent on, the
//            data link address on that link (B/IP: 4 octets IPv4 + 2 octets UDP port; empty =
//            broadcast on the link) and, for a station behind a router, the remote network
//            number and its address there (DNET/DADR, SNET/SADR).
//   decode() checks version 1, reserved bits and lengths; a message for another network
//            (DNET that is neither 0xFFFF nor ours) is the router's business: the device drops it.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/bacnet/codec.hpp"

namespace rtos::bacnet {

inline constexpr std::uint8_t npdu_version = 0x01;
inline constexpr std::uint16_t global_network = 0xFFFF;
inline constexpr std::uint8_t all_links = 0xFF;

/// Network layer message types (6.2.4) the device handles.
enum class NetworkMessage : std::uint8_t {
    WhoIsRouterToNetwork = 0x00,
    WhatIsNetworkNumber = 0x12,
    NetworkNumberIs = 0x13,
};

struct Address {
    std::uint8_t link = all_links;  ///< interface it arrived on / is sent on (all_links: every link)
    std::uint8_t mac_len = 0;       ///< 0: broadcast on the link
    std::array<std::uint8_t, 6> mac{};
    std::uint16_t net = 0;          ///< 0: local network, 0xFFFF: global broadcast
    std::uint8_t adr_len = 0;       ///< with net != 0: 0 = broadcast on that network
    std::array<std::uint8_t, 7> adr{};

    [[nodiscard]] static constexpr Address local_broadcast(std::uint8_t link = all_links) noexcept {
        Address a;
        a.link = link;
        return a;
    }
    [[nodiscard]] static constexpr Address global_broadcast(std::uint8_t link = all_links) noexcept {
        Address a;
        a.link = link;
        a.net = global_network;
        return a;
    }
    /// A B/IP station on the local network.
    [[nodiscard]] static constexpr Address ip(std::uint8_t link, std::uint32_t address, std::uint16_t port) noexcept {
        Address a;
        a.link = link;
        a.mac_len = 6;
        a.mac = {static_cast<std::uint8_t>(address >> 24), static_cast<std::uint8_t>(address >> 16),
                 static_cast<std::uint8_t>(address >> 8), static_cast<std::uint8_t>(address),
                 static_cast<std::uint8_t>(port >> 8), static_cast<std::uint8_t>(port)};
        return a;
    }
    [[nodiscard]] constexpr bool broadcast() const noexcept {
        return net == global_network || (net == 0 && mac_len == 0) || (net != 0 && adr_len == 0);
    }
    [[nodiscard]] constexpr std::uint32_t ip_address() const noexcept {
        return std::uint32_t{mac[0]} << 24 | std::uint32_t{mac[1]} << 16 | std::uint32_t{mac[2]} << 8 | mac[3];
    }
    [[nodiscard]] constexpr std::uint16_t ip_port() const noexcept {
        return static_cast<std::uint16_t>(mac[4] << 8 | mac[5]);
    }
    /// Same station (the link is not part of the identity: a station is reached by its address).
    [[nodiscard]] constexpr bool same_station(const Address& o) const noexcept {
        return mac_len == o.mac_len && std::equal(mac.begin(), mac.begin() + mac_len, o.mac.begin()) && net == o.net &&
               adr_len == o.adr_len && std::equal(adr.begin(), adr.begin() + adr_len, o.adr.begin());
    }
};

/// Network priority (6.2.2): bits 1..0 of the control octet.
enum class NetworkPriority : std::uint8_t { Normal = 0, Urgent = 1, CriticalEquipment = 2, LifeSafety = 3 };

struct Npdu {
    bool network_message = false;
    bool expecting_reply = false;
    NetworkPriority priority = NetworkPriority::Normal;
    bool has_destination = false;
    std::uint16_t dnet = 0;
    std::uint8_t dlen = 0;
    std::array<std::uint8_t, 7> dadr{};
    std::uint8_t hop_count = 0;
    bool has_source = false;
    std::uint16_t snet = 0;
    std::uint8_t slen = 0;
    std::array<std::uint8_t, 7> sadr{};
    NetworkMessage message{};  ///< network_message only
    std::uint16_t vendor = 0;  ///< proprietary message types (0x80..0xFF)
    std::span<const std::byte> payload;  ///< the APDU, or the network message's data
};

/// Decode the NPDU at the start of `in`; false for a malformed or unsupported header.
[[nodiscard]] inline bool decode_npdu(std::span<const std::byte> in, Npdu& out) noexcept {
    const auto at = [&](std::size_t i) { return std::to_integer<std::uint8_t>(in[i]); };
    if (in.size() < 2 || at(0) != npdu_version) {
        return false;
    }
    const std::uint8_t control = at(1);
    if ((control & 0x50) != 0) {
        return false;  // reserved bits 6 and 4 (6.2.2)
    }
    out = Npdu{};
    out.network_message = (control & 0x80) != 0;
    out.expecting_reply = (control & 0x04) != 0;
    out.priority = static_cast<NetworkPriority>(control & 0x03);
    std::size_t p = 2;
    if ((control & 0x20) != 0) {
        if (p + 3 > in.size()) {
            return false;
        }
        out.has_destination = true;
        out.dnet = static_cast<std::uint16_t>(at(p) << 8 | at(p + 1));
        out.dlen = at(p + 2);
        p += 3;
        if (out.dnet == 0 || out.dlen > out.dadr.size() || p + out.dlen > in.size()) {
            return false;
        }
        for (std::size_t i = 0; i < out.dlen; ++i) {
            out.dadr[i] = at(p + i);
        }
        p += out.dlen;
    }
    if ((control & 0x08) != 0) {
        if (p + 3 > in.size()) {
            return false;
        }
        out.has_source = true;
        out.snet = static_cast<std::uint16_t>(at(p) << 8 | at(p + 1));
        out.slen = at(p + 2);
        p += 3;
        // SNET may be neither 0 nor the global network, SLEN not 0 (6.2.2)
        if (out.snet == 0 || out.snet == global_network || out.slen == 0 || out.slen > out.sadr.size() ||
            p + out.slen > in.size()) {
            return false;
        }
        for (std::size_t i = 0; i < out.slen; ++i) {
            out.sadr[i] = at(p + i);
        }
        p += out.slen;
    }
    if (out.has_destination) {
        if (p >= in.size()) {
            return false;
        }
        out.hop_count = at(p++);
    }
    if (out.network_message) {
        if (p >= in.size()) {
            return false;
        }
        out.message = static_cast<NetworkMessage>(at(p++));
        if (static_cast<std::uint8_t>(out.message) >= 0x80) {
            if (p + 2 > in.size()) {
                return false;
            }
            out.vendor = static_cast<std::uint16_t>(at(p) << 8 | at(p + 1));
            p += 2;
        }
    }
    out.payload = in.subspan(p);
    return true;
}

/// Encode the NPDU header for an APDU to `destination` (DNET/DADR for a remote network).
inline void encode_npdu(Writer& w, const Address& destination, bool expecting_reply,
                        NetworkPriority priority = NetworkPriority::Normal) noexcept {
    const bool remote = destination.net != 0;
    w.u8(npdu_version);
    w.u8(static_cast<std::uint8_t>((remote ? 0x20 : 0x00) | (expecting_reply ? 0x04 : 0x00) |
                                   static_cast<std::uint8_t>(priority)));
    if (remote) {
        w.be16(destination.net);
        w.u8(destination.adr_len);
        for (std::size_t i = 0; i < destination.adr_len; ++i) {
            w.u8(destination.adr[i]);
        }
        w.u8(255);  // hop count
    }
}

/// Encode a network layer message (no destination: the local network).
inline void encode_network_message(Writer& w, NetworkMessage type) noexcept {
    w.u8(npdu_version);
    w.u8(0x80);
    w.u8(static_cast<std::uint8_t>(type));
}

/// The source of a received NPDU: the sender on the link, or the station behind the router.
[[nodiscard]] constexpr Address source_address(const Npdu& n, const Address& link_source) noexcept {
    Address a = link_source;
    if (n.has_source) {
        a.net = n.snet;
        a.adr_len = n.slen;
        a.adr = n.sadr;
    }
    return a;
}

/// The device (non-router) processes an APDU only for the local network or the global broadcast;
/// `network_number` is the device's own network number, 0 if unknown.
[[nodiscard]] constexpr bool for_this_device(const Npdu& n, std::uint16_t network_number) noexcept {
    return !n.has_destination || n.dnet == global_network || (network_number != 0 && n.dnet == network_number);
}

}  // namespace rtos::bacnet
