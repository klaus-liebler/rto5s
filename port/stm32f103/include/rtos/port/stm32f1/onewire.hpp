// SPDX-License-Identifier: MIT
//
// STM32F103 1-Wire master on a USART: the shared driver (stm32/onewire_usart.hpp: how it works and how
// to wire it up) with this chip's USARTs, TX pins and DMA requests.
// Every request has one fixed DMA1 channel (RM0008 table 78).
#pragma once

#include <array>
#include <cstdint>

#include "rtos/port/stm32/onewire_usart.hpp"
#include "rtos/port/stm32f1/dma.hpp"
#include "rtos/port/stm32f1/gpio.hpp"
#include "rtos/port/stm32f1/usart.hpp"

namespace rtos::port::stm32f1 {

using stm32::OneWireBuffer, stm32::OneWireUartConfig;

namespace onewire_detail {
struct Resources {
    gpio::Signal tx;
    DmaRequest tx_request, rx_request;
};
[[nodiscard]] consteval Resources resources(UsartId id) {
    switch (id) {
        case UsartId::Usart1: return {gpio::Signal::USART1_TX, DmaRequest::Usart1Tx, DmaRequest::Usart1Rx};
        case UsartId::Usart2: return {gpio::Signal::USART2_TX, DmaRequest::Usart2Tx, DmaRequest::Usart2Rx};
        case UsartId::Usart3: return {gpio::Signal::USART3_TX, DmaRequest::Usart3Tx, DmaRequest::Usart3Rx};
    }
    return {};
}

/// The pin: CRL/CRH nibble and, for the strong pullup, the port's ODR.
template <gpio::PinConfig Config>
struct Line {
    static void init() noexcept { gpio::configure<std::array{Config}>(); }
    /// Released open-drain output first, then push-pull: no glitch on the line.
    static void strong_pullup() noexcept {
        const std::uint32_t m = cortex_m::mask_irq();
        gpio::write(Config.pin, true);
        gpio::set_nibble(Config.pin, gpio::nibble(gpio::output(Config.pin, true, gpio::Speed::Low, true)));
        gpio::set_nibble(Config.pin, gpio::nibble(gpio::output(Config.pin, true)));
        cortex_m::restore_irq(m);
    }
    static void release() noexcept {
        const std::uint32_t m = cortex_m::mask_irq();
        gpio::set_nibble(Config.pin, gpio::nibble(gpio::output(Config.pin, true, gpio::Speed::Low, true)));
        gpio::set_nibble(Config.pin, gpio::nibble(Config));
        cortex_m::restore_irq(m);
    }
};

template <UsartId Id, OneWireUartConfig Config, class TxDma, class RxDma, OneWireBuffer& Buffer, class Wait>
struct Master {
    static_assert(TxDma::config.request == resources(Id).tx_request, "TxDma must serve this USART's TX request");
    static_assert(RxDma::config.request == resources(Id).rx_request, "RxDma must serve this USART's RX request");
    static constexpr gpio::PinConfig pin =
        gpio::alternate(Config.pin, resources(Id).tx, gpio::Speed::Low, /*open_drain=*/true);
    using type = stm32::OneWireUsart<stm32::v1::OneWireUsartRegisters<usart_hw(Id)>, Config.kernel_hz, Line<pin>,
                                     TxDma, RxDma, Buffer, Wait>;
};
}  // namespace onewire_detail

/// 1-Wire master on USART `Id`; Config.pin is one of its TX pins (checked against the pin database).
template <UsartId Id, OneWireUartConfig Config, class TxDma, class RxDma, OneWireBuffer& Buffer,
          devices::onewire::TransferWait Wait>
using OneWireUart = typename onewire_detail::Master<Id, Config, TxDma, RxDma, Buffer, Wait>::type;

}  // namespace rtos::port::stm32f1
