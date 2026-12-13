// SPDX-License-Identifier: EUPL-1.2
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
//   * stream (optional, WebUsbInfo::stream_in_ep/stream_out_ep, webusb_stream_function()): a
//     second bulk pair for measurement data. stream_send() queues a block of any length that is
//     sent as one transfer of several packets - the controller moves the packets one after the
//     other without the stack's thread, so a block reaches the host at the bus's pace. A block
//     whose length is a multiple of 64 ends without a zero-length packet: the host reads it with
//     transferIn(ep, block length). The caller keeps a queued block unchanged until
//     stream_in_done() has counted it. stream_receive_into() queues buffers for the OUT side; each
//     OUT transfer fills one (it ends at a short packet or when the buffer is full), and
//     stream_received() hands them back in order. A bus reset hands back everything queued:
//     IN blocks count as done, OUT buffers come back empty.
//
// Rings are single-producer/single-consumer (rtos::SpscRing): send() and receive() may run
// in another thread than the USB stack (one thread each). Packets queued before the host
// configured the device go out once it has.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "rtos/sync/spsc_ring.hpp"
#include "rtos/usb/descriptors.hpp"
#include "rtos/usb/usb.hpp"

namespace rtos::usb {

template <std::size_t RxPackets = 8, std::size_t TxPackets = 8, std::size_t StreamBlocks = 4>
class WebUsb final : public Function {
public:
    static constexpr std::size_t packet_size = 64;  ///< full speed bulk
    static constexpr std::size_t stream_blocks = StreamBlocks;  ///< stream IN blocks and OUT buffers queued at most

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

    // ---- stream ------------------------------------------------------------------------
    /// Queue `block` for the stream IN endpoint; false when the queue is full or there is no
    /// stream endpoint. The block must stay unchanged until stream_in_done() has counted it.
    bool stream_send(std::span<const std::byte> block) noexcept {
        return info_.stream_in_ep != 0 && stream_tx_.push(block);
    }
    /// Blocks queued with stream_send() that are finished (sent, or dropped by a bus reset), counted
    /// since start; it wraps at 2^32.
    [[nodiscard]] std::uint32_t stream_in_done() const noexcept { return stream_in_done_.load(std::memory_order_acquire); }
    [[nodiscard]] std::size_t stream_send_space() const noexcept { return StreamBlocks - stream_tx_.size(); }
    /// Queue `buffer` to receive the next transfer of the stream OUT endpoint; false when the
    /// queue is full or there is no stream endpoint.
    bool stream_receive_into(std::span<std::byte> buffer) noexcept {
        return info_.stream_out_ep != 0 && !buffer.empty() && stream_rx_free_.push(buffer);
    }
    /// The next filled buffer, cut to the received length (empty after a bus reset).
    std::optional<std::span<std::byte>> stream_received() noexcept { return stream_rx_full_.pop(); }

    // ---- Function ---------------------------------------------------------------------
    std::uint8_t first_interface() const noexcept override { return info_.interface; }
    std::uint8_t interface_count() const noexcept override { return 1; }
    bool owns_endpoint(std::uint8_t ep) const noexcept override {
        return ep == info_.out_ep || ep == info_.in_ep ||
               (ep != 0 && (ep == info_.stream_out_ep || ep == info_.stream_in_ep));
    }

    void configured(Endpoints& eps) noexcept override {
        eps.open({info_.out_ep, TransferType::Bulk, packet_size});
        eps.open({info_.in_ep, TransferType::Bulk, packet_size});
        if (info_.stream_out_ep != 0) {
            eps.open({info_.stream_out_ep, TransferType::Bulk, packet_size});
        }
        if (info_.stream_in_ep != 0) {
            eps.open({info_.stream_in_ep, TransferType::Bulk, packet_size});
        }
        drop_stream();
        configured_ = true;
        rx_armed_ = tx_busy_ = false;
        arm_rx(eps);
        send_next(eps);
        stream_next(eps);
    }

    void reset() noexcept override {
        configured_ = rx_armed_ = tx_busy_ = false;
        drop_stream();
    }

    void transfer_complete(Endpoints& eps, std::uint8_t ep, std::size_t length) noexcept override {
        if (ep == info_.stream_in_ep && ep != 0) {
            stream_in_busy_ = false;
            stream_in_done_.fetch_add(1, std::memory_order_release);
            stream_next(eps);
        } else if (ep == info_.stream_out_ep && ep != 0) {
            stream_out_busy_ = false;
            (void)stream_rx_full_.push(stream_out_.first(std::min(length, stream_out_.size())));  // room: see stream_next
            stream_next(eps);
        } else if (ep == info_.out_ep) {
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
        stream_next(eps);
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

    void stream_next(Endpoints& eps) noexcept {
        if (!configured_) {
            return;
        }
        if (!stream_in_busy_) {
            if (const auto b = stream_tx_.pop()) {
                // The controller only reads an IN buffer; transfer() takes a mutable span for both directions.
                const std::span<std::byte> data(const_cast<std::byte*>(b->data()), b->size());
                stream_in_busy_ = eps.transfer(info_.stream_in_ep, data);
                if (!stream_in_busy_) {
                    stream_in_done_.fetch_add(1, std::memory_order_release);
                }
            }
        }
        // a buffer is armed only while the full ring has room for it: transfer_complete() never drops one
        if (!stream_out_busy_ && stream_rx_full_.size() < StreamBlocks) {
            if (const auto b = stream_rx_free_.pop()) {
                stream_out_ = *b;
                stream_out_busy_ = eps.transfer(info_.stream_out_ep, stream_out_);
                if (!stream_out_busy_) {
                    (void)stream_rx_full_.push(stream_out_.first(0));
                }
            }
        }
    }

    /// Bus reset or new configuration: what was queued or in flight is handed back.
    void drop_stream() noexcept {
        std::uint32_t done = stream_in_busy_ ? 1 : 0;
        while (stream_tx_.pop()) {
            ++done;
        }
        stream_in_done_.fetch_add(done, std::memory_order_release);
        if (stream_out_busy_) {
            (void)stream_rx_full_.push(stream_out_.first(0));
        }
        while (const auto b = stream_rx_free_.pop()) {
            if (!stream_rx_full_.push(b->first(0))) {
                break;
            }
        }
        stream_in_busy_ = stream_out_busy_ = false;
    }

    WebUsbInfo info_;
    bool configured_ = false;
    bool rx_armed_ = false;
    bool tx_busy_ = false;
    Packet rx_in_{};   ///< the OUT transfer in flight
    Packet tx_out_{};  ///< the IN transfer in flight
    SpscRing<Packet, RxPackets> rx_;
    SpscRing<Packet, TxPackets> tx_;
    bool stream_in_busy_ = false;
    bool stream_out_busy_ = false;
    std::span<std::byte> stream_out_{};  ///< the stream OUT transfer in flight
    std::atomic<std::uint32_t> stream_in_done_{0};
    SpscRing<std::span<const std::byte>, StreamBlocks> stream_tx_;
    SpscRing<std::span<std::byte>, StreamBlocks> stream_rx_free_;
    SpscRing<std::span<std::byte>, StreamBlocks> stream_rx_full_;
};

}  // namespace rtos::usb
