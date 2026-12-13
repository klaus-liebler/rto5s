// SPDX-License-Identifier: MIT
//
// ESP32-S3 SPI flash access through the ROM (rtos/port/esp32s3/spi_flash.hpp): the one function
// that runs while the caches are suspended, so it and everything it calls lie in IRAM or ROM.
#include "rtos/port/esp32s3/spi_flash.hpp"

#include <cstdint>

extern "C" {
// ESP-IDF v6.0 components/esp_rom/esp32s3/ld/esp32s3.rom.ld, esp_rom/include/esp_rom_spiflash.h
// (0 = ESP_ROM_SPIFLASH_RESULT_OK), esp32s3/rom/cache.h
int esp_rom_spiflash_erase_sector(std::uint32_t sector) noexcept;
int esp_rom_spiflash_write(std::uint32_t dest, const std::uint32_t* src, std::int32_t len) noexcept;
int esp_rom_spiflash_read(std::uint32_t src, std::uint32_t* dest, std::int32_t len) noexcept;
std::uint32_t rom_Cache_Suspend_ICache() noexcept;
std::uint32_t rom_Cache_Suspend_DCache() noexcept;
void Cache_Resume_ICache(std::uint32_t autoload) noexcept;
void Cache_Resume_DCache(std::uint32_t autoload) noexcept;
}

namespace rtos::port::esp32s3::spi_flash::detail {

namespace {
// EXTMEM_CACHE_STATE_REG (extmem_reg.h): ICACHE_STATE [11:0], DCACHE_STATE [23:12]; 1 = idle
constexpr std::uintptr_t cache_state = 0x600C'4130;
}  // namespace

// The ROM's Cache_Suspend_*Cache do not wait until the cache is idle (ESP-IDF
// ESP_ROM_HAS_CACHE_SUSPEND_WAITI_BUG; esp_rom_cache_esp32s2_esp32s3.c waits): this does.
[[gnu::section(".iram1.spi_flash"), gnu::noinline]] int run(Op op, std::uint32_t address, std::uint32_t* words,
                                                            std::uint32_t bytes) noexcept {
    std::uint32_t ps;
    __asm volatile("rsil %0, 15" : "=r"(ps)::"memory");
    auto& state = *reinterpret_cast<volatile std::uint32_t*>(cache_state);
    const std::uint32_t icache = rom_Cache_Suspend_ICache();
    while ((state & 0xFFFu) != 1) {
    }
    const std::uint32_t dcache = rom_Cache_Suspend_DCache();
    while (((state >> 12) & 0xFFFu) != 1) {
    }
    int result;
    switch (op) {
        case Op::Erase: result = esp_rom_spiflash_erase_sector(address / sector_bytes); break;
        case Op::Write: result = esp_rom_spiflash_write(address, words, static_cast<std::int32_t>(bytes)); break;
        default: result = esp_rom_spiflash_read(address, words, static_cast<std::int32_t>(bytes)); break;
    }
    Cache_Resume_DCache(dcache);
    Cache_Resume_ICache(icache);
    __asm volatile("wsr %0, ps\n rsync" ::"r"(ps) : "memory");
    return result;
}

}  // namespace rtos::port::esp32s3::spi_flash::detail
