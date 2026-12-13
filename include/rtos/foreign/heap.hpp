// SPDX-License-Identifier: EUPL-1.2
//
// Bounded heap for foreign code that calls malloc/free (the ESP32-S3 Wi-Fi blobs).
//
// rto5s itself allocates nothing at run time. Foreign code that cannot be changed gets this
// heap: one static block of memory of a size fixed at build time, used by nothing else, with a
// high-water mark so the size can be measured and set to what the code really needs. When it is
// full, allocate() returns nullptr - exactly what the foreign code already handles for malloc.
//
// Boundary tags (every block knows its size and its predecessor's), first fit, splitting on
// allocation and merging with both neighbours on free: O(blocks) allocate, O(1) free. Not
// thread-safe by itself: the caller locks (the Wi-Fi adapter holds the kernel lock, so the heap
// is usable from kernel-aware interrupts).
#pragma once

#include <algorithm>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace rtos::foreign {

class Heap {
public:
    static constexpr std::size_t alignment = 8;
    static constexpr std::size_t header_bytes = 8;
    static constexpr std::size_t min_block = 16;  // header + the smallest payload

    struct Stats {
        std::size_t capacity;       // payload bytes of the empty heap
        std::size_t used;           // bytes in allocated blocks, headers included
        std::size_t high_water;     // the largest `used` ever
        std::size_t largest_free;   // the largest block allocate() could return now (payload)
        std::size_t allocations;    // live allocations
        std::size_t failures;       // allocate() calls that returned nullptr
    };

    /// `memory`: 8-byte aligned, at least 32 bytes, at most 2 GB.
    explicit Heap(std::span<std::byte> memory) noexcept {
        contract_assert(reinterpret_cast<std::uintptr_t>(memory.data()) % alignment == 0);
        contract_assert(memory.size() >= 2 * min_block);
        base_ = memory.data();
        const std::size_t total = memory.size() & ~(alignment - 1);
        // one free block, then the end marker (size 0, used)
        set(base_, static_cast<std::uint32_t>(total - header_bytes), 0, false);
        end_ = base_ + total - header_bytes;
        set(end_, 0, static_cast<std::uint32_t>(total - header_bytes), true);
        capacity_ = total - 2 * header_bytes;
    }

    Heap(const Heap&) = delete;
    Heap& operator=(const Heap&) = delete;

    [[nodiscard]] void* allocate(std::size_t bytes) noexcept {
        const std::size_t need = block_for(bytes);
        for (std::byte* b = base_; b != end_; b = next(b)) {
            if (!used(b) && size(b) >= need) {
                split(b, need);
                mark(b, true);
                used_ += size(b);
                high_water_ = std::max(high_water_, used_);
                ++allocations_;
                return b + header_bytes;
            }
        }
        ++failures_;
        return nullptr;
    }

    [[nodiscard]] void* allocate_zeroed(std::size_t count, std::size_t size) noexcept {
        if (size != 0 && count > static_cast<std::size_t>(-1) / size) {
            ++failures_;
            return nullptr;
        }
        void* p = allocate(count * size);
        if (p != nullptr) {
            std::memset(p, 0, count * size);
        }
        return p;
    }

    void free(void* p) noexcept {
        if (p == nullptr) {
            return;
        }
        std::byte* b = static_cast<std::byte*>(p) - header_bytes;
        contract_assert(owns(p) && used(b));
        used_ -= size(b);
        --allocations_;
        mark(b, false);
        if (!used(next(b))) {
            merge_with_next(b);
        }
        if (b != base_) {
            std::byte* prev = b - prev_size(b);
            if (!used(prev)) {
                merge_with_next(prev);
            }
        }
    }

    /// realloc semantics: nullptr allocates, 0 frees; the contents move if the block cannot grow
    /// in place; on failure the old block stays valid and nullptr is returned.
    [[nodiscard]] void* reallocate(void* p, std::size_t bytes) noexcept {
        if (p == nullptr) {
            return allocate(bytes);
        }
        if (bytes == 0) {
            free(p);
            return nullptr;
        }
        std::byte* b = static_cast<std::byte*>(p) - header_bytes;
        contract_assert(owns(p) && used(b));
        const std::size_t need = block_for(bytes);
        if (size(b) >= need) {
            return p;
        }
        std::byte* n = next(b);
        if (!used(n) && size(b) + size(n) >= need) {  // grow into the free successor
            used_ -= size(b);
            merge_with_next(b);
            split(b, need);
            used_ += size(b);
            high_water_ = std::max(high_water_, used_);
            return p;
        }
        void* q = allocate(bytes);
        if (q == nullptr) {
            return nullptr;
        }
        std::memcpy(q, p, size(b) - header_bytes);
        free(p);
        return q;
    }

    [[nodiscard]] bool owns(const void* p) const noexcept {
        const auto* q = static_cast<const std::byte*>(p);
        return q >= base_ + header_bytes && q < end_;
    }

    [[nodiscard]] Stats stats() const noexcept {
        std::size_t largest = 0;
        for (std::byte* b = base_; b != end_; b = next(b)) {
            if (!used(b)) {
                largest = std::max(largest, size(b) - header_bytes);
            }
        }
        return {capacity_, used_, high_water_, largest, allocations_, failures_};
    }

private:
    // header: [0] size | used bit, [1] size of the previous block (0 for the first)
    static std::uint32_t* h(std::byte* b) noexcept { return reinterpret_cast<std::uint32_t*>(b); }
    static std::size_t size(std::byte* b) noexcept { return h(b)[0] & ~std::uint32_t{1}; }
    static bool used(std::byte* b) noexcept { return (h(b)[0] & 1) != 0; }
    static std::size_t prev_size(std::byte* b) noexcept { return h(b)[1]; }
    static std::byte* next(std::byte* b) noexcept { return b + size(b); }
    static void mark(std::byte* b, bool u) noexcept { h(b)[0] = (h(b)[0] & ~std::uint32_t{1}) | (u ? 1 : 0); }
    static void set(std::byte* b, std::uint32_t sz, std::uint32_t prev, bool u) noexcept {
        h(b)[0] = sz | (u ? 1 : 0);
        h(b)[1] = prev;
    }

    static std::size_t block_for(std::size_t bytes) noexcept {
        const std::size_t payload = (std::max<std::size_t>(bytes, 1) + alignment - 1) & ~(alignment - 1);
        return std::max(payload + header_bytes, min_block);
    }

    /// Cut a free block `b` down to `need` bytes if the rest makes a block.
    void split(std::byte* b, std::size_t need) noexcept {
        const std::size_t rest = size(b) - need;
        if (rest < min_block) {
            return;
        }
        const bool u = used(b);
        set(b, static_cast<std::uint32_t>(need), static_cast<std::uint32_t>(prev_size(b)), u);
        std::byte* r = b + need;
        set(r, static_cast<std::uint32_t>(rest), static_cast<std::uint32_t>(need), false);
        h(next(r))[1] = static_cast<std::uint32_t>(rest);
        if (!used(next(r))) {
            merge_with_next(r);
        }
    }

    /// Join `b` and its (free) successor; `b` keeps its used bit.
    static void merge_with_next(std::byte* b) noexcept {
        std::byte* n = next(b);
        const bool u = used(b);
        set(b, static_cast<std::uint32_t>(size(b) + size(n)), static_cast<std::uint32_t>(prev_size(b)), u);
        h(next(b))[1] = static_cast<std::uint32_t>(size(b));
    }

    std::byte* base_ = nullptr;
    std::byte* end_ = nullptr;
    std::size_t capacity_ = 0;
    std::size_t used_ = 0;
    std::size_t high_water_ = 0;
    std::size_t allocations_ = 0;
    std::size_t failures_ = 0;
};

}  // namespace rtos::foreign
