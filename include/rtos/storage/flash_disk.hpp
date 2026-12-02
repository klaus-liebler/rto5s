// SPDX-License-Identifier: MIT
//
// A disk of 512-byte blocks on raw NOR flash (FlashMemory: the STM32H5's 8 KB sectors), for FileX
// where there is no SD card (FileXMedia<FlashDisk<Region>>):
//
//   FlashDisk<Region> disk{region};
//   FileXMedia<FlashDisk<Region>> volume{disk};
//   if (volume.open() != FX_SUCCESS) { volume.format_fat("FLASH", 2); volume.open(); }
//
// One erase block is cached in RAM (write-back): writes to it collect there, and flush() - FileX's
// FX_DRIVER_FLUSH, fx_media_flush() - or a write to another erase block puts it into the flash.
// That erases the block only if a changed program unit (16 bytes on the H5) is no longer erased in
// the flash: a unit can be programmed once per erase (H5 ECC), but data appended into erased space
// costs no erase. An erase rewrites the whole block: power lost in between loses that block's
// content (FAT has no journal) - a disk for a test rig or for data that can be written again,
// not a replacement for littlefs where power fails.
//
// The cache is one erase block: 8 KB on the STM32H5; the STM32H7's 128 KB sectors do not fit.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

#include "rtos/storage/flash_memory.hpp"
#include "rtos/storage/sd_card.hpp"

namespace rtos::storage {

template <FlashMemory F>
class FlashDisk {
    static_assert(F::block_bytes % sd_block_size == 0, "erase blocks of whole 512-byte disk blocks");
    static_assert(F::block_bytes <= 16 * 1024, "the RAM cache is one erase block: small sectors only");
    static_assert(F::block_bytes % F::program_bytes == 0 && F::program_bytes <= 64);

public:
    static constexpr std::uint32_t blocks_per_erase = F::block_bytes / sd_block_size;

    explicit FlashDisk(F& flash) noexcept : flash_(flash) {}
    FlashDisk(const FlashDisk&) = delete;
    FlashDisk& operator=(const FlashDisk&) = delete;

    [[nodiscard]] std::uint64_t blocks() const noexcept {
        return static_cast<std::uint64_t>(F::block_count) * blocks_per_erase;
    }

    SdStatus read(std::uint64_t block, std::span<std::byte> out) noexcept {
        if (!fits(block, out.size())) {
            return SdStatus::CardError;
        }
        for (std::size_t i = 0; i < out.size() / sd_block_size; ++i) {
            const auto [erase, offset] = locate(block + i);
            const std::span<std::byte> part = out.subspan(i * sd_block_size, sd_block_size);
            if (cached_ == erase) {
                std::memcpy(part.data(), cache_.data() + offset, sd_block_size);
            } else if (!flash_.read(erase, offset, part)) {
                return SdStatus::CardError;
            }
        }
        return SdStatus::Ok;
    }

    SdStatus write(std::uint64_t block, std::span<const std::byte> in) noexcept {
        if (!fits(block, in.size())) {
            return SdStatus::CardError;
        }
        for (std::size_t i = 0; i < in.size() / sd_block_size; ++i) {
            const auto [erase, offset] = locate(block + i);
            if (cached_ != erase) {
                if (const SdStatus s = flush(); s != SdStatus::Ok) {
                    return s;
                }
                if (!flash_.read(erase, 0, cache_)) {
                    return SdStatus::CardError;
                }
                cached_ = erase;
            }
            const std::byte* from = in.data() + i * sd_block_size;
            if (std::memcmp(cache_.data() + offset, from, sd_block_size) != 0) {
                std::memcpy(cache_.data() + offset, from, sd_block_size);
                dirty_ = true;
            }
        }
        return SdStatus::Ok;
    }

    /// The cached erase block into the flash (erased first only where it has to be).
    SdStatus flush() noexcept {
        if (!dirty_ || !cached_) {
            return SdStatus::Ok;
        }
        const std::uint32_t erase = *cached_;
        bool needs_erase = false;
        for (std::uint32_t at = 0; at < F::block_bytes && !needs_erase; at += F::program_bytes) {
            std::array<std::byte, F::program_bytes> old{};
            if (!flash_.read(erase, at, old)) {
                return SdStatus::CardError;
            }
            needs_erase = std::memcmp(old.data(), cache_.data() + at, F::program_bytes) != 0 && !erased(old);
        }
        if (needs_erase) {
            ++erases_;
            if (!flash_.erase(erase)) {
                return SdStatus::CardError;
            }
        }
        for (std::uint32_t at = 0; at < F::block_bytes; at += F::program_bytes) {
            const std::span<const std::byte> unit(cache_.data() + at, F::program_bytes);
            if (erased(unit)) {
                continue;  // the flash is 0xFF there (just erased, or unchanged and erased)
            }
            if (!needs_erase) {
                std::array<std::byte, F::program_bytes> old{};
                if (!flash_.read(erase, at, old)) {
                    return SdStatus::CardError;
                }
                if (std::memcmp(old.data(), unit.data(), F::program_bytes) == 0) {
                    continue;  // unchanged
                }
            }
            if (!flash_.program(erase, at, unit)) {
                return SdStatus::CardError;
            }
        }
        dirty_ = false;
        return SdStatus::Ok;
    }

    /// Erase operations so far (wear, tests).
    [[nodiscard]] std::uint32_t erases() const noexcept { return erases_; }

private:
    struct Place {
        std::uint32_t erase;
        std::uint32_t offset;
    };
    [[nodiscard]] static constexpr Place locate(std::uint64_t block) noexcept {
        return {static_cast<std::uint32_t>(block / blocks_per_erase),
                static_cast<std::uint32_t>((block % blocks_per_erase) * sd_block_size)};
    }
    [[nodiscard]] bool fits(std::uint64_t block, std::size_t bytes) const noexcept {
        return bytes % sd_block_size == 0 && block + bytes / sd_block_size <= blocks();
    }
    [[nodiscard]] static bool erased(std::span<const std::byte> unit) noexcept {
        return std::ranges::all_of(unit, [](std::byte b) { return b == std::byte{0xFF}; });
    }

    F& flash_;
    std::optional<std::uint32_t> cached_;
    bool dirty_ = false;
    std::uint32_t erases_ = 0;
    alignas(16) std::array<std::byte, F::block_bytes> cache_{};
};

}  // namespace rtos::storage
