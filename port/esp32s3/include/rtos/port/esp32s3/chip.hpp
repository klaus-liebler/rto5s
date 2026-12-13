// SPDX-License-Identifier: EUPL-1.2
//
// ESP32-S3 chip package: memory map, the start-up hooks, the watchdogs the ROM leaves armed and
// the boot console (UART0, which the ROM has configured: 115200 8N1 from the 40 MHz crystal).
#pragma once

#include <cstdint>
#include <string_view>

#include "rtos/port/esp32s3/registers.hpp"

namespace rtos::port::esp32s3 {

/// Internal SRAM1 is seen by the instruction bus at 0x4037_8000.. and by the data bus at
/// 0x3FC8_8000..: the same bytes, this far apart (TRM "System and Memory", ESP-IDF
/// bootloader.ld.in: iram_dram_offset).
inline constexpr std::uintptr_t iram_dram_offset = 0x6F'0000;

/// The ROM armed the RTC watchdog, the super watchdog and the main watchdog of timer group 0 for the
/// flash boot (ESP-IDF bootloader_init feeds/reconfigures them). The firmware owns them from here:
/// all off until a watchdog driver is configured.
inline void watchdogs_off() noexcept {
    rtc_cntl::WDTWPROTECT::write(rtc_cntl::wdt_wkey);
    rtc_cntl::WDTCONFIG0::write(0);
    rtc_cntl::WDTWPROTECT::write(0);

    rtc_cntl::SWD_WPROTECT::write(rtc_cntl::swd_wkey);
    rtc_cntl::SWD_CONF::set(rtc_cntl::swd_auto_feed_en);  // the super watchdog cannot be stopped, only fed by hardware
    rtc_cntl::SWD_WPROTECT::write(0);

    Timg0Wdt::WDTWPROTECT::write(Timg0Wdt::wkey);
    Timg0Wdt::WDTCONFIG0::write(0);
    Timg0Wdt::WDTWPROTECT::write(0);
    Timg1Wdt::WDTWPROTECT::write(Timg1Wdt::wkey);
    Timg1Wdt::WDTCONFIG0::write(0);
    Timg1Wdt::WDTWPROTECT::write(0);
}

/// Polled output on UART0 (boot console, fault reports).
namespace console {
inline void put(char c) noexcept {
    using U = Uart0Fifo;
    while (((U::STATUS::read() >> U::txfifo_cnt_shift) & U::txfifo_cnt_mask) >= U::txfifo_size - 1) {
    }
    U::FIFO::write(static_cast<std::uint8_t>(c));
}
inline void write(std::string_view text) noexcept {
    for (char c : text) {
        put(c);
    }
}
void write_hex(std::uint32_t value) noexcept;
void write_dec(std::uint32_t value) noexcept;
/// Waits until the TX FIFO is empty.
inline void flush() noexcept {
    using U = Uart0Fifo;
    while (((U::STATUS::read() >> U::txfifo_cnt_shift) & U::txfifo_cnt_mask) != 0) {
    }
}
}  // namespace console

}  // namespace rtos::port::esp32s3
