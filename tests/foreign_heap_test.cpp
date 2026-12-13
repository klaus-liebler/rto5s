// SPDX-License-Identifier: EUPL-1.2
//
// Host tests for the bounded heap of foreign code (include/rtos/foreign/heap.hpp).
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

#include "rtos/foreign/heap.hpp"

namespace {

using rtos::foreign::Heap;

struct HeapTest : ::testing::Test {
    alignas(8) std::array<std::byte, 1024> memory{};
    Heap heap{memory};
};

TEST_F(HeapTest, AllocateFreeAndMergeBackToOneBlock) {
    const auto empty = heap.stats();
    EXPECT_EQ(empty.capacity, 1024u - 16u);
    EXPECT_EQ(empty.largest_free, empty.capacity);
    void* a = heap.allocate(10);
    void* b = heap.allocate(100);
    void* c = heap.allocate(1);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(a) % 8, 0u);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(b) % 8, 0u);
    EXPECT_EQ(heap.stats().allocations, 3u);
    heap.free(b);  // middle: no neighbour free
    heap.free(a);  // merges with b's block
    heap.free(c);  // merges with both sides and the tail
    const auto s = heap.stats();
    EXPECT_EQ(s.used, 0u);
    EXPECT_EQ(s.allocations, 0u);
    EXPECT_EQ(s.largest_free, empty.capacity);
    EXPECT_EQ(s.high_water, 24u + 112u + 16u);  // payload rounded to 8, plus the 8-byte header
}

TEST_F(HeapTest, FullHeapReturnsNullAndCounts) {
    void* a = heap.allocate(900);
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(heap.allocate(200), nullptr);
    EXPECT_EQ(heap.stats().failures, 1u);
    heap.free(a);
    EXPECT_NE(heap.allocate(1000), nullptr);
}

TEST_F(HeapTest, CallocZeroesAndRejectsOverflow) {
    auto* p = static_cast<unsigned char*>(heap.allocate(64));
    std::memset(p, 0xAB, 64);
    heap.free(p);
    auto* q = static_cast<unsigned char*>(heap.allocate_zeroed(8, 8));
    ASSERT_NE(q, nullptr);
    for (int i = 0; i < 64; ++i) {
        EXPECT_EQ(q[i], 0);
    }
    EXPECT_EQ(heap.allocate_zeroed(static_cast<std::size_t>(-1) / 2, 4), nullptr);
}

TEST_F(HeapTest, ReallocateGrowsInPlaceOrMovesAndKeepsTheContents) {
    auto* a = static_cast<char*>(heap.allocate(16));
    std::memcpy(a, "0123456789abcdef", 16);
    auto* a2 = static_cast<char*>(heap.reallocate(a, 64));  // the successor is free: in place
    EXPECT_EQ(a2, a);
    void* blocker = heap.allocate(16);
    auto* a3 = static_cast<char*>(heap.reallocate(a2, 200));  // blocked: moves
    ASSERT_NE(a3, nullptr);
    EXPECT_NE(a3, a2);
    EXPECT_EQ(std::memcmp(a3, "0123456789abcdef", 16), 0);
    EXPECT_EQ(heap.reallocate(a3, 5000), nullptr);  // fails, a3 stays valid
    EXPECT_EQ(std::memcmp(a3, "0123456789abcdef", 16), 0);
    EXPECT_EQ(heap.reallocate(a3, 0), nullptr);  // frees
    heap.free(blocker);
    EXPECT_EQ(heap.stats().used, 0u);
    EXPECT_EQ(heap.stats().largest_free, heap.stats().capacity);
}

TEST_F(HeapTest, RandomWorkloadKeepsTheBlockListConsistent) {
    std::mt19937 rng(42);
    std::vector<std::pair<unsigned char*, std::size_t>> live;
    for (int step = 0; step < 20000; ++step) {
        if (live.empty() || rng() % 3 != 0) {
            const std::size_t n = 1 + rng() % 120;
            auto* p = static_cast<unsigned char*>(heap.allocate(n));
            if (p != nullptr) {
                std::memset(p, static_cast<int>(n & 0xFF), n);
                live.emplace_back(p, n);
            }
        } else {
            const std::size_t i = rng() % live.size();
            auto [p, n] = live[i];
            for (std::size_t j = 0; j < n; ++j) {
                ASSERT_EQ(p[j], static_cast<unsigned char>(n & 0xFF));  // nothing overwrote it
            }
            heap.free(p);
            live[i] = live.back();
            live.pop_back();
        }
    }
    for (auto [p, n] : live) {
        heap.free(p);
    }
    EXPECT_EQ(heap.stats().used, 0u);
    EXPECT_EQ(heap.stats().largest_free, heap.stats().capacity);
}

}  // namespace
