// SPDX-License-Identifier: MIT
//
// What a device driver with full-duplex register access and long transfers needs from an SPI
// master: the calls the chip drivers share (stm32::SpiMaster, stm32g4::SpiMaster,
// esp32s3::SpiMaster) - on the host a simulated bus. 8-bit frames; the chip select is not part
// of the bus: the device driver drives it as a GPIO around its transfers, so one select phase can
// consist of several calls.
//
//   write(tx, timeout_us)          send, received bytes dropped
//   read(rx, fill, timeout_us)     receive, `fill` goes out
//   transfer(tx, rx, timeout_us)   both, same size
//
// false: not all bytes moved within timeout_us.
//
// Two ways to wait for the bytes. Every master can poll: the calling thread busy-waits. For long
// transfers the STM32H5/H7 (stm32/spi_dma.hpp) and the ESP32-S3 (esp32s3/spi.hpp) have a master that
// moves them by DMA while the thread sleeps; the calls are the same, so a device driver takes either.
// How the thread sleeps and the interrupt wakes it is an SpiWait policy of the application:
//
//   rtos::Semaphore<Kernel> spi_done{kernel, 0, 1};
//   struct Wait {
//       static void reset() noexcept { while (spi_done.take(rtos::no_wait)) {} }
//       static bool wait(std::uint32_t timeout_us) noexcept { return spi_done.take(timeout_us / 1000 + 2); }
//       static void signal() noexcept { (void)spi_done.give_from_isr(); }
//   };
#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

namespace rtos::devices {

template <class B>
concept SpiBus = requires(std::span<const std::byte> tx, std::span<std::byte> rx, std::byte fill,
                          std::uint32_t timeout_us) {
    { B::write(tx, timeout_us) } -> std::convertible_to<bool>;
    { B::read(rx, fill, timeout_us) } -> std::convertible_to<bool>;
    { B::transfer(tx, rx, timeout_us) } -> std::convertible_to<bool>;
    { B::bus_hz } -> std::convertible_to<std::uint32_t>;
};

template <class W>
concept SpiWait = requires(std::uint32_t timeout_us) {
    W::reset();                                            // forget a signal left from a timeout
    { W::wait(timeout_us) } -> std::convertible_to<bool>;  // false: timed out
    W::signal();                                           // from the interrupt
};

}  // namespace rtos::devices
