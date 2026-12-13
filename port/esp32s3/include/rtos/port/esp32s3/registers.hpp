// SPDX-License-Identifier: MIT
//
// ESP32-S3 peripheral registers the start-up and the console need. Addresses and bits: ESP32-S3
// Technical Reference Manual and Espressif's generated register descriptions (ESP-IDF
// components/soc/esp32s3/register/soc: reg_base.h, rtc_cntl_reg.h, timer_group_reg.h, uart_reg.h).
#pragma once

#include <cstdint>

namespace rtos::port::esp32s3 {

/// Memory-mapped 32-bit register at a fixed address.
template <std::uintptr_t Address>
struct Reg {
    static constexpr std::uintptr_t address = Address;
    static volatile std::uint32_t& ref() noexcept { return *reinterpret_cast<volatile std::uint32_t*>(Address); }
    static std::uint32_t read() noexcept { return ref(); }
    static void write(std::uint32_t v) noexcept { ref() = v; }
    static void set(std::uint32_t mask) noexcept { ref() = ref() | mask; }
    static void clear(std::uint32_t mask) noexcept { ref() = ref() & ~mask; }
};

namespace base {
inline constexpr std::uintptr_t uart0 = 0x6000'0000;
inline constexpr std::uintptr_t rtc_cntl = 0x6000'8000;
inline constexpr std::uintptr_t timg0 = 0x6001'F000;
inline constexpr std::uintptr_t timg1 = 0x6002'0000;
inline constexpr std::uintptr_t system = 0x600C'0000;
inline constexpr std::uintptr_t interrupt_core0 = 0x600C'2000;
}  // namespace base

/// Interrupt matrix of the PRO CPU (interrupt_core0_reg.h): one map register per peripheral
/// interrupt source, holding the CPU interrupt (0..31) the source drives; 16 = disabled (the reset
/// value: CPU interrupt 16 is the level-5 timer, which no source can drive).
namespace intmatrix {
inline volatile std::uint32_t& map(unsigned source) noexcept {
    return *reinterpret_cast<volatile std::uint32_t*>(base::interrupt_core0 + 4 * source);
}
inline constexpr std::uint32_t disabled = 16;
}  // namespace intmatrix

/// Peripheral interrupt sources (ESP-IDF soc/esp32s3/include/soc/interrupts.h, the index of the
/// map register in interrupt_core0_reg.h).
namespace source {
inline constexpr unsigned uart0 = 27;
inline constexpr unsigned systimer_target0 = 57;
inline constexpr unsigned from_cpu_intr0 = 79;  // .. from_cpu_intr3 = 82: software-raised
}  // namespace source
static_assert(source::from_cpu_intr0 * 4 == 0x13C, "INTERRUPT_CORE0_CPU_INTR_FROM_CPU_0_MAP_REG");
static_assert(source::uart0 * 4 == 0x6C, "INTERRUPT_CORE0_UART_INTR_MAP_REG");

/// The software interrupt sources FROM_CPU_INTR0..3 (system_reg.h SYSTEM_CPU_INTR_FROM_CPU_n_REG):
/// bit 0 = 1 raises the source (level), 0 clears it.
inline volatile std::uint32_t& cpu_intr_from_cpu(unsigned n) noexcept {
    return *reinterpret_cast<volatile std::uint32_t*>(base::system + 0x30 + 4 * n);
}

/// RTC watchdog and super watchdog (rtc_cntl_reg.h).
namespace rtc_cntl {
using WDTCONFIG0 = Reg<base::rtc_cntl + 0x98>;
using WDTWPROTECT = Reg<base::rtc_cntl + 0xB0>;
using SWD_CONF = Reg<base::rtc_cntl + 0xB4>;
using SWD_WPROTECT = Reg<base::rtc_cntl + 0xB8>;
inline constexpr std::uint32_t wdt_wkey = 0x50D8'3AA1;   // RTC_CNTL_WDT_WKEY_VALUE
inline constexpr std::uint32_t swd_wkey = 0x8F1D'312A;   // RTC_CNTL_SWD_WKEY_VALUE
inline constexpr std::uint32_t wdt_en = 1u << 31;
inline constexpr std::uint32_t wdt_flashboot_mod_en = 1u << 12;
inline constexpr std::uint32_t swd_auto_feed_en = 1u << 31;
inline constexpr std::uint32_t swd_disable = 1u << 30;
}  // namespace rtc_cntl

/// Main system watchdog of a timer group (timer_group_reg.h).
template <std::uintptr_t Base>
struct TimerGroupWdt {
    using WDTCONFIG0 = Reg<Base + 0x48>;
    using WDTWPROTECT = Reg<Base + 0x64>;
    static constexpr std::uint32_t wkey = 0x50D8'3AA1;  // TIMG_WDT_WKEY_VALUE
    static constexpr std::uint32_t wdt_en = 1u << 31;
    static constexpr std::uint32_t wdt_flashboot_mod_en = 1u << 14;
};
using Timg0Wdt = TimerGroupWdt<base::timg0>;
using Timg1Wdt = TimerGroupWdt<base::timg1>;

/// UART FIFO and status (uart_reg.h); the TX FIFO holds 128 bytes.
template <std::uintptr_t Base>
struct UartFifo {
    using FIFO = Reg<Base + 0x00>;
    using STATUS = Reg<Base + 0x1C>;
    static constexpr unsigned txfifo_cnt_shift = 16;
    static constexpr std::uint32_t txfifo_cnt_mask = 0x3FFu;
    static constexpr unsigned txfifo_size = 128;
};
using Uart0Fifo = UartFifo<base::uart0>;

}  // namespace rtos::port::esp32s3
