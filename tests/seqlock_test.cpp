// SPDX-License-Identifier: MIT
//
// rtos::Seqlock and rtos::SpinLock (include/rtos/sync): data shared between cores.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <thread>

#include "rtos/sync/seqlock.hpp"
#include "rtos/sync/spinlock.hpp"

namespace {

struct Image {
    std::uint32_t counter;
    std::uint16_t registers[13];  // not a multiple of 4 bytes: the last word is partial
    float value;
};

}  // namespace

TEST(Seqlock, WriteThenRead) {
    rtos::Seqlock<Image> s;
    EXPECT_EQ(s.version(), 0u);
    EXPECT_EQ(s.read().counter, 0u);
    Image img{};
    img.counter = 7;
    img.registers[12] = 0xBEEF;
    img.value = 1.5f;
    s.write(img);
    const Image r = s.read();
    EXPECT_EQ(r.counter, 7u);
    EXPECT_EQ(r.registers[12], 0xBEEF);
    EXPECT_EQ(r.value, 1.5f);
    EXPECT_EQ(s.version(), 1u);
}

// A writer on one thread, a reader on another: every snapshot is one whole write (all fields
// derived from the same counter), and the counters the reader sees never go backwards.
TEST(Seqlock, ConcurrentReaderSeesWholeWritesOnly) {
    rtos::Seqlock<Image> s;
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        Image img{};
        for (std::uint32_t n = 1; !stop.load(std::memory_order_relaxed); ++n) {
            img.counter = n;
            for (std::uint16_t i = 0; i < 13; ++i) {
                img.registers[i] = static_cast<std::uint16_t>(n * 31 + i);
            }
            img.value = static_cast<float>(n % 1000);
            s.write(img);
        }
    });
    std::uint32_t last = 0, torn = 0, backwards = 0;
    for (int i = 0; i < 20'000; ++i) {
        const Image r = s.read();
        for (std::uint16_t k = 0; k < 13; ++k) {
            if (r.counter != 0 && r.registers[k] != static_cast<std::uint16_t>(r.counter * 31 + k)) {
                ++torn;
            }
        }
        if (r.counter != 0 && r.value != static_cast<float>(r.counter % 1000)) {
            ++torn;
        }
        if (r.counter < last) {
            ++backwards;
        }
        last = r.counter;
    }
    stop = true;
    writer.join();
    EXPECT_EQ(torn, 0u);
    EXPECT_EQ(backwards, 0u);
    EXPECT_GT(last, 0u);
}

// A write in progress (odd sequence) makes try_read() give up instead of returning a mix.
TEST(Seqlock, TryReadRefusesDuringWrite) {
    rtos::Seqlock<std::uint32_t> s;
    s.write(1);
    EXPECT_EQ(s.try_read(), 1u);
    // the writer's first step without the rest: what a reader on the other core sees mid-write
    auto& seq = *reinterpret_cast<std::atomic<std::uint32_t>*>(&s);
    seq.store(seq.load() + 1);
    EXPECT_FALSE(s.try_read().has_value());
}

// Two writers of one area (AMP: both cores) under rtos::SpinLock: no increment is lost.
TEST(SpinLock, ExcludesTheOtherWriter) {
    rtos::SpinLock lock;
    std::uint64_t shared = 0;  // two words: a torn read-modify-write would lose counts
    const auto work = [&] {
        for (int i = 0; i < 100'000; ++i) {
            lock.lock();
            shared = shared + 1;
            lock.unlock();
        }
    };
    std::thread a(work), b(work);
    a.join();
    b.join();
    EXPECT_EQ(shared, 200'000u);
    EXPECT_TRUE(lock.try_lock());
    EXPECT_FALSE(lock.try_lock());
    lock.unlock();
}
