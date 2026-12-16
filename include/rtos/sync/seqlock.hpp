// SPDX-License-Identifier: MIT
//
// Sequence lock: one writer publishes a value of T, any number of readers take consistent
// snapshots, nobody blocks anybody. The writer never waits; a reader repeats its copy while a
// write is in progress (bounded by the writer's copy time), so it never sees half of one write and
// half of another. Made for a process image shared between cores (AMP: the control core writes
// its inputs and measured values, the network core's OPC UA / Modbus servers read them - and the
// other direction for set points, one Seqlock per direction), and between an interrupt and threads
// on one core.
//
// The value lives in 32-bit atomics (relaxed copies between the sequence's acquire/release), so
// readers and the writer never race in the C++ sense. T: trivially copyable.
// One writer only: two writers need a lock around write() (rtos::SpinLock).
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <type_traits>

namespace rtos {

template <class T>
class Seqlock {
    static_assert(std::is_trivially_copyable_v<T>);
    static constexpr std::size_t words = (sizeof(T) + 3) / 4;

public:
    constexpr Seqlock() noexcept = default;

    /// Writer side: publish `value`.
    void write(const T& value) noexcept {
        std::array<std::uint32_t, words> w{};
        std::memcpy(w.data(), &value, sizeof(T));
        const std::uint32_t s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1, std::memory_order_relaxed);  // odd: a write is in progress
        std::atomic_thread_fence(std::memory_order_release);
        for (std::size_t i = 0; i < words; ++i) {
            data_[i].store(w[i], std::memory_order_relaxed);
        }
        seq_.store(s + 2, std::memory_order_release);
    }

    /// Reader side, one attempt: the value, or nothing if a write overlapped.
    [[nodiscard]] std::optional<T> try_read() const noexcept {
        const std::uint32_t s1 = seq_.load(std::memory_order_acquire);
        if ((s1 & 1) != 0) {
            return std::nullopt;
        }
        std::array<std::uint32_t, words> w;
        for (std::size_t i = 0; i < words; ++i) {
            w[i] = data_[i].load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (seq_.load(std::memory_order_relaxed) != s1) {
            return std::nullopt;
        }
        T value;
        std::memcpy(&value, w.data(), sizeof(T));
        return value;
    }

    /// Reader side: a consistent snapshot (repeats while writes overlap).
    [[nodiscard]] T read() const noexcept {
        for (;;) {
            if (const auto v = try_read()) {
                return *v;
            }
        }
    }

    /// Number of completed writes (changes with every write; readers can poll it cheaply).
    [[nodiscard]] std::uint32_t version() const noexcept { return seq_.load(std::memory_order_acquire) / 2; }

private:
    std::atomic<std::uint32_t> seq_{0};
    std::array<std::atomic<std::uint32_t>, words> data_{};
};

}  // namespace rtos
