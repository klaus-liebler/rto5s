// SPDX-License-Identifier: MIT
//
// Trace of a communication link: one Operation per completed request or event of a protocol
// - a Modbus read, an SDO write, an OPC UA service, a published MQTT topic - as numbers, not
// as text: what they mean is up to the viewer. The servers and slaves hand them to the
// application's Sink (set_trace()); without one nothing is recorded.
//
// Cyclic traffic (process data, PDOs, SYNC, heartbeats, OPC UA Publish, WebSocket messages)
// is never traced: it would push everything else out of any buffer. Neither are secrets:
// no HTTP query or body, no OPC UA identity token, no BACnet or MQTT password.
//
// The sink is called in the protocol's thread, in the middle of its work: copy and return.
// The texts are only valid during the call.
//
//             code                      object          item              count      status
//   Modbus    function code, 0: CRC     first register  -                 registers  exception code
//   OPC UA    request's type id (ns 0)  node id         ns << 16 | attr.  nodes      StatusCode
//   BACnet    service, | unconfirmed    object id       property          -          see bacnet_*
//   MQTT      mqtt::PacketType, | out   -               -                 -          MqttError
//   HTTP      0                         -               -                 -          status code
//   CoE, SDO  trace::upload ...         index           subindex          bytes      abort code
#pragma once

#include <cstdint>
#include <string_view>

#include "rtos/net/address.hpp"

namespace rtos::trace {

enum class ValueKind : std::uint8_t { None, Unsigned, Signed, Real, Boolean };

struct Operation {
    std::uint16_t code = 0;
    bool error = false;
    ValueKind kind = ValueKind::None;
    std::uint8_t interface = 0xFF;  ///< InterfaceId of the network protocols
    std::uint16_t count = 0;
    net::IpAddress peer{};          ///< the remote end of a network protocol
    std::uint32_t object = 0;
    std::uint32_t item = 0;
    std::uint32_t value = 0;        ///< the first value, its bits as `kind` says
    std::uint32_t status = 0;
    std::string_view text{};        ///< the name of `object` (entry, node), topic, path, reason
    std::string_view detail{};      ///< MQTT payload, HTTP method, "client": the SDO client aborted
};

/// EtherCAT CoE and CANopen: Operation::code.
inline constexpr std::uint16_t upload = 1, download = 2, abort = 3;
inline constexpr std::uint16_t nmt = 4;        ///< CANopen: object = the command, status = the new state
inline constexpr std::uint16_t emergency = 5;  ///< CANopen: status = the error code
inline constexpr std::uint16_t al_state = 6;   ///< EtherCAT: object = from, item = to, status = AL status code
/// BACnet: an unconfirmed service; the status is error class << 16 | code, or one of these | reason.
inline constexpr std::uint16_t bacnet_unconfirmed = 0x100;
inline constexpr std::uint32_t bacnet_reject = 0x8000'0000, bacnet_abort = 0x4000'0000;
inline constexpr std::uint16_t mqtt_out = 0x100;  ///< MQTT: sent by us

struct Sink {
    void* context = nullptr;
    void (*record)(void* context, const Operation& op) noexcept = nullptr;

    [[nodiscard]] explicit operator bool() const noexcept { return record != nullptr; }
    void operator()(const Operation& op) const noexcept {
        if (record != nullptr) {
            record(context, op);
        }
    }
};

}  // namespace rtos::trace
