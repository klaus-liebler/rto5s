// SPDX-License-Identifier: EUPL-1.2
//
// BACnet application layer PDUs (ANSI/ASHRAE 135-2020 Clause 20.1): the fixed headers of
// the eight APDU types and the max-APDU encoding. The device does not segment: a segmented
// request is answered with Abort segmentation-not-supported, and so is a response longer than
// the requester accepts (5.4.5.3, 20.1.2.4).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/bacnet/codec.hpp"

namespace rtos::bacnet {

enum class PduType : std::uint8_t {
    ConfirmedRequest = 0,
    UnconfirmedRequest = 1,
    SimpleAck = 2,
    ComplexAck = 3,
    SegmentAck = 4,
    Error = 5,
    Reject = 6,
    Abort = 7,
};

/// The largest APDU of BACnet/IP (Table 6-1: 1476 octets) needs IP fragmentation: with the
/// BVLC (4 + 6 for a Forwarded-NPDU) and NPDU headers (up to 23) it is longer than one Ethernet
/// frame's 1472 UDP octets, and the rto5s stack neither fragments nor reassembles. The device
/// therefore accepts and sends APDUs up to the next standard step, 1024 octets (code 4), which
/// always fits into one frame.
inline constexpr std::size_t max_apdu_ip = 1476;
inline constexpr std::size_t device_max_apdu = 1024;

/// Max-APDU-length-accepted code (20.1.2.5) -> octets; unknown codes as the smallest (50).
[[nodiscard]] constexpr std::size_t max_apdu_from_code(std::uint8_t code) noexcept {
    constexpr std::size_t sizes[] = {50, 128, 206, 480, 1024, 1476};
    return code < 6 ? sizes[code] : 50;
}
[[nodiscard]] constexpr std::uint8_t max_apdu_code(std::size_t octets) noexcept {
    return octets >= 1476 ? 5 : octets >= 1024 ? 4 : octets >= 480 ? 3 : octets >= 206 ? 2 : octets >= 128 ? 1 : 0;
}

/// A confirmed request's header (20.1.2).
struct ConfirmedHeader {
    bool segmented = false;
    bool more_follows = false;
    bool segmented_response_accepted = false;
    std::size_t max_apdu = 50;
    std::uint8_t invoke_id = 0;
    std::uint8_t sequence = 0;
    std::uint8_t window = 0;
    std::uint8_t service = 0;
    std::span<const std::byte> body;
};

[[nodiscard]] inline bool decode_confirmed(std::span<const std::byte> apdu, ConfirmedHeader& h) noexcept {
    const auto at = [&](std::size_t i) { return std::to_integer<std::uint8_t>(apdu[i]); };
    if (apdu.size() < 4 || (at(0) >> 4) != static_cast<std::uint8_t>(PduType::ConfirmedRequest)) {
        return false;
    }
    h = ConfirmedHeader{};
    h.segmented = (at(0) & 0x08) != 0;
    h.more_follows = (at(0) & 0x04) != 0;
    h.segmented_response_accepted = (at(0) & 0x02) != 0;
    h.max_apdu = max_apdu_from_code(at(1) & 0x0F);
    h.invoke_id = at(2);
    std::size_t p = 3;
    if (h.segmented) {
        if (apdu.size() < 6) {
            return false;
        }
        h.sequence = at(3);
        h.window = at(4);
        p = 5;
    }
    h.service = at(p);
    h.body = apdu.subspan(p + 1);
    return true;
}

inline void encode_unconfirmed_header(Writer& w, UnconfirmedService s) noexcept {
    w.u8(static_cast<std::uint8_t>(PduType::UnconfirmedRequest) << 4);
    w.u8(static_cast<std::uint8_t>(s));
}
inline void encode_simple_ack(Writer& w, std::uint8_t invoke_id, std::uint8_t service) noexcept {
    w.u8(static_cast<std::uint8_t>(PduType::SimpleAck) << 4);
    w.u8(invoke_id);
    w.u8(service);
}
inline void encode_complex_ack_header(Writer& w, std::uint8_t invoke_id, std::uint8_t service) noexcept {
    w.u8(static_cast<std::uint8_t>(PduType::ComplexAck) << 4);
    w.u8(invoke_id);
    w.u8(service);
}
inline void encode_error(Writer& w, std::uint8_t invoke_id, std::uint8_t service, ErrorClass c, ErrorCode e) noexcept {
    w.u8(static_cast<std::uint8_t>(PduType::Error) << 4);
    w.u8(invoke_id);
    w.u8(service);
    w.enumerated(static_cast<std::uint32_t>(c));
    w.enumerated(static_cast<std::uint32_t>(e));
}
inline void encode_reject(Writer& w, std::uint8_t invoke_id, RejectReason r) noexcept {
    w.u8(static_cast<std::uint8_t>(PduType::Reject) << 4);
    w.u8(invoke_id);
    w.u8(static_cast<std::uint8_t>(r));
}
/// Abort sent by the server (SRV bit set, 20.1.9.1).
inline void encode_abort(Writer& w, std::uint8_t invoke_id, AbortReason r) noexcept {
    w.u8(static_cast<std::uint8_t>(PduType::Abort) << 4 | 0x01);
    w.u8(invoke_id);
    w.u8(static_cast<std::uint8_t>(r));
}

}  // namespace rtos::bacnet
