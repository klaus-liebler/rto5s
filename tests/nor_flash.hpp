// SPDX-License-Identifier: MIT
// A simulated NOR flash (rtos::storage::FlashMemory) for the tests of the flash stores.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <span>
#include <vector>

namespace test {

/// NOR flash: erased = 0xFF, each program unit programmable once after an erase; power can fail
/// after a number of operations (erase or program unit), then nothing more reaches the flash.
template <std::uint32_t BlockBytes, std::uint32_t Blocks, std::uint32_t ProgramBytes>
struct Nor {
    static constexpr std::uint32_t block_bytes = BlockBytes;
    static constexpr std::uint32_t block_count = Blocks;
    static constexpr std::uint32_t program_bytes = ProgramBytes;

    std::vector<std::uint8_t> cells = std::vector<std::uint8_t>(std::size_t{Blocks} * BlockBytes, 0xFF);
    std::vector<bool> programmed = std::vector<bool>(std::size_t{Blocks} * BlockBytes / ProgramBytes, false);
    long ops_left = -1;  ///< >= 0: power fails after this many operations
    long ops = 0;
    long fail_read = -1;   ///< >= 0: this read (counted from now) fails, once
    long fail_write = -1;  ///< >= 0: this erase or program unit fails, once (the unit stays as it was)
    int faults = 0;        ///< failures injected so far
    int double_programs = 0;
    std::vector<int> erases = std::vector<int>(Blocks, 0);

    int total_erases() const { return std::accumulate(erases.begin(), erases.end(), 0); }

    bool fault(long& countdown) noexcept {
        if (countdown < 0 || countdown-- != 0) return false;
        ++faults;
        return true;
    }
    bool power() noexcept {
        ++ops;
        if (fault(fail_write)) return false;
        if (ops_left == 0) return false;
        if (ops_left > 0) --ops_left;
        return true;
    }
    bool read(std::uint32_t block, std::uint32_t offset, std::span<std::byte> out) noexcept {
        if (block >= Blocks || offset + out.size() > BlockBytes || fault(fail_read)) return false;
        std::memcpy(out.data(), &cells[std::size_t{block} * BlockBytes + offset], out.size());
        return true;
    }
    bool program(std::uint32_t block, std::uint32_t offset, std::span<const std::byte> data) noexcept {
        if (block >= Blocks || offset % ProgramBytes != 0 || data.size() % ProgramBytes != 0 || offset + data.size() > BlockBytes) {
            return false;
        }
        for (std::size_t q = 0; q < data.size(); q += ProgramBytes) {
            if (!power()) return false;
            const std::size_t at = std::size_t{block} * BlockBytes + offset + q;
            if (programmed[at / ProgramBytes]) {
                ++double_programs;
                return false;
            }
            programmed[at / ProgramBytes] = true;
            std::memcpy(&cells[at], data.data() + q, ProgramBytes);
        }
        return true;
    }
    bool erase(std::uint32_t block) noexcept {
        if (block >= Blocks || !power()) return false;
        ++erases[block];
        std::fill_n(&cells[std::size_t{block} * BlockBytes], BlockBytes, std::uint8_t{0xFF});
        std::fill_n(programmed.begin() + block * (BlockBytes / ProgramBytes), BlockBytes / ProgramBytes, false);
        return true;
    }
};

}  // namespace test
