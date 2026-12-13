// SPDX-License-Identifier: EUPL-1.2
//
// ESP32-S3 execute-in-place: code (.flash.text, instruction bus 0x42000000) and constant data
// (.flash.rodata, data bus 0x3C000000) stay in the SPI flash and are read through the caches. The
// MMU has 512 entries of 64 KB; entry i maps the virtual page i of BOTH buses (0x42000000 + i*64K
// and 0x3C000000 + i*64K) to one flash page. The linker script therefore lays the code and the
// constant data out in one linear range of pages - code from page 0, constant data from the first
// page after the code - and the start-up maps page i to flash page xip_flash_offset/64K + i.
//
// Registers and sequence: ESP-IDF v6.0 soc/esp32s3/include/soc/ext_mem_defs.h (MMU entry format,
// DR_REG_MMU_TABLE in soc.h), register/soc/extmem_reg.h (bus shut bits), hal/cache_ll.h
// (cache_ll_l1_enable_bus: on the ESP32-S3 core 0's data bus is DCACHE_SHUT_CORE1_BUS - the
// register names are swapped), bootloader_utility.c set_cache_and_start_app (disable caches, unmap
// all, map, enable buses, enable caches); the cache functions are the ROM's (esp32s3.rom.ld).
#pragma once

#include <cstdint>

namespace rtos::port::esp32s3::xip {

inline constexpr std::uint32_t page_size = 0x10000;
inline constexpr unsigned mmu_entries = 512;
inline constexpr std::uint32_t ibus_base = 0x4200'0000;
inline constexpr std::uint32_t dbus_base = 0x3C00'0000;

namespace reg {
inline constexpr std::uintptr_t mmu_table = 0x600C'5000;
inline constexpr std::uintptr_t extmem = 0x600C'4000;
inline constexpr std::uintptr_t dcache_ctrl1 = extmem + 0x04;
inline constexpr std::uintptr_t icache_ctrl1 = extmem + 0x64;
}  // namespace reg

namespace field {
inline constexpr std::uint32_t mmu_invalid = 1u << 14;  // SOC_MMU_INVALID
inline constexpr std::uint32_t mmu_flash = 0;           // SOC_MMU_ACCESS_FLASH (SPIRAM: bit 15)
inline constexpr std::uint32_t mmu_page_mask = 0x3FFF;  // SOC_MMU_VALID_VAL_MASK
inline constexpr std::uint32_t icache_shut_core0_bus = 1u << 0;
inline constexpr std::uint32_t dcache_shut_core1_bus = 1u << 1;  // core 0's data bus (cache_ll.h)
}  // namespace field

/// MMU entry that maps one virtual page to flash page `flash_page`.
[[nodiscard]] constexpr std::uint32_t mmu_flash_entry(std::uint32_t flash_page) noexcept {
    return (flash_page & field::mmu_page_mask) | field::mmu_flash;
}

/// Index of the MMU entry that maps `vaddr` (instruction or data bus).
[[nodiscard]] constexpr unsigned mmu_index(std::uint32_t vaddr) noexcept {
    return static_cast<unsigned>((vaddr & 0x01FF'FFFF) / page_size);
}

/// Pages needed for a layout that ends `end_offset` bytes after page 0.
[[nodiscard]] constexpr std::uint32_t pages_for(std::uint32_t end_offset) noexcept {
    return (end_offset + page_size - 1) / page_size;
}

}  // namespace rtos::port::esp32s3::xip
