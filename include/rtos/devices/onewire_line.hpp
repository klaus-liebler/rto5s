// SPDX-License-Identifier: MIT
//
// What the native 1-Wire masters of the ports share (STM32: USART with DMA,
// rtos/port/stm32/onewire_usart.hpp; ESP32-S3: RMT, rtos/port/esp32s3/onewire_rmt.hpp): the time slots
// on the line, checked against the DS18B20's limits, how the calling thread sleeps while the hardware
// clocks the slots, and the timing the application configured (rto5s_config::onewire).
//
// Sources:
//   * DS18B20 datasheet, "AC Electrical Characteristics": tSLOT 60..120 us, tREC >= 1, tLOW0 60..120,
//     tLOW1 1..15, tRDV <= 15, tRSTL >= 480 (longer than 960 may power a parasite-powered device
//     down), tRSTH >= 480, tPDHIGH 15..60, tPDLOW 60..240, tSPON <= 10
//   * Maxim AN126 "1-Wire Communication Through Software": write 1 = low 6, release 64; write 0 = low
//     60, release 10; read = low 6, sample at 15 after the falling edge
//   * Maxim AN214 "Using a UART to Implement a 1-Wire Bus Master": reset 0xF0 at 9600 baud, a slot is
//     one byte at 115200 baud (0xFF = write 1 and read, 0x00 = write 0), the least significant data
//     bit of the echo is the bit read
#pragma once

#include <concepts>
#include <cstdint>

#include "rtos/app_config.hpp"

namespace rtos::devices::onewire {

/// How the calling thread sleeps while the hardware moves the slots and how its interrupt wakes it
/// (the same shape as the I2C masters' wait policy):
///
///   rtos::Semaphore<Kernel> done{kernel, 0, 1};
///   struct Wait {
///       static void reset() noexcept { while (done.take(rtos::no_wait)) {} }
///       static bool wait(std::uint32_t timeout_us) noexcept { return done.take(timeout_us / 1000 + 2); }
///       static void signal() noexcept { (void)done.give_from_isr(); }
///   };
template <class W>
concept TransferWait = requires(std::uint32_t timeout_us) {
    W::reset();                                            // forget a signal left from a timeout
    { W::wait(timeout_us) } -> std::convertible_to<bool>;  // false: timed out
    W::signal();                                           // from the interrupt
};

/// The pulses a master puts on the line, in nanoseconds.
struct LineTiming {
    std::uint32_t reset_low, reset_high;  ///< reset pulse, then released (presence) until the next slot
    std::uint32_t write1_low;             ///< write 1 and read: low
    std::uint32_t sample;                 ///< read: the line is sampled this long after the falling edge
    std::uint32_t write0_low;             ///< write 0: low
    std::uint32_t slot;                   ///< falling edge to falling edge

    [[nodiscard]] constexpr bool reset_ok() const noexcept {
        return reset_low >= 480'000 && reset_low <= 960'000 && reset_high >= 480'000;
    }
    [[nodiscard]] constexpr bool write1_ok() const noexcept { return write1_low >= 1'000 && write1_low <= 15'000; }
    /// Sampled after the line had time to rise, before the device may let go of a 0.
    [[nodiscard]] constexpr bool sample_ok() const noexcept { return sample > write1_low && sample <= 15'000; }
    [[nodiscard]] constexpr bool write0_ok() const noexcept { return write0_low >= 60'000 && write0_low <= 120'000; }
    /// The slot and the recovery time after the longest low in it.
    [[nodiscard]] constexpr bool slot_ok() const noexcept {
        return slot >= 61'000 && slot <= 121'000 && slot >= write0_low + 1'000;
    }
    [[nodiscard]] constexpr bool valid() const noexcept {
        return reset_ok() && write1_ok() && sample_ok() && write0_ok() && slot_ok();
    }
};

// ---- UART (AN214) -----------------------------------------------------------------------------------

/// The pulses of AN214's bytes: the start bit is low, data goes out least significant bit first, the
/// stop bit is high. Reset 0xF0: five bit times low, five high; slot 0xFF: one low; 0x00: nine low;
/// bit 0 is sampled in its middle, 1.5 bit times after the falling edge.
[[nodiscard]] constexpr LineTiming uart_line_timing(std::uint32_t reset_baud, std::uint32_t slot_baud) noexcept {
    const auto ns = [](std::uint32_t baud, std::uint32_t half_bits) {
        return static_cast<std::uint32_t>(std::uint64_t{half_bits} * 500'000'000 / baud);
    };
    return {.reset_low = ns(reset_baud, 10), .reset_high = ns(reset_baud, 10), .write1_low = ns(slot_baud, 2),
            .sample = ns(slot_baud, 3), .write0_low = ns(slot_baud, 18), .slot = ns(slot_baud, 20)};
}

inline constexpr std::uint8_t uart_reset_byte = 0xF0;
[[nodiscard]] constexpr std::uint8_t uart_slot(bool bit) noexcept { return bit ? 0xFF : 0x00; }
/// The bit a device put into a read slot (0xFF sent): any low after the start bit shows in bit 0.
[[nodiscard]] constexpr bool uart_read_bit(std::uint8_t echo) noexcept { return (echo & 1u) != 0; }
/// The echo of the reset byte: presence pulls some of the bits 4..6 low. The line must follow the reset
/// pulse (bits 0..3 low) and be high again at its end (tPDHIGH + tPDLOW <= 300 us, bit 7 is sampled 365
/// us after the release); else it is shorted or the transceiver is not on the line.
[[nodiscard]] constexpr bool uart_presence(std::uint8_t echo) noexcept {
    return (echo & 0x8Fu) == 0x80u && echo != uart_reset_byte;
}

// ---- the application's timing ------------------------------------------------------------------------

inline constexpr LineTiming configured_uart_timing =
    uart_line_timing(config::onewire::uart_reset_baud, config::onewire::uart_slot_baud);
static_assert(configured_uart_timing.reset_ok(),
              "rto5s_config::onewire::uart_reset_baud: the reset pulse (5 bit times) must be 480..960 us");
static_assert(configured_uart_timing.write1_ok() && configured_uart_timing.sample_ok() &&
                  configured_uart_timing.write0_ok() && configured_uart_timing.slot_ok(),
              "rto5s_config::onewire::uart_slot_baud: a slot outside the 1-Wire limits (DS18B20 datasheet)");

inline constexpr LineTiming configured_pulse_timing{
    .reset_low = config::onewire::reset_low_us * 1000u, .reset_high = config::onewire::reset_high_us * 1000u,
    .write1_low = config::onewire::write1_low_us * 1000u, .sample = config::onewire::sample_us * 1000u,
    .write0_low = config::onewire::write0_low_us * 1000u, .slot = config::onewire::slot_us * 1000u};
static_assert(configured_pulse_timing.reset_ok(), "rto5s_config::onewire::reset_*_us: low 480..960, high >= 480");
static_assert(configured_pulse_timing.write1_ok() && configured_pulse_timing.sample_ok() &&
                  configured_pulse_timing.write0_ok() && configured_pulse_timing.slot_ok(),
              "rto5s_config::onewire: a slot outside the 1-Wire limits (DS18B20 datasheet)");

}  // namespace rtos::devices::onewire
