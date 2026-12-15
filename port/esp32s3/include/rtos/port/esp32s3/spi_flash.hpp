// SPDX-License-Identifier: MIT
//
// ESP32-S3 SPI flash for data: erase 4 KB sectors, program, read - through the ROM's SPI flash
// functions (SPI1), as rtos::storage::FlashMemory for FlashFs, Nvs and the PLC's program slots:
//
//   spi_flash::Region<0x80'0000, 1024 * 1024> region;   // 1 MB from the 8 MB mark
//   rtos::fs::FlashFs<decltype(region)> fs{region};
//
// The code runs from the same flash: while SPI1 talks to the chip the caches (instruction bus
// 0x42..., data bus 0x3C...) are suspended, and nothing may fetch from flash - not even an
// interrupt handler. The one function that runs then (src/spi_flash.cpp) lies in IRAM, masks
// every interrupt (PS.INTLEVEL 15), suspends both caches, waits until they are idle (the ROM does
// not: ESP_ROM_HAS_CACHE_SUSPEND_WAITI_BUG), calls the ROM and resumes them. Data goes through a
// bounce buffer on the stack: the caller's data may be a constant in flash. Interrupts therefore
// wait for one operation: a sector erase (tens of ms, up to 400 ms by the data sheets), or a
// program/read of up to bounce_bytes (64).
//
// The region is checked at compile time (whole sectors, below 16 MB); at run time every erase and
// program is checked against the firmware's own flash part (the boot image and the XIP pages,
// from the linker script, at the image base the boot selector started it from: boot.hpp) and
// refused if it touches it. So a region over both firmware slots writes the inactive one only. The ROM's chip size (g_rom_flashchip,
// which bounds its operations) is raised to the region's end when it is smaller.
//
// ESP-IDF v6.0: components/esp_rom/include/esp_rom_spiflash.h (functions, results, the legacy
// data with g_rom_flashchip), esp_rom/esp32s3/ld/esp32s3.rom.ld (addresses),
// spi_flash/cache_utils.c (spi_flash_disable_cache: suspend the external memory caches),
// esp_rom/patches/esp_rom_cache_esp32s2_esp32s3.c (the waits).
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

extern "C" char _rtos_xip_flash_offset[], _rtos_xip_pages[];  // linker script values (their addresses)
extern "C" std::uint32_t rtos_esp32s3_image_base;              // startup.cpp, boot.hpp

namespace rtos::port::esp32s3::spi_flash {

inline constexpr std::uint32_t sector_bytes = 4096;
inline constexpr std::uint32_t max_flash_bytes = 16u * 1024 * 1024;  // 24-bit addressing of the ROM functions
inline constexpr std::uint32_t bounce_bytes = 64;  // per operation: a quarter flash page, little stack

namespace detail {
enum class Op : std::uint8_t { Read, Write, Erase };
/// Runs one ROM operation with interrupts masked and the caches suspended (src/spi_flash.cpp).
int run(Op op, std::uint32_t address, std::uint32_t* words, std::uint32_t bytes) noexcept;

/// esp_rom_spiflash_chip_t inside the ROM's legacy data (rom_spiflash_legacy_data, a pointer at
/// 0x3FCEFFE4 in the ROM's .bss).
struct RomChip {
    std::uint32_t device_id, chip_size, block_size, sector_size, page_size, status_mask;
};
inline RomChip& rom_chip() noexcept { return **reinterpret_cast<RomChip* const*>(0x3FCE'FFE4); }

/// Flash the firmware itself occupies: boot image and XIP pages, image_begin() .. image_end()
/// (empty for a RAM-only image).
inline std::uint32_t image_begin() noexcept { return rtos_esp32s3_image_base; }
inline std::uint32_t image_end() noexcept {
    const auto offset = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(_rtos_xip_flash_offset));
    const auto pages = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(_rtos_xip_pages));
    return pages == 0 ? image_begin() : image_begin() + offset + pages * 0x10000;
}
/// The bytes address .. address + bytes - 1 touch the firmware's own flash.
inline bool touches_image(std::uint32_t address, std::uint32_t bytes) noexcept {
    return address < image_end() && address + bytes > image_begin();
}
}  // namespace detail

template <std::uint32_t Offset, std::uint32_t Bytes>
class Region {
    static_assert(Bytes > 0 && Offset % sector_bytes == 0 && Bytes % sector_bytes == 0, "whole 4 KB sectors");
    static_assert(Offset + Bytes <= max_flash_bytes && Offset + Bytes > Offset, "inside the first 16 MB");

public:
    static constexpr std::uint32_t offset = Offset;
    static constexpr std::uint32_t block_bytes = sector_bytes;
    static constexpr std::uint32_t block_count = Bytes / sector_bytes;
    static constexpr std::uint32_t program_bytes = 4;
    static_assert(256 % bounce_bytes == 0);

    /// False if the region overlaps the firmware's own flash part (erase and program refuse there).
    [[nodiscard]] static bool usable() noexcept { return !detail::touches_image(Offset, Bytes); }

    bool read(std::uint32_t block, std::uint32_t at, std::span<std::byte> out) noexcept {
        if (!fits(block, at, out.size())) {
            return false;
        }
        std::uint32_t address = Offset + block * block_bytes + at;
        std::size_t done = 0;
        while (done < out.size()) {
            // aligned words around the wanted bytes
            const std::uint32_t lead = address % 4;
            const std::uint32_t want = static_cast<std::uint32_t>(std::min<std::size_t>(out.size() - done, bounce_bytes - lead));
            const std::uint32_t span = (lead + want + 3) & ~3u;
            [[indeterminate]] std::array<std::uint32_t, bounce_bytes / 4> words;
            if (detail::run(detail::Op::Read, address - lead, words.data(), span) != 0) {
                return false;
            }
            std::memcpy(out.data() + done, reinterpret_cast<const std::byte*>(words.data()) + lead, want);
            done += want;
            address += want;
        }
        return true;
    }

    /// Program whole words (address and length multiples of 4) into erased flash.
    bool program(std::uint32_t block, std::uint32_t at, std::span<const std::byte> data) noexcept {
        if (!fits(block, at, data.size()) || at % program_bytes != 0 || data.size() % program_bytes != 0) {
            return false;
        }
        std::uint32_t address = Offset + block * block_bytes + at;
        if (detail::touches_image(address, static_cast<std::uint32_t>(data.size())) || !prepare()) {
            return false;
        }
        std::size_t done = 0;
        while (done < data.size()) {
            // never across a 256-byte flash page within one operation (bounce_bytes divides it)
            const std::uint32_t room = bounce_bytes - address % bounce_bytes;
            const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(data.size() - done, room));
            [[indeterminate]] std::array<std::uint32_t, bounce_bytes / 4> words;
            std::memcpy(words.data(), data.data() + done, n);
            if (detail::run(detail::Op::Write, address, words.data(), n) != 0) {
                return false;
            }
            done += n;
            address += n;
        }
        return true;
    }

    bool erase(std::uint32_t block) noexcept {
        if (block >= block_count || detail::touches_image(Offset + block * block_bytes, block_bytes) || !prepare()) {
            return false;
        }
        return detail::run(detail::Op::Erase, Offset + block * block_bytes, nullptr, 0) == 0;
    }

private:
    static bool prepare() noexcept {
        detail::RomChip& chip = detail::rom_chip();
        if (chip.chip_size < Offset + Bytes) {
            chip.chip_size = Offset + Bytes;  // bootloader_flash_update_size
        }
        return true;
    }
    static bool fits(std::uint32_t block, std::uint32_t at, std::size_t size) noexcept {
        return block < block_count && at + size <= block_bytes && prepare();
    }
};

}  // namespace rtos::port::esp32s3::spi_flash
