// SPDX-License-Identifier: MIT
//
// Spin lock for data that more than one core writes (AMP: a shared area with two writers; later
// SMP: the kernel's own lock across cores). A plain std::atomic exchange: LDREX/STREX on
// Cortex-M, S32C1I on the Xtensa LX7. It only excludes the other core: a thread that holds it must
// not be interrupted by a handler on its own core that takes it too, so such a pair masks those
// interrupts around the critical section (Port::lock()) before it locks. Hold it for a few
// instructions only, never across a blocking call.
// One writer per area needs no lock at all: rtos::Seqlock.
#pragma once

#include <atomic>

namespace rtos {

class SpinLock {
public:
    constexpr SpinLock() noexcept = default;
    SpinLock(const SpinLock&) = delete;
    SpinLock& operator=(const SpinLock&) = delete;

    void lock() noexcept {
        for (;;) {
            if (!locked_.exchange(true, std::memory_order_acquire)) {
                return;
            }
            while (locked_.load(std::memory_order_relaxed)) {  // read-only wait: no bus locking
            }
        }
    }
    [[nodiscard]] bool try_lock() noexcept { return !locked_.exchange(true, std::memory_order_acquire); }
    void unlock() noexcept { locked_.store(false, std::memory_order_release); }

private:
    std::atomic<bool> locked_{false};
};

}  // namespace rtos
