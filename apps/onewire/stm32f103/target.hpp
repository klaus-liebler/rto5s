// SPDX-License-Identifier: MIT
//
// 1-Wire test, bare STM32F103xB: USART2's TX on PA2, DMA1 channels 7 (TX) and 6 (RX); SYSCLK 64 MHz from
// the HSI, console USART1 on PA9 at 115200 baud. The first-generation USART.
#pragma once

#include <array>
#include <cstdint>
#include <string_view>

#include "rtos/port/cm3/port.hpp"
#include "rtos/port/stm32f1/clocks.hpp"
#include "rtos/port/stm32f1/onewire.hpp"

#define ONEWIRE_BIND_KERNEL(kernel_object) RTOS_CM3_BIND_KERNEL(kernel_object)
#define ONEWIRE_INTERRUPTS(Bus)                                          \
    extern "C" void USART2_IRQHandler() noexcept { Bus::on_usart_irq(); } \
    extern "C" void DMA1_Channel6_IRQHandler() noexcept { Bus::on_dma_irq(); }

namespace target {

namespace f1 = rtos::port::stm32f1;
using Port = rtos::port::cm3::Cm3Port;
using Console = f1::Usart<f1::UsartId::Usart1>;

inline constexpr f1::rcc::ClockTree clocks{.pll_mul = 16};
inline constexpr std::array console_pins{f1::gpio::alternate({f1::gpio::GpioPort::A, 9}, f1::gpio::Signal::USART1_TX)};

inline f1::OneWireBuffer buffer;
using TxDma = f1::DmaChannel<{.request = f1::DmaRequest::Usart2Tx, .direction = f1::DmaDirection::MemoryToPeripheral}>;
using RxDma = f1::DmaChannel<{.request = f1::DmaRequest::Usart2Rx, .direction = f1::DmaDirection::PeripheralToMemory}>;
template <class Wait>
using Bus = f1::OneWireUart<f1::UsartId::Usart2, {.kernel_hz = clocks.pclk1_hz(), .pin = {f1::gpio::GpioPort::A, 2}},
                            TxDma, RxDma, buffer, Wait>;

inline void print(std::string_view text) noexcept { Console::write(text); }
inline void flush() noexcept { Console::flush(); }
inline void init() noexcept {
    (void)f1::rcc::configure_clocks<clocks>();  // HSI only: cannot fail
    f1::gpio::configure<console_pins>();
    Console::configure<f1::UartConfig{.kernel_hz = clocks.pclk2_hz(), .baud = 115'200}>();
    Port::configure(clocks.sysclk_hz(), 1000);
}

/// The USART gives a semaphore (kernel-aware priority); the DMA interrupt switches the strong pullup
/// and calls no kernel service: above the kernel's lock.
template <class Bus>
void start_interrupts() noexcept {
    namespace nvic = rtos::port::cortex_m::nvic;
    nvic::ipr(Bus::irq_usart) = 6u << (8 - rtos::config::port::nvic_priority_bits);
    nvic::ipr(Bus::irq_dma) = 1u << (8 - rtos::config::port::nvic_priority_bits);
    nvic::enable(Bus::irq_usart);
    nvic::enable(Bus::irq_dma);
}

}  // namespace target
