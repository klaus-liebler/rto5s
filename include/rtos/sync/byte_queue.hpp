// SPDX-License-Identifier: MIT
//
// Queue of fixed-size items whose size is known only at run time, in caller-provided storage
// (foreign code such as the ESP32-S3 Wi-Fi blobs creates queues with queue_create(len, size);
// rto5s code uses the typed MessageQueue).
//
//   send(item, timeout, front)   thread           blocks while full; front = jumps the queue
//   receive(out, timeout)        thread           blocks while empty
//   try_send_from_isr(item, front), try_receive_from_isr(out)   kernel-aware ISR
//
// Direct hand-over as in MessageQueue: a sender that finds a blocked receiver copies into the
// receiver's buffer; a receiver that makes room moves the first blocked sender's item into the
// ring. O(item size) per operation.
#pragma once

#include <contracts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

#include "rtos/config.hpp"
#include "rtos/kernel/thread.hpp"

namespace rtos {

template <class K>
class ByteQueue {
public:
    /// `storage` holds `length` items of `item_size` bytes; it outlives the queue.
    ByteQueue(K& kernel, std::span<std::byte> storage, std::size_t length, std::size_t item_size) noexcept
        : kernel_(kernel), ring_(storage.data()), length_(length), item_size_(item_size) {
        contract_assert(length >= 1 && item_size >= 1);
        contract_assert(storage.size() >= length * item_size);
    }
    ByteQueue(const ByteQueue&) = delete;
    ByteQueue& operator=(const ByteQueue&) = delete;

    /// Storage bytes for `length` items of `item_size` bytes.
    [[nodiscard]] static constexpr std::size_t storage_bytes(std::size_t length, std::size_t item_size) noexcept {
        return length * item_size;
    }

    /// A blocked sender's item; lives on its stack.
    struct Pending {
        const void* item;
        bool front;
    };

    /// Phase 1: true = sent, false = full (only with no_wait), nullopt = blocked; then
    /// K::wait_end() (Ok = sent). `pending` must stay valid until then.
    std::optional<bool> send_begin(Pending& pending, Tick timeout) noexcept {
        contract_assert(!K::in_isr());
        typename K::Lock lock;
        if (offer_locked(pending.item, pending.front)) {
            return true;
        }
        if (timeout == no_wait) {
            return false;
        }
        kernel_.block_current_locked(senders_, timeout, reinterpret_cast<std::uintptr_t>(&pending));
        return std::nullopt;
    }

    bool send(const void* item, Tick timeout = wait_forever, bool front = false) noexcept {
        Pending pending{item, front};
        if (auto sent = send_begin(pending, timeout)) {
            return *sent;
        }
        return kernel_.wait_end().result == WaitResult::Ok;
    }

    bool try_send_from_isr(const void* item, bool front = false) noexcept {
        contract_assert(K::in_isr());
        contract_assert(K::may_lock());
        typename K::Lock lock;
        return offer_locked(item, front);
    }

    /// Phase 1: true = `out` filled, false = empty (only with no_wait), nullopt = blocked; then
    /// K::wait_end() (Ok = `out` filled).
    std::optional<bool> receive_begin(void* out, Tick timeout) noexcept {
        contract_assert(!K::in_isr());
        typename K::Lock lock;
        if (take_locked(out)) {
            return true;
        }
        if (timeout == no_wait) {
            return false;
        }
        kernel_.block_current_locked(receivers_, timeout, reinterpret_cast<std::uintptr_t>(out));
        return std::nullopt;
    }

    bool receive(void* out, Tick timeout = wait_forever) noexcept {
        if (auto received = receive_begin(out, timeout)) {
            return *received;
        }
        return kernel_.wait_end().result == WaitResult::Ok;
    }

    bool try_receive_from_isr(void* out) noexcept {
        contract_assert(K::in_isr());
        contract_assert(K::may_lock());
        typename K::Lock lock;
        return take_locked(out);
    }

    [[nodiscard]] std::size_t size() const noexcept {
        typename K::Lock lock;
        return count_;
    }
    [[nodiscard]] std::size_t capacity() const noexcept { return length_; }
    [[nodiscard]] std::size_t item_size() const noexcept { return item_size_; }

private:
    std::byte* slot(std::size_t index) noexcept { return ring_ + (index % length_) * item_size_; }

    void put_locked(const void* item, bool front) noexcept {
        if (front) {
            head_ = (head_ + length_ - 1) % length_;
            std::memcpy(slot(head_), item, item_size_);
        } else {
            std::memcpy(slot(head_ + count_), item, item_size_);
        }
        ++count_;
    }

    bool offer_locked(const void* item, bool front) noexcept {
        if (auto* receiver = K::front_waiter_locked(receivers_)) {
            std::memcpy(reinterpret_cast<void*>(receiver->wait_data), item, item_size_);
            kernel_.wake_one_locked(receivers_, receiver->wait_data);
            return true;
        }
        if (count_ == length_) {
            return false;
        }
        put_locked(item, front);
        return true;
    }

    bool take_locked(void* out) noexcept {
        if (count_ == 0) {
            return false;
        }
        std::memcpy(out, slot(head_), item_size_);
        head_ = (head_ + 1) % length_;
        --count_;
        if (auto* sender = K::front_waiter_locked(senders_)) {
            const auto& pending = *reinterpret_cast<const Pending*>(sender->wait_data);
            put_locked(pending.item, pending.front);
            kernel_.wake_one_locked(senders_);
        }
        return true;
    }

    K& kernel_;
    typename K::WaitQueue senders_{};
    typename K::WaitQueue receivers_{};
    std::byte* ring_;
    std::size_t length_;
    std::size_t item_size_;
    std::size_t head_ = 0;
    std::size_t count_ = 0;
};

}  // namespace rtos
