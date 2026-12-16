// SPDX-License-Identifier: MIT
//
// Classic CAN as the chip drivers share it (stm32::Fdcan, stm32h7::Fdcan, stm32::BxCan,
// esp32s3::Twai): frames of up to 8 bytes with an 11- or 29-bit identifier, the error state, and
// the static calls of CanController. Code written against it runs on every chip.
#pragma once

#include <array>
#include <concepts>
#include <cstdint>

namespace rtos::devices {

struct CanFrame {
    std::uint32_t id = 0;         ///< 11 bit, or 29 bit with extended
    bool extended = false;
    std::uint8_t length = 0;      ///< 0..8
    std::array<std::uint8_t, 8> data{};
    friend constexpr bool operator==(const CanFrame&, const CanFrame&) = default;
};

/// Last bus error, in the FDCAN's PSR.LEC numbering (the other controllers map theirs to it).
enum class CanLastError : std::uint8_t { None = 0, Stuff = 1, Form = 2, Ack = 3, Bit1 = 4, Bit0 = 5, Crc = 6, NoChange = 7 };

struct CanStatus {
    std::uint8_t tx_errors = 0;   ///< TEC
    std::uint8_t rx_errors = 0;   ///< REC
    bool error_passive = false;
    bool bus_off = false;
    std::uint8_t last_error = 0;  ///< CanLastError
};

/// The classic CAN interface of the chip drivers: init() joins the bus (false: the controller
/// did not come up), send() queues a frame (false: no free transmit slot), receive() takes the
/// oldest received frame (false: none), rx_overflowed() whether frames were lost since the last
/// call, status() the error state, recover() leaves bus-off.
template <class C>
concept CanController = requires(CanFrame& f, const CanFrame& cf) {
    { C::init() } -> std::same_as<bool>;
    { C::send(cf) } -> std::same_as<bool>;
    { C::receive(f) } -> std::same_as<bool>;
    { C::status() } -> std::same_as<CanStatus>;
    { C::rx_overflowed() } -> std::same_as<bool>;
    { C::recover() };
};

}  // namespace rtos::devices
