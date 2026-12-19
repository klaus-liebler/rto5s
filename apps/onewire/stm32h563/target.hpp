// SPDX-License-Identifier: MIT
//
// 1-Wire test, STM32H563 (FCU board package): UART5's TX on PC12, GPDMA1 channels 0 and 1.
#pragma once

#include <cstdint>
#include <string_view>

#include "board/fcu.hpp"
#include "rtos/port/cm33/port.hpp"
#include "rtos/port/stm32h5/cache.hpp"
#include "rtos/port/stm32h5/onewire.hpp"

#define ONEWIRE_BIND_KERNEL(kernel_object) RTOS_CM33_BIND_KERNEL(kernel_object)
#define ONEWIRE_INTERRUPTS(Bus)                                         \
    extern "C" void UART5_IRQHandler() noexcept { Bus::on_usart_irq(); } \
    extern "C" void GPDMA1_CH1_IRQHandler() noexcept { Bus::on_dma_irq(); }

namespace target {

namespace h5 = rtos::port::stm32h5;
using Port = rtos::port::cm33::Cm33Port;

RTOS_DMA_BUFFER inline h5::OneWireBuffer buffer;
using TxDma = h5::DmaChannel<{.channel = 0, .request = h5::DmaRequest::Uart5Tx,
                              .direction = h5::DmaDirection::MemoryToPeripheral}>;
using RxDma = h5::DmaChannel<{.channel = 1, .request = h5::DmaRequest::Uart5Rx,
                              .direction = h5::DmaDirection::PeripheralToMemory}>;
template <class Wait>
using Bus = h5::OneWireUart<h5::UsartId::Uart5,
                            {.kernel_hz = board::clocks.pclk1_hz(), .pin = {h5::gpio::GpioPort::C, 12}}, TxDma, RxDma,
                            buffer, Wait>;

inline void print(std::string_view text) noexcept { board::print(text); }
inline void flush() noexcept { board::flush(); }
inline void init() noexcept {
    board::init();
    Port::configure(board::sysclk_hz, 1000);
}

/// The USART gives a semaphore (kernel-aware priority); the DMA interrupt switches the strong pullup
/// and calls no kernel service: above the kernel's lock.
template <class Bus>
void start_interrupts() noexcept {
    namespace nvic = rtos::port::cm33::nvic;
    nvic::ipr(Bus::irq_usart) = 6u << (8 - rtos::config::port::nvic_priority_bits);
    nvic::ipr(Bus::irq_dma) = 1u << (8 - rtos::config::port::nvic_priority_bits);
    nvic::enable(Bus::irq_usart);
    nvic::enable(Bus::irq_dma);
}

}  // namespace target
