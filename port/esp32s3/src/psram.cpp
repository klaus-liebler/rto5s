// SPDX-License-Identifier: MIT
//
// ESP32-S3 quad PSRAM bring-up (rtos/port/esp32s3/psram.hpp): runs while the caches are
// suspended, so it and everything it calls lie in IRAM or ROM. Sequence and values: ESP-IDF v6.0
// esp_psram/device/esp_psram_impl_ap_quad.c (esp_psram_impl_enable, psram_exec_cmd,
// config_psram_spi_phases), esp_hal_mspi/esp32s3/include/hal/psram_ctrlr_ll.h.
#include "rtos/port/esp32s3/psram.hpp"

#include <cstdint>

extern "C" {
// esp_rom/esp32s3/include/esp32s3/rom/opi_flash.h, esp_rom_spiflash.h, esp_rom_efuse.h
struct esp_rom_spi_cmd_t {
    std::uint16_t cmd;
    std::uint16_t cmdBitLen;
    std::uint32_t* addr;
    std::uint32_t addrBitLen;
    std::uint32_t* txData;
    std::uint32_t txDataBitLen;
    std::uint32_t* rxData;
    std::uint32_t rxDataBitLen;
    std::uint32_t dummyBitLen;
};
void esp_rom_spi_cmd_config(int spi_num, esp_rom_spi_cmd_t* pcmd) noexcept;
void esp_rom_spi_cmd_start(int spi_num, std::uint8_t* rx_buf, std::uint16_t rx_len, std::uint8_t cs_en_mask,
                           bool is_write_erase) noexcept;
void esp_rom_spi_set_op_mode(int spi_num, int mode) noexcept;
void esp_rom_spiflash_select_qio_pins(std::uint8_t wp_gpio_num, std::uint32_t spiconfig) noexcept;
std::uint32_t ets_efuse_get_spiconfig() noexcept;
std::uint32_t ets_efuse_get_wp_pad() noexcept;
std::uint32_t rom_Cache_Suspend_ICache() noexcept;
std::uint32_t rom_Cache_Suspend_DCache() noexcept;
void Cache_Resume_ICache(std::uint32_t autoload) noexcept;
void Cache_Resume_DCache(std::uint32_t autoload) noexcept;
int Cache_Invalidate_Addr(std::uint32_t addr, std::uint32_t size) noexcept;
}

namespace rtos::port::esp32s3::psram::detail {

namespace {
constexpr std::uintptr_t spi0 = 0x6000'3000, spi1 = 0x6000'2000;  // REG_SPI_MEM_BASE(0/1)
constexpr std::uintptr_t ctrl = 0x08, ctrl1 = 0x0C, ctrl2 = 0x10, clock = 0x14, user = 0x18, user1 = 0x1C,
                         user2 = 0x20, misc = 0x34, cache_sctrl = 0x40, sram_drd_cmd = 0x48, sram_dwr_cmd = 0x4C,
                         sram_clk = 0x50, smem_ac = 0xDC;
constexpr std::uint32_t fcmd_quad = 1u << 8;
constexpr std::uintptr_t cache_state = 0x600C'4130;  // EXTMEM_CACHE_STATE_REG: 1 = idle
constexpr std::uintptr_t io_mux_spics1 = 0x6000'906C, mmu_table = 0x600C'5000;
constexpr int qio_mode = 0, slowrd_mode = 5;          // esp_rom_spiflash_read_mode_t
constexpr std::uint8_t cs1 = 1u << 1;                 // PSRAM_LL_CS_SEL (SPI_MEM_CS1_DIS_M)
constexpr std::uint32_t ref_data = 0x5A6B'7C8D;       // AP_HEX_PSRAM_REF_DATA

[[gnu::always_inline]] inline volatile std::uint32_t& at(std::uintptr_t a) noexcept {
    return *reinterpret_cast<volatile std::uint32_t*>(a);
}

// psram_exec_cmd on SPI1: the mode (SPI or QPI), the ROM's command set-up and start.
[[gnu::section(".iram1.psram")]] void exec(bool qpi, std::uint16_t cmd, std::uint32_t addr, std::uint32_t addr_bits,
                                           std::uint32_t* tx, std::uint32_t tx_bits, std::uint32_t* rx,
                                           std::uint32_t rx_bits) noexcept {
    esp_rom_spi_set_op_mode(1, qpi ? qio_mode : slowrd_mode);
    at(spi1 + ctrl) = qpi ? at(spi1 + ctrl) | fcmd_quad : at(spi1 + ctrl) & ~fcmd_quad;
    esp_rom_spi_cmd_t c{.cmd = cmd, .cmdBitLen = 8, .addr = &addr, .addrBitLen = addr_bits, .txData = tx,
                        .txDataBitLen = tx_bits, .rxData = rx, .rxDataBitLen = rx_bits, .dummyBitLen = 0};
    esp_rom_spi_cmd_config(1, &c);
    esp_rom_spi_cmd_start(1, reinterpret_cast<std::uint8_t*>(rx), static_cast<std::uint16_t>(rx_bits / 8), cs1, false);
}

[[gnu::section(".iram1.psram")]] std::uint32_t read_id() noexcept {
    std::uint32_t id = 0;
    exec(false, 0x9F, 0, 24, nullptr, 0, &id, 24);
    return id & 0xFF'FFFF;
}
}  // namespace

[[gnu::section(".iram1.psram"), gnu::noinline]] std::uint32_t bring_up(std::uint32_t spi1_clock,
                                                                         std::uint32_t spi0_sram_clock,
                                                                         unsigned first_entry, unsigned pages) noexcept {
    std::uint32_t ps;
    __asm volatile("rsil %0, 15" : "=r"(ps)::"memory");
    auto& state = at(cache_state);
    const std::uint32_t icache = rom_Cache_Suspend_ICache();
    while ((state & 0xFFFu) != 1) {
    }
    const std::uint32_t dcache = rom_Cache_Suspend_DCache();
    while (((state >> 12) & 0xFFFu) != 1) {
    }

    // psram_gpio_config: CS1 on GPIO26's IO_MUX function 0 (SPICS1), WP/HD for the quad lines
    at(io_mux_spics1) = at(io_mux_spics1) & ~(7u << 12);
    const std::uint32_t spiconfig = ets_efuse_get_spiconfig();
    esp_rom_spiflash_select_qio_pins(static_cast<std::uint8_t>(spiconfig == 0 ? 28 : ets_efuse_get_wp_pad()),
                                     spiconfig);
    // psram_set_cs_timing: SPI0 CS setup and hold 1 cycle each
    at(spi0 + smem_ac) = (at(spi0 + smem_ac) & ~(0x1Fu << 7 | 0x1Fu << 2)) | 1u << 1 | 1u << 0;

    // SPI1 as the ROM's flash functions left it (no constant tables here: they would lie in flash)
    const std::uint32_t s_ctrl = at(spi1 + ctrl), s_ctrl1 = at(spi1 + ctrl1), s_ctrl2 = at(spi1 + ctrl2),
                        s_clock = at(spi1 + clock), s_user = at(spi1 + user), s_user1 = at(spi1 + user1),
                        s_user2 = at(spi1 + user2), s_misc = at(spi1 + misc);
    at(spi1 + clock) = spi1_clock;

    exec(true, 0xF5, 0, 0, nullptr, 0, nullptr, 0);  // psram_disable_qio_mode
    std::uint32_t ref = ref_data, back = 0;
    exec(false, 0x02, 0, 24, &ref, 32, nullptr, 0);  // s_check_psram_connected
    exec(false, 0x03, 0, 24, nullptr, 0, &back, 32);
    std::uint32_t id = 0;
    if (back == ref_data) {
        id = read_id();
        if (!id_valid(id)) {
            id = read_id();
        }
        exec(false, 0x66, 0, 0, nullptr, 0, nullptr, 0);  // psram_reset_mode
        exec(false, 0x99, 0, 0, nullptr, 0, nullptr, 0);
        exec(false, 0x35, 0, 0, nullptr, 0, nullptr, 0);  // psram_enable_qio_mode
        if (id == 0) {
            id = 1u << 31;  // the write/read check passed, the ID read 0: present, size unknown
        }
    }

    at(spi1 + ctrl) = s_ctrl;
    at(spi1 + ctrl1) = s_ctrl1;
    at(spi1 + ctrl2) = s_ctrl2;
    at(spi1 + clock) = s_clock;
    at(spi1 + user) = s_user;
    at(spi1 + user1) = s_user1;
    at(spi1 + user2) = s_user2;
    at(spi1 + misc) = s_misc;

    if (id != 0) {
        // config_psram_spi_phases: QPI, write 38h, fast read EBh with 6 dummy cycles, 24-bit addresses
        std::uint32_t sctrl = at(spi0 + cache_sctrl);
        sctrl &= ~(1u << 1 | 1u << 2 | 0x3Fu << 6 | 0x3Fu << 14);
        sctrl |= 1u << 2 | 1u << 20 | 1u << 5 | 23u << 14 | 1u << 4 | 5u << 6;
        at(spi0 + cache_sctrl) = sctrl;
        at(spi0 + sram_dwr_cmd) = 7u << 28 | 0x38;
        at(spi0 + sram_drd_cmd) = 7u << 28 | 0xEB;
        at(spi0 + misc) = (at(spi0 + misc) & ~3u) | 1u;  // psram_ctrlr_ll_set_cs_pin(CS1)
        at(spi0 + sram_clk) = spi0_sram_clock;
        for (unsigned i = 0; i < pages; ++i) {
            at(mmu_table + 4 * (first_entry + i)) = i | mmu_spiram;
        }
    }

    Cache_Resume_DCache(dcache);
    Cache_Resume_ICache(icache);
    __asm volatile("wsr %0, ps\n rsync" ::"r"(ps) : "memory");
    if (id != 0) {
        Cache_Invalidate_Addr(0x3C00'0000 + first_entry * 0x10000, pages * 0x10000);
    }
    return id;
}

}  // namespace rtos::port::esp32s3::psram::detail
