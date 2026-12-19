// SPDX-License-Identifier: MIT
//
// W5500 demo, STM32H563 part: SPI1 with GPDMA1 channels 0 and 1, INTn on an EXTI line, console USART3 (board package boards/fcu).
// The pins: config/rto5s_config.hpp.
#pragma once

#include <array>
#include <cstdint>
#include <string_view>

#include "board/chip.hpp"
#include "rtos/app_config.hpp"
#include "rtos/port/stm32h5/exti.hpp"
#include "rtos/port/stm32h5/gpio.hpp"
#include "rtos/port/stm32h5/spi.hpp"

#define W5500_DEMO_BIND_KERNEL(kernel_object) RTOS_BOARD_BIND_KERNEL(kernel_object)

namespace target {

namespace h5 = rtos::port::stm32h5;
namespace gpio = h5::gpio;
using Port = board::Port;

constexpr gpio::Pin pin(w5500_demo::PinName p) noexcept { return {static_cast<gpio::GpioPort>(p.port - 'A'), p.number}; }
static_assert(pin({'D', 14}) == gpio::Pin{gpio::GpioPort::D, 14});

inline constexpr gpio::Pin select_pin = pin(w5500_demo::chip_select), reset_pin = pin(w5500_demo::reset),
                           interrupt_pin = pin(w5500_demo::interrupt);
inline constexpr std::array pins{
    gpio::alternate(pin(w5500_demo::sck), gpio::Signal::SPI1_SCK, gpio::Speed::High),
    gpio::alternate(pin(w5500_demo::mosi), gpio::Signal::SPI1_MOSI, gpio::Speed::High),
    gpio::alternate(pin(w5500_demo::miso), gpio::Signal::SPI1_MISO, gpio::Speed::High),
    gpio::output(select_pin, true, gpio::Speed::High),
    gpio::output(reset_pin, true),
    gpio::input(interrupt_pin, gpio::Pull::Up),
};
static_assert(gpio::pins_distinct(pins, board::pins::base));

using PolledSpi = h5::SpiMaster<h5::SpiId::Spi1, {.kernel_hz = board::pll1_q_hz, .max_bus_hz = w5500_demo::spi_max_hz,
                                                  .cpu_hz = board::sysclk_hz}>;
using SpiTxDma = h5::DmaChannel<{.channel = 0, .request = h5::DmaRequest::Spi1Tx,
                                 .direction = h5::DmaDirection::MemoryToPeripheral}>;
using SpiRxDma = h5::DmaChannel<{.channel = 1, .request = h5::DmaRequest::Spi1Rx,
                                 .direction = h5::DmaDirection::PeripheralToMemory, .priority = 1}>;
/// Register accesses are polled, frames go by DMA.
template <class Wait>
using Spi = h5::SpiDmaMaster<PolledSpi, SpiTxDma, SpiRxDma, Wait, rtos::config::spi::dma_min_bytes>;
using Interrupt = h5::ExtiLine<interrupt_pin, h5::ExtiEdge::Falling>;

struct Pins {
    static void select(bool active) noexcept { gpio::write(select_pin, !active); }
    static void reset(bool active) noexcept { gpio::write(reset_pin, !active); }
    static bool interrupt() noexcept { return !gpio::read(interrupt_pin); }
};

// main.cpp
void on_w5500_interrupt() noexcept;
void on_spi_interrupt() noexcept;

inline void print(std::string_view text) noexcept { board::print(text); }
inline std::uint32_t random() noexcept { return board::Rng::next(); }
inline rtos::net::MacAddress mac_address() noexcept { return board::mac_address(); }

inline void init() noexcept {
    board::init();
    Port::configure(board::sysclk_hz, 1000);
    board::CycleCounter::enable();  // the SPI's timeouts
    board::Rng::init();
    gpio::configure<pins>();
}

/// In the network thread, before the driver is used.
inline void start_interrupts() noexcept {
    Interrupt::init();
    for (const unsigned irq : {unsigned{Interrupt::irq}, unsigned{PolledSpi::irq}}) {
        board::nvic::ipr(irq) = 6u << (8 - board::irq_priority_bits);
        board::nvic::enable(irq);
    }
    Interrupt::enable();
}

}  // namespace target
