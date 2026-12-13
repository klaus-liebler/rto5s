// SPDX-License-Identifier: EUPL-1.2
//
// Event group: 24 flag bits that threads wait for, any or all of a set (FreeRTOS semantics; for
// foreign code such as the ESP32-S3 Wi-Fi blobs - rto5s code uses task notifications).
//
//   wait(bits, all, clear_on_exit, timeout)   thread    returns the bits when the condition held
//   set(bits) / set_from_isr(bits)            thread / kernel-aware ISR
//   clear(bits)                               any
//
// set() evaluates every waiter against the bits at that moment and wakes each one whose
// condition holds, in FIFO order; the bits that satisfied waiters with clear_on_exit are cleared
// after all of them saw the same value. O(waiters).
#pragma once

#include <contracts>
#include <cstdint>
#include <optional>

#include "rtos/config.hpp"
#include "rtos/kernel/thread.hpp"

namespace rtos {

template <class K>
class EventGroup {
public:
    static constexpr std::uint32_t valid_bits = 0x00FF'FFFF;

    explicit EventGroup(K& kernel) noexcept : kernel_(kernel) {}
    EventGroup(const EventGroup&) = delete;
    EventGroup& operator=(const EventGroup&) = delete;

    /// A blocked wait's request; lives on the waiter's stack.
    struct Request {
        std::uint32_t bits;
        bool all;
        bool clear_on_exit;
        std::uint32_t result = 0;  // the bits when the condition held
    };

    /// Phase 1: the bits (condition held, or no_wait: the current bits, condition not checked
    /// by the caller), nullopt = blocked; then K::wait_end(): Ok = `request.result` holds the bits.
    std::optional<std::uint32_t> wait_begin(Request& request, Tick timeout) noexcept {
        contract_assert(!K::in_isr());
        contract_assert(request.bits != 0 && (request.bits & ~valid_bits) == 0);
        typename K::Lock lock;
        const std::uint32_t now = bits_;
        if (satisfied(request, now)) {
            if (request.clear_on_exit) {
                bits_ &= ~request.bits;
            }
            return now;
        }
        if (timeout == no_wait) {
            return now;
        }
        kernel_.block_current_locked(waiters_, timeout, reinterpret_cast<std::uintptr_t>(&request));
        return std::nullopt;
    }

    /// The bits when the condition held, or the bits at the timeout (condition not met).
    std::uint32_t wait(std::uint32_t bits, bool all, bool clear_on_exit, Tick timeout = wait_forever) noexcept {
        Request request{.bits = bits, .all = all, .clear_on_exit = clear_on_exit};
        if (auto now = wait_begin(request, timeout)) {
            return *now;
        }
        if (kernel_.wait_end().result == WaitResult::Ok) {
            return request.result;
        }
        typename K::Lock lock;
        return bits_;
    }

    /// Returns the bits after the waiters it satisfied have taken theirs.
    std::uint32_t set(std::uint32_t bits) noexcept {
        contract_assert(!K::in_isr());
        return set_locked(bits);
    }

    std::uint32_t set_from_isr(std::uint32_t bits) noexcept {
        contract_assert(K::in_isr());
        contract_assert(K::may_lock());
        return set_locked(bits);
    }

    /// Returns the bits before clearing.
    std::uint32_t clear(std::uint32_t bits) noexcept {
        typename K::Lock lock;
        const std::uint32_t before = bits_;
        bits_ &= ~bits;
        return before;
    }

    [[nodiscard]] std::uint32_t bits() const noexcept {
        typename K::Lock lock;
        return bits_;
    }

private:
    static bool satisfied(const Request& r, std::uint32_t bits) noexcept {
        return r.all ? (bits & r.bits) == r.bits : (bits & r.bits) != 0;
    }

    std::uint32_t set_locked(std::uint32_t bits) noexcept {
        contract_assert((bits & ~valid_bits) == 0);
        typename K::Lock lock;
        bits_ |= bits;
        const std::uint32_t now = bits_;
        std::uint32_t to_clear = 0;
        kernel_.wake_if_locked(waiters_, [&](typename K::Thread& t) noexcept {
            auto& r = *reinterpret_cast<Request*>(t.wait_data);
            if (!satisfied(r, now)) {
                return false;
            }
            r.result = now;
            if (r.clear_on_exit) {
                to_clear |= r.bits;
            }
            return true;
        });
        bits_ &= ~to_clear;
        return bits_;
    }

    K& kernel_;
    typename K::WaitQueue waiters_{};
    std::uint32_t bits_ = 0;
};

}  // namespace rtos
