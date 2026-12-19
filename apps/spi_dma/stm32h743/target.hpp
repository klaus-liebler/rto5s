// SPDX-License-Identifier: MIT
//
// SPI DMA test, STM32H743 (board package boards/fcu_rev3): SPI1 with DMA1 streams 0 and 1. In Renode
// emulation/renode/spi_loop.repl is the wire from MOSI to MISO; on a board connect PB5 and PA6.
#pragma once

#include <array>
#include <cstdint>
#include <string_view>

#include "board/chip.hpp"
#include "rtos/app_config.hpp"
#include "rtos/port/stm32h7/gpio.hpp"
#include "rtos/port/stm32h7/spi.hpp"

#define SPI_DMA_BIND_KERNEL(kernel_object) RTOS_BOARD_BIND_KERNEL(kernel_object)
#define SPI_DMA_INTERRUPT(Spi) \
    extern "C" void SPI1_IRQHandler() noexcept { Spi::on_irq(); }
#define SPI_DMA_BUFFER RTOS_DMA_BUFFER

namespace target {

namespace h7 = rtos::port::stm32h7;
namespace gpio = h7::gpio;
using Port = board::Port;

inline constexpr std::array pins{
    gpio::alternate({gpio::GpioPort::A, 5}, gpio::Signal::SPI1_SCK, gpio::Speed::High),
    gpio::alternate({gpio::GpioPort::B, 5}, gpio::Signal::SPI1_MOSI, gpio::Speed::High),
    gpio::alternate({gpio::GpioPort::A, 6}, gpio::Signal::SPI1_MISO, gpio::Speed::High),
};

using PolledSpi = h7::SpiMaster<h7::SpiId::Spi1, {.kernel_hz = board::pll1_q_hz, .max_bus_hz = 10'000'000,
                                                  .cpu_hz = board::sysclk_hz}>;
using TxDma = h7::DmaChannel<{.controller = 1, .stream = 0, .request = h7::DmaRequest::Spi1Tx,
                              .direction = h7::DmaDirection::MemoryToPeripheral}>;
using RxDma = h7::DmaChannel<{.controller = 1, .stream = 1, .request = h7::DmaRequest::Spi1Rx,
                              .direction = h7::DmaDirection::PeripheralToMemory, .priority = 1}>;
inline constexpr bool bytes_arrive_one_by_one = true;
template <class Wait>
using Spi = h7::SpiDmaMaster<PolledSpi, TxDma, RxDma, Wait, rtos::config::spi::dma_min_bytes>;

inline void print(std::string_view text) noexcept { board::print(text); }
inline void flush() noexcept { board::flush(); }
inline void init() noexcept {
    board::init();
    Port::configure(board::sysclk_hz, 1000);
    board::CycleCounter::enable();  // the SPI's timeouts
    gpio::configure<pins>();
}

template <class Spi>
void start_interrupt() noexcept {
    board::nvic::ipr(Spi::irq) = 6u << (8 - board::irq_priority_bits);
    board::nvic::enable(Spi::irq);
}

}  // namespace target
