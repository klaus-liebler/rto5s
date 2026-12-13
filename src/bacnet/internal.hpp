// SPDX-License-Identifier: EUPL-1.2
//
// Encoding helpers shared by the rtos::bacnet::Device sources.
#pragma once

#include <algorithm>
#include <cstdint>

#include "rtos/bacnet/codec.hpp"
#include "rtos/bacnet/npdu.hpp"

namespace rtos::bacnet::detail {

[[nodiscard]] inline BitString bits(std::uint32_t value, std::uint8_t count) noexcept {
    BitString b;
    b.count = count;
    b.bits = value;
    return b;
}

/// A BACnetTimeStamp element (the dateTime choice [2]) without an enclosing tag.
inline void timestamp(Writer& w, const DateTime& t) noexcept {
    w.opening(2);
    w.date_time(t);
    w.closing(2);
}

/// BACnetAddress: network-number Unsigned16, mac-address OCTET STRING (the station on its network;
/// on the local network the data link address, empty for a broadcast).
inline void encode_address(Writer& w, const Address& a) noexcept {
    w.unsigned_(a.net);
    if (a.net == 0) {
        w.octet_string(std::as_bytes(std::span(a.mac.data(), a.mac_len)));
    } else {
        w.octet_string(std::as_bytes(std::span(a.adr.data(), a.adr_len)));
    }
}
inline bool decode_address(Reader& r, Address& out) noexcept {
    Value net, mac;
    if (!r.application(net) || net.tag != AppTag::Unsigned || net.unsigned_value > 0xFFFF || !r.application(mac) ||
        mac.tag != AppTag::OctetString) {
        return false;
    }
    out = Address{};
    out.net = static_cast<std::uint16_t>(net.unsigned_value);
    if (out.net == 0) {
        if (mac.octets.size() > out.mac.size()) {
            return false;
        }
        out.mac_len = static_cast<std::uint8_t>(mac.octets.size());
        std::ranges::transform(mac.octets, out.mac.begin(), [](std::byte b) { return std::to_integer<std::uint8_t>(b); });
    } else {
        if (mac.octets.size() > out.adr.size()) {
            return false;
        }
        out.adr_len = static_cast<std::uint8_t>(mac.octets.size());
        std::ranges::transform(mac.octets, out.adr.begin(), [](std::byte b) { return std::to_integer<std::uint8_t>(b); });
    }
    return true;
}

}  // namespace rtos::bacnet::detail
