// SPDX-License-Identifier: MIT
//
// WebUSB function: a vendor interface with one bulk endpoint pair that a browser opens
// directly (navigator.usb, Chromium) and that Windows binds to WinUSB without a driver.
// It moves packets of up to 64 bytes, one USB packet each, in both directions - the
// boundaries stay as sent, so a protocol needs no framing of its own if its messages fit.
//
//   * receive: every OUT packet (also a zero-length one) is a Packet in a ring; reception
//     pauses (the host's OUT is NAKed) while the ring is full and resumes after receive()
//   * transmit: send() queues a packet; service() sends each as a transfer of its own, so
//     transferIn(endpoint, 64) in the browser returns exactly one packet
//   * descriptors: webusb_function() for the interface, and on the device ms_os_20_winusb()
//     and webusb_bos() (descriptors.hpp), which usb::Device answers
//
// Rings are single-producer/single-consumer (rtos::SpscRing): send() and receive() may run
// in another thread than the USB stack (one thread each). Packets queued before the host
// configured the device go out once it has.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "rtos/sync/spsc_ring.hpp"
#include "rtos/usb/descriptors.hpp"
#include "rtos/usb/usb.hpp"

namespace rtos::usb {

template <std::size_t RxPackets = 8, std::size_t TxPackets = 8>
class WebUsb final : public Function {
public:
    static constexpr std::size_t packet_size = 64;  ///< full speed bulk

    struct Packet {
        std::uint8_t length = 0;
        std::array<std::byte, packet_size> data{};
        [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return std::span(data).first(length); }
    };

    explicit WebUsb(const WebUsbInfo& info) noexcept : info_(info) {}

    // ---- application ----------------------------------------------------------------
    /// The next packet from the host, if any.
    std::optional<Packet> receive() noexcept { return rx_.pop(); }
    [[nodiscard]] std::size_t available() const noexcept { return rx_.size(); }
    /// Queue one packet of at most 64 bytes; false when the queue is full.
    bool send(std::span<const std::byte> packet) noexcept {
        contract_assert(packet.size() <= packet_size);
        Packet p{static_cast<std::uint8_t>(packet.size())};
        std::copy(packet.begin(), packet.end(), p.data.begin());
        return tx_.push(p);
    }
    [[nodiscard]] std::size_t send_space() const noexcept { return TxPackets - tx_.size(); }
    [[nodiscard]] bool configured() const noexcept { return configured_; }

    // ---- Function ---------------------------------------------------------------------
    std::uint8_t first_interface() const noexcept override { return info_.interface; }
    std::uint8_t interface_count() const noexcept override { return 1; }
    bool owns_endpoint(std::uint8_t ep) const noexcept override { return ep == info_.out_ep || ep == info_.in_ep; }

    void configured(Endpoints& eps) noexcept override {
        eps.open({info_.out_ep, TransferType::Bulk, packet_size});
        eps.open({info_.in_ep, TransferType::Bulk, packet_size});
        configured_ = true;
        rx_armed_ = tx_busy_ = false;
        arm_rx(eps);
        send_next(eps);
    }

    void reset() noexcept override { configured_ = rx_armed_ = tx_busy_ = false; }

    void transfer_complete(Endpoints& eps, std::uint8_t ep, std::size_t length) noexcept override {
        if (ep == info_.out_ep) {
            rx_armed_ = false;
            rx_in_.length = static_cast<std::uint8_t>(std::min(length, packet_size));
            (void)rx_.push(rx_in_);  // room was checked before arming
            arm_rx(eps);
        } else if (ep == info_.in_ep) {
            tx_busy_ = false;
            send_next(eps);
        }
    }

    void service(Endpoints& eps) noexcept override {
        arm_rx(eps);  // room again after receive()
        send_next(eps);
    }

private:
    void arm_rx(Endpoints& eps) noexcept {
        if (configured_ && !rx_armed_ && rx_.size() < RxPackets) {
            rx_armed_ = eps.transfer(info_.out_ep, rx_in_.data);
        }
    }

    void send_next(Endpoints& eps) noexcept {
        if (!configured_ || tx_busy_) {
            return;
        }
        if (const auto p = tx_.pop()) {
            tx_out_ = *p;
            tx_busy_ = eps.transfer(info_.in_ep, std::span(tx_out_.data).first(tx_out_.length));
        }
    }

    WebUsbInfo info_;
    bool configured_ = false;
    bool rx_armed_ = false;
    bool tx_busy_ = false;
    Packet rx_in_{};   ///< the OUT transfer in flight
    Packet tx_out_{};  ///< the IN transfer in flight
    SpscRing<Packet, RxPackets> rx_;
    SpscRing<Packet, TxPackets> tx_;
};

}  // namespace rtos::usb
