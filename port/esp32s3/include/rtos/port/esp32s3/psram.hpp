// SPDX-License-Identifier: MIT
//
// ESP32-S3 quad-SPI PSRAM (the AP Memory / ESP-PSRAM16H parts of the N16R2 / N8R2 modules) on the
// MSPI's CS1, mapped through the data cache:
//
//   using Ram = Psram<{.size_bytes = 2 * 1024 * 1024}>;
//   if (Ram::init()) { std::span<std::byte> big = Ram::bytes(); ... }
//
// init() brings the chip up as ESP-IDF's esp_psram_impl_ap_quad.c does, from IRAM with interrupts
// masked and both caches suspended (src/psram.cpp: SPI1 talks to the chip while nothing may
// fetch from flash): CS1 on its IO_MUX pad, WP/HD as the eFuses say (the ROM), SPI1 at 20 MHz
// (ESP-IDF's low-speed mode) for the SPI-mode commands - leave QPI, write and read back a word
// at 0, read the ID (twice: the 16 Mbit parts' first ID read is wrong), reset, enter QPI - then
// SPI1 back as it was, SPI0's PSRAM side for the cache (QPI, write 0x38, fast read 0xEB with 6
// dummy cycles, 24-bit addresses, CS setup/hold 1, CS1) at freq_mhz, and the MMU: the PSRAM's
// 64 KB pages at the top of the data bus (0x3C000000 + 32 MB - size), above the XIP pages. It
// returns false if the chip does not answer, reports less than size_bytes, or the XIP pages reach
// the window. On success it zeroes the RTOS_EXT_RAM objects (rtos/ext_ram.hpp: the linker script's
// .ext_ram.bss, at the top 2 MB of the data bus), or fails if they lie outside the mapped window.
//
// The cache writes back: data is in the PSRAM only after an eviction or a write-back; GDMA reads
// the PSRAM, not the cache (write back before a DMA, invalidate after a receive). Not here: octal
// PSRAM (R8 modules), timing tuning (only needed above 40 MHz), ECC, instructions from PSRAM.
//
// ESP-IDF v6.0: esp_psram/device/esp_psram_impl_ap_quad.c and esp_quad_psram_defs_ap.h (commands,
// ID fields, CS timing), esp_hal_mspi/esp32s3/include/hal/psram_ctrlr_ll.h and mspi_ll.h (SPI0
// registers, clock dividers), register/soc/spi_mem_reg.h, esp_hw_support/mspi_timing_tuning
// (core clock 80 MHz, low speed 20 MHz), esp_rom/esp32s3/ld/esp32s3.rom.ld (the ROM's SPI command
// functions), soc/ext_mem_defs.h (MMU entry: SOC_MMU_ACCESS_SPIRAM bit 15).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "rtos/port/esp32s3/xip.hpp"

extern "C" char _rtos_xip_pages[];  // linker script value (its address)
// RTOS_EXT_RAM objects (rtos/ext_ram.hpp), placed by the linker script in the PSRAM window
extern "C" char _rtos_ext_ram_bss_start[], _rtos_ext_ram_bss_end[];

namespace rtos::port::esp32s3 {

struct PsramConfig {
    std::uint32_t size_bytes = 2 * 1024 * 1024;  ///< at least this much, a multiple of 64 KB
    std::uint32_t freq_mhz = 40;                 ///< 80 MHz MSPI core clock / 2.. (no timing tuning)
};

namespace psram {

inline constexpr std::uint32_t core_mhz = 80;  // SPI_MEM_CORE_CLK_SEL 0 (reset value, not changed)
inline constexpr std::uint32_t low_speed_mhz = 20;
inline constexpr std::uint32_t mmu_spiram = 1u << 15;

/// SPI_MEM_CLOCK / SPI_MEM_SRAM_CLK for a divider of the core clock (mspi_timing_ll_set_*_clock).
[[nodiscard]] constexpr std::uint32_t clock_reg(std::uint32_t div) noexcept {
    return div == 1 ? 1u << 31 : (div - 1) << 16 | (div / 2 - 1) << 8 | (div - 1);
}

/// The 24-bit ID (9Fh): MFID [7:0], KGD [15:8] = 0x5D on a good die, EID[47:40] [23:16].
[[nodiscard]] constexpr bool id_valid(std::uint32_t id) noexcept { return ((id >> 8) & 0xFF) == 0x5D; }
/// The size the ID reports (esp_psram_impl_enable): density EID[47:45] 0/1/2 = 2/4/8 MB, the
/// 64 Mbit trial part (EID 0x26) 8 MB, Espressif's QEMU model 16/32 MB (EID 0x6A/0x8E); 0: unknown.
[[nodiscard]] constexpr std::uint32_t id_size(std::uint32_t id) noexcept {
    constexpr std::uint32_t mb = 1024 * 1024;
    const std::uint32_t eid = (id >> 16) & 0xFF;
    if (eid == 0x26) {
        return 8 * mb;
    }
    switch ((eid >> 5) & 7) {
        case 0: return 2 * mb;
        case 1: return 4 * mb;
        case 2: return 8 * mb;
        default: return eid == 0x6A ? 16 * mb : eid == 0x8E ? 32 * mb : 0;
    }
}

namespace detail {
/// The bring-up from IRAM (src/psram.cpp); the chip's ID, 0 if the write/read check failed.
std::uint32_t bring_up(std::uint32_t spi1_clock, std::uint32_t spi0_sram_clock, unsigned first_entry,
                       unsigned pages) noexcept;
}  // namespace detail
}  // namespace psram

template <PsramConfig Config>
class Psram {
    static_assert(Config.size_bytes > 0 && Config.size_bytes % xip::page_size == 0 &&
                      Config.size_bytes <= 16u * 1024 * 1024,
                  "PSRAM: whole 64 KB pages, at most 16 MB (half the data bus)");
    static_assert(Config.freq_mhz > 0 && Config.freq_mhz <= 40 && psram::core_mhz % Config.freq_mhz == 0,
                  "PSRAM: 80 MHz / n, at most 40 MHz without timing tuning");
    static constexpr unsigned pages = Config.size_bytes / xip::page_size;
    static constexpr unsigned first_entry = xip::mmu_entries - pages;

public:
    static constexpr std::uint32_t base = xip::dbus_base + first_entry * xip::page_size;
    static constexpr std::uint32_t size = Config.size_bytes;

    [[nodiscard]] static bool init() noexcept {
        const auto xip_pages = static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(_rtos_xip_pages));
        if (xip_pages > first_entry) {
            return false;
        }
        id_ = psram::detail::bring_up(psram::clock_reg(psram::core_mhz / psram::low_speed_mhz),
                                      psram::clock_reg(psram::core_mhz / Config.freq_mhz), first_entry, pages);
        if (id_ == 0 || psram::id_size(id_) < Config.size_bytes) {
            return false;
        }
        // the RTOS_EXT_RAM objects: inside the mapped window, zeroed (their .bss)
        const auto first = reinterpret_cast<std::uintptr_t>(_rtos_ext_ram_bss_start);
        const auto last = reinterpret_cast<std::uintptr_t>(_rtos_ext_ram_bss_end);
        if (last > first && (first < base || last > base + size)) {
            return false;
        }
        std::memset(_rtos_ext_ram_bss_start, 0, last - first);
        return true;
    }
    /// The chip's ID from init() (0: no answer).
    [[nodiscard]] static std::uint32_t id() noexcept { return id_; }
    [[nodiscard]] static std::span<std::byte> bytes() noexcept {
        return {reinterpret_cast<std::byte*>(base), size};
    }

private:
    static inline std::uint32_t id_ = 0;
};

}  // namespace rtos::port::esp32s3
