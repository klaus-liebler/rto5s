#pragma once
// ESP32-S3 start-up power settings: what ESP-IDF's start-up changes after the ROM and rto5s did not.
//
// The ROM leaves the digital part in its reset state: the CPU clock keeps running in `waiti`
// (SYSTEM_CPU_WAIT_MODE_FORCE_ON), the SRAM/ROM clocks and power are forced on, the regulator and
// the digital boost are forced on, every peripheral clock is on and none is in reset. ESP-IDF
// changes that in rtc_init (clkctl_init, pwrctl_init with RTC_CONFIG_DEFAULT) and
// esp_perip_clk_init; measured on the board (docs/esp32s3-wifi-open.md, "Compared with ESP-IDF's
// modem sleep"). Most of the difference to ESP-IDF (33 mA, 8 °C) was core 1: while it is in reset the
// CPU clock does not stop in `waiti` whatever the gate says, so the start-up parks it (app_cpu.hpp).
//
// What a driver needs it turns on itself: every peripheral driver of this port sets its clock gate
// and releases its reset (uart.hpp, spi.hpp, i2c.hpp, ... sha.hpp, aes.hpp, mpi.hpp, gdma.hpp), the
// Wi-Fi adapter powers the modem domain on and sets its clocks (adapter.hpp power_domain_on). Not
// touched: UART0 (the console), the USB Serial/JTAG (a console too), SYSTIMER, TIMG0, the SPI0/1
// memory controllers, the cache.
//
// Registers and sequence: ESP-IDF v6.0 esp_hw_support/port/esp32s3/rtc_init.c (rtc_init),
// rtc_sleep.c (rtc_sleep_pu), esp_system/port/soc/esp32s3/clk.c (esp_perip_clk_init, the
// power-on branch); addresses and bits: soc/esp32s3/register/soc/system_reg.h, syscon_reg.h,
// rtc_cntl_reg.h, extmem_reg.h, spi_mem_reg.h.

#include <cstdint>

#include "rtos/port/esp32s3/app_cpu.hpp"

namespace rtos::port::esp32s3::power {

/// What the start-up changes; the defaults are ESP-IDF's (RTC_CONFIG_DEFAULT, esp_perip_clk_init).
struct StartupPower {
    bool cpu_waiti_clock_gate = true;     ///< the CPU clock stops in `waiti` (cpu_waiti_clk_gate)
    bool core1_parked = true;             ///< core 1 in `waiti`, not in reset: else the gate above never closes (app_cpu.hpp)
    bool memory_clock_gating = true;      ///< SRAM/ROM, cache tag/MMU and SPI0/1 register clocks gate themselves
    bool regulators_not_forced = true;    ///< regulator, RTC and digital domains without force power-up
    bool dboost_off = true;               ///< the digital boost forced off (rtc_dboost_fpd)
    bool unused_peripherals_off = true;   ///< clocks of the peripherals below off and held in reset
    bool modem_domain_off = true;         ///< Wi-Fi/BT power domain off until the Wi-Fi adapter needs it
};

namespace reg {
inline constexpr std::uintptr_t system = 0x600C'0000;
inline constexpr std::uintptr_t cpu_per_conf = system + 0x10;     // SYSTEM_CPU_PER_CONF_REG
inline constexpr std::uintptr_t mem_pd_mask = system + 0x14;      // SYSTEM_MEM_PD_MASK_REG
inline constexpr std::uintptr_t perip_clk_en0 = system + 0x18;
inline constexpr std::uintptr_t perip_clk_en1 = system + 0x1C;
inline constexpr std::uintptr_t perip_rst_en0 = system + 0x20;
inline constexpr std::uintptr_t perip_rst_en1 = system + 0x24;
inline constexpr std::uintptr_t bt_lpck_div_int = system + 0x28;  // SYSTEM_BT_LPCK_DIV_INT_REG
inline constexpr std::uintptr_t bt_lpck_div_frac = system + 0x2C;
inline constexpr std::uintptr_t syscon = 0x6002'6000;
inline constexpr std::uintptr_t wifi_clk_en = syscon + 0x14;      // SYSCON_WIFI_CLK_EN_REG
inline constexpr std::uintptr_t front_end_mem_pd = syscon + 0x9C;
inline constexpr std::uintptr_t clkgate_force_on = syscon + 0xA8;
inline constexpr std::uintptr_t mem_power_up = syscon + 0xB0;
inline constexpr std::uintptr_t extmem = 0x600C'4000;
inline constexpr std::uintptr_t dcache_tag_power_ctrl = extmem + 0x08;
inline constexpr std::uintptr_t icache_tag_power_ctrl = extmem + 0x68;
inline constexpr std::uintptr_t cache_mmu_power_ctrl = extmem + 0x12C;
inline constexpr std::uintptr_t spi0_clock_gate = 0x6000'3000 + 0xE8;  // SPI_MEM_CLOCK_GATE_REG(0)
inline constexpr std::uintptr_t spi1_clock_gate = 0x6000'2000 + 0xE8;  // SPI_MEM_CLOCK_GATE_REG(1)
inline constexpr std::uintptr_t rtc = 0x6000'8000;
inline constexpr std::uintptr_t options0 = rtc + 0x00;
inline constexpr std::uintptr_t ana_conf = rtc + 0x34;
inline constexpr std::uintptr_t clk_conf = rtc + 0x74;
inline constexpr std::uintptr_t rtc_reg = rtc + 0x84;             // RTC_CNTL_REG
inline constexpr std::uintptr_t pwc = rtc + 0x88;
inline constexpr std::uintptr_t dig_pwc = rtc + 0x90;
inline constexpr std::uintptr_t dig_iso = rtc + 0x94;
}  // namespace reg

namespace bit {
inline constexpr std::uint32_t cpu_wait_mode_force_on = 1u << 3;
inline constexpr std::uint32_t lslp_mem_pd_mask = 1u << 0;
// PERIP_CLK_EN0 / PERIP_RST_EN0: esp_perip_clk_init's power-on set (console on UART0) and its
// "reset the communication peripherals" set
inline constexpr std::uint32_t wdg = 1u << 3, i2s0 = 1u << 4, uart1 = 1u << 5, spi2 = 1u << 6, i2c0 = 1u << 7,
                               uhci0 = 1u << 8, rmt = 1u << 9, pcnt = 1u << 10, ledc = 1u << 11, uhci1 = 1u << 12,
                               timg1 = 1u << 15, spi3 = 1u << 16, pwm0 = 1u << 17, i2c1 = 1u << 18, twai = 1u << 19,
                               pwm1 = 1u << 20, i2s1 = 1u << 21, spi2_dma = 1u << 22, usb = 1u << 23, pwm2 = 1u << 25,
                               pwm3 = 1u << 26, spi3_dma = 1u << 27, spi4 = 1u << 31;
inline constexpr std::uint32_t unused0 = wdg | i2s0 | uart1 | usb | spi2 | i2c0 | uhci0 | rmt | pcnt | ledc | timg1 |
                                         spi3 | spi4 | pwm0 | twai | pwm1 | i2s1 | spi2_dma | spi3_dma | pwm2 | pwm3 |
                                         uhci1 | i2c1;
// PERIP_CLK_EN1 / PERIP_RST_EN1: UART2, AES, SHA, RSA; the backup DMA's reset released
inline constexpr std::uint32_t uart2 = 1u << 9, crypto_aes = 1u << 1, crypto_sha = 1u << 2, crypto_rsa = 1u << 3;
inline constexpr std::uint32_t unused1 = uart2 | crypto_aes | crypto_sha | crypto_rsa;
inline constexpr std::uint32_t peri_backup_rst = 1u << 0;
// SYSCON_WIFI_CLK_EN: Wi-Fi/BT/SDIO clocks off (BT_EN is 0 on the S3), then SYSTEM_WIFI_CLK_EN
inline constexpr std::uint32_t wifi_clk_i2c = 1u << 5, wifi_clk_bit12 = 1u << 12, wifi_clk_sdio_host = 1u << 13;
inline constexpr std::uint32_t wifi_clk_default = 0x00FB'9FCF;
inline constexpr std::uint32_t lpclk_sel_rtc_slow = 1u << 24, lpclk_sel_8m = 1u << 25, lpclk_sel_xtal = 1u << 26,
                               lpclk_sel_xtal32k = 1u << 27;
inline constexpr std::uint32_t bt_lpck_div_num_mask = 0xFFF;
inline constexpr std::uint32_t front_end_force_pu = (1u << 4) | (1u << 2) | (1u << 0);  // DC, PBUS, AGC memories
inline constexpr std::uint32_t mem_force_on = 1u << 0;     // EXTMEM_*_MEM_FORCE_ON
inline constexpr std::uint32_t spi_mem_clk_en = 1u << 0;   // SPI_MEM_CLK_EN
// RTC_CNTL
inline constexpr std::uint32_t xtl_force_pu = 1u << 13, bbpll_force_pu = 1u << 11, bbpll_i2c_force_pu = 1u << 9,
                               bb_i2c_force_pu = 1u << 7;
inline constexpr std::uint32_t i2c_reset_por_force_pd = 1u << 18;
inline constexpr std::uint32_t ck8m_force_pu = 1u << 26;
inline constexpr std::uint32_t regulator_force_pu = 1u << 31, dboost_force_pu = 1u << 29, dboost_force_pd = 1u << 28;
inline constexpr std::uint32_t pwc_force_pu = 1u << 19, pwc_force_noiso = 1u << 5, pwc_force_iso = 1u << 4,
                               slowmem_force_lpu = 1u << 11, fastmem_force_lpu = 1u << 8,
                               slowmem_force_noiso = 1u << 2, fastmem_force_noiso = 1u << 0;
inline constexpr std::uint32_t dg_wrap_force_pu = 1u << 20, wifi_force_pu = 1u << 18, wifi_force_pd = 1u << 17,
                               dg_peri_force_pu = 1u << 14, bt_force_pu = 1u << 12, cpu_top_force_pu = 1u << 22,
                               lslp_mem_force_pu = 1u << 4;
inline constexpr std::uint32_t dg_wrap_force_noiso = 1u << 31, dg_wrap_force_iso = 1u << 30,
                               wifi_force_noiso = 1u << 29, wifi_force_iso = 1u << 28, cpu_top_force_noiso = 1u << 27,
                               cpu_top_force_iso = 1u << 26, dg_peri_force_noiso = 1u << 25,
                               dg_peri_force_iso = 1u << 24, bt_force_noiso = 1u << 23, bt_force_iso = 1u << 22,
                               dg_pad_force_unhold = 1u << 14, dg_pad_force_noiso = 1u << 12;
inline constexpr std::uint32_t sram_power_up = 0x7FFu << 3, rom_power_up = 0x7u << 0;
}  // namespace bit

namespace detail {
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
inline void set(std::uintptr_t a, std::uint32_t m) noexcept { at(a) = at(a) | m; }
inline void clear(std::uintptr_t a, std::uint32_t m) noexcept { at(a) = at(a) & ~m; }
}  // namespace detail

/// Once, at the start, before any driver: the settings ESP-IDF's start-up makes.
template <StartupPower P = StartupPower{}>
inline void startup() noexcept {
    using namespace detail;
    if constexpr (P.memory_clock_gating) {  // rtc_init: clkctl_init
        clear(reg::cache_mmu_power_ctrl, bit::mem_force_on);
        at(reg::clkgate_force_on) = 0;
        clear(reg::dcache_tag_power_ctrl, bit::mem_force_on);
        clear(reg::icache_tag_power_ctrl, bit::mem_force_on);
        clear(reg::spi0_clock_gate, bit::spi_mem_clk_en);
        clear(reg::spi1_clock_gate, bit::spi_mem_clk_en);
    }
    if constexpr (P.regulators_not_forced) {  // rtc_init: pwrctl_init (no XTAL or BBPLL force-PU)
        clear(reg::clk_conf, bit::ck8m_force_pu);
        clear(reg::options0, bit::xtl_force_pu | bit::bbpll_force_pu | bit::bbpll_i2c_force_pu | bit::bb_i2c_force_pu);
        clear(reg::ana_conf, bit::i2c_reset_por_force_pd);
        clear(reg::pwc, bit::pwc_force_pu);
        clear(reg::rtc_reg, bit::regulator_force_pu | bit::dboost_force_pu);
        clear(reg::pwc, bit::slowmem_force_noiso | bit::fastmem_force_noiso);
    }
    if constexpr (P.dboost_off) {
        set(reg::rtc_reg, bit::dboost_force_pd);
    }
    if constexpr (P.regulators_not_forced) {
        clear(reg::mem_pd_mask, bit::lslp_mem_pd_mask);
        // rtc_sleep_pu(RTC_SLEEP_PU_CONFIG_ALL(0)) without the modem's baseband/front-end registers
        // (the modem domain may be off; the PHY sets them when it starts)
        clear(reg::dig_pwc, bit::lslp_mem_force_pu);
        clear(reg::pwc, bit::fastmem_force_lpu | bit::slowmem_force_lpu);
        clear(reg::front_end_mem_pd, bit::front_end_force_pu);
        clear(reg::dig_pwc, bit::dg_wrap_force_pu | bit::wifi_force_pu | bit::bt_force_pu | bit::cpu_top_force_pu |
                                bit::dg_peri_force_pu);
        clear(reg::dig_iso, bit::dg_wrap_force_noiso | bit::dg_wrap_force_iso | bit::wifi_force_noiso |
                                bit::wifi_force_iso | bit::bt_force_noiso | bit::bt_force_iso |
                                bit::cpu_top_force_noiso | bit::cpu_top_force_iso | bit::dg_peri_force_noiso |
                                bit::dg_peri_force_iso);
        clear(reg::pwc, bit::pwc_force_noiso | bit::pwc_force_iso | bit::pwc_force_pu);
    }
    if constexpr (P.memory_clock_gating) {
        clear(reg::mem_power_up, bit::sram_power_up | bit::rom_power_up);
    }
    if constexpr (P.cpu_waiti_clock_gate) {
        clear(reg::cpu_per_conf, bit::cpu_wait_mode_force_on);
    }
    if constexpr (P.core1_parked) {
        app_cpu::park();
    }
    clear(reg::dig_iso, bit::dg_pad_force_unhold | bit::dg_pad_force_noiso);
    if constexpr (P.modem_domain_off) {
        set(reg::dig_iso, bit::wifi_force_iso);
        set(reg::dig_pwc, bit::wifi_force_pd);
    }
    if constexpr (P.unused_peripherals_off) {  // esp_perip_clk_init, power-on branch
        clear(reg::perip_clk_en0, bit::unused0);
        set(reg::perip_rst_en0, bit::unused0);
        clear(reg::perip_clk_en1, bit::unused1);
        set(reg::perip_rst_en1, bit::unused1);
        clear(reg::perip_rst_en1, bit::peri_backup_rst);
        clear(reg::wifi_clk_en, bit::wifi_clk_i2c | bit::wifi_clk_bit12 | bit::wifi_clk_sdio_host);
        set(reg::wifi_clk_en, bit::wifi_clk_default);
        at(reg::bt_lpck_div_int) = at(reg::bt_lpck_div_int) & ~bit::bt_lpck_div_num_mask;
        clear(reg::bt_lpck_div_frac,
              bit::lpclk_sel_xtal32k | bit::lpclk_sel_xtal | bit::lpclk_sel_8m | bit::lpclk_sel_rtc_slow);
        set(reg::bt_lpck_div_frac, bit::lpclk_sel_rtc_slow);
    }
}

}  // namespace rtos::port::esp32s3::power
