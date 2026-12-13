// SPDX-License-Identifier: EUPL-1.2
//
// Recursive mutex for foreign code that brings its own locking (the ESP32-S3 Wi-Fi blobs).
//
// rto5s code does not use mutexes: threads that share data get the same preemption threshold
// (docs/kernel.md). Foreign code locks at run time, recursively and around long sections; it
// gets this object, nothing more: no priority inheritance (give the foreign threads one
// threshold, then they cannot invert each other).
//
//   lock(timeout)    thread    blocks while another thread owns it; the owner may lock again
//   unlock()         thread    the owner only; the last unlock hands it to the first waiter
//
// Waiters are served FIFO and the mutex is handed over directly: a woken thread owns it.
#pragma once

#include <contracts>
#include <cstdint>
#include <optional>

#include "rtos/config.hpp"
#include "rtos/kernel/thread.hpp"

namespace rtos {

template <class K>
class RecursiveMutex {
public:
    explicit RecursiveMutex(K& kernel) noexcept : kernel_(kernel) {}
    RecursiveMutex(const RecursiveMutex&) = delete;
    RecursiveMutex& operator=(const RecursiveMutex&) = delete;

    /// Phase 1: true = owned, false = owned by another thread (only with no_wait), nullopt =
    /// blocked; then K::wait_end() (Ok = owned).
    std::optional<bool> lock_begin(Tick timeout) noexcept {
        contract_assert(!K::in_isr());
        typename K::Lock lock;
        auto* self = kernel_.current();
        if (owner_ == nullptr) {
            owner_ = self;
            depth_ = 1;
            return true;
        }
        if (owner_ == self) {
            ++depth_;
            return true;
        }
        if (timeout == no_wait) {
            return false;
        }
        kernel_.block_current_locked(waiters_, timeout);
        return std::nullopt;
    }

    bool lock(Tick timeout = wait_forever) noexcept {
        if (auto owned = lock_begin(timeout)) {
            return *owned;
        }
        return kernel_.wait_end().result == WaitResult::Ok;
    }

    bool try_lock() noexcept { return lock(no_wait); }

    /// Returns false if the caller does not own the mutex (nothing changes then).
    bool unlock() noexcept {
        contract_assert(!K::in_isr());
        typename K::Lock lock;
        if (owner_ != kernel_.current()) {
            return false;
        }
        if (--depth_ == 0) {
            owner_ = kernel_.wake_one_locked(waiters_);
            depth_ = owner_ != nullptr ? 1 : 0;
        }
        return true;
    }

    [[nodiscard]] bool owned_by_current() const noexcept {
        typename K::Lock lock;
        return owner_ != nullptr && owner_ == kernel_.current();
    }

private:
    K& kernel_;
    typename K::WaitQueue waiters_{};
    typename K::Thread* owner_ = nullptr;
    std::uint32_t depth_ = 0;
};

}  // namespace rtos
