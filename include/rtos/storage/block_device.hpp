// SPDX-License-Identifier: EUPL-1.2
//
// A device of 512-byte blocks: an SD card (SdCard), internal flash (FlashDisk), a RAM disk. The
// file systems (rtos::fs::Fat) run on any of them.
//
//   d.read(block, span)   whole blocks into the span (its size a multiple of 512)
//   d.write(block, span)  whole blocks from the span
//   d.blocks()            the capacity in blocks
//   d.flush()             optional: a write-back cache out to the medium (FlashDisk)
//   D::dma_reachable(p, n)  optional, static: the device's DMA reaches [p, p + n) - buffers it
//                           does not reach are copied through one that it does
#pragma once

#include <concepts>
#include <cstdint>
#include <span>

#include "rtos/storage/sd_card.hpp"

namespace rtos::storage {

template <class D>
concept BlockDevice = requires(D& d, std::uint64_t block, std::span<std::byte> in, std::span<const std::byte> out) {
    { d.read(block, in) } noexcept -> std::same_as<SdStatus>;
    { d.write(block, out) } noexcept -> std::same_as<SdStatus>;
    { d.blocks() } noexcept -> std::convertible_to<std::uint64_t>;
};

}  // namespace rtos::storage
