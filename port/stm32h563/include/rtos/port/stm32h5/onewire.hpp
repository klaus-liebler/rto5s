// SPDX-License-Identifier: MIT
//
// STM32H563 1-Wire master on a USART: the shared driver (stm32/onewire_usart.hpp: how it works and how
// to wire it up) with this chip's USARTs, TX pins and DMA requests.
// The buffer belongs in non-cacheable memory (RTOS_DMA_BUFFER, cache.hpp).
#pragma once

#include <array>
#include <cstdint>

#include "rtos/port/stm32/onewire_usart.hpp"
#include "rtos/port/stm32h5/gpdma.hpp"
#include "rtos/port/stm32h5/gpio.hpp"
#include "rtos/port/stm32h5/usart.hpp"

namespace rtos::port::stm32h5 {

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
        case UsartId::Uart4: return {gpio::Signal::UART4_TX, DmaRequest::Uart4Tx, DmaRequest::Uart4Rx};
        case UsartId::Uart5: return {gpio::Signal::UART5_TX, DmaRequest::Uart5Tx, DmaRequest::Uart5Rx};
        case UsartId::Uart7: return {gpio::Signal::UART7_TX, DmaRequest::Uart7Tx, DmaRequest::Uart7Rx};
        case UsartId::Uart8: return {gpio::Signal::UART8_TX, DmaRequest::Uart8Tx, DmaRequest::Uart8Rx};
        case UsartId::Uart9: return {gpio::Signal::UART9_TX, DmaRequest::Uart9Tx, DmaRequest::Uart9Rx};
        case UsartId::Uart12: return {gpio::Signal::UART12_TX, DmaRequest::Uart12Tx, DmaRequest::Uart12Rx};
    }
    return {};
}

template <gpio::PinConfig Config>
struct Line : stm32::OneWirePin<gpio::hw, Config.pin> {
    static void init() noexcept { gpio::configure<std::array{Config}>(); }
};

template <UsartId Id, OneWireUartConfig Config, class TxDma, class RxDma, OneWireBuffer& Buffer, class Wait>
struct Master {
    static_assert(TxDma::config.request == resources(Id).tx_request, "TxDma must serve this USART's TX request");
    static_assert(RxDma::config.request == resources(Id).rx_request, "RxDma must serve this USART's RX request");
    static constexpr gpio::PinConfig pin =
        gpio::alternate(Config.pin, resources(Id).tx, gpio::Speed::Low, gpio::Pull::None, /*open_drain=*/true);
    using type = stm32::OneWireUsart<stm32::OneWireUsartRegisters<usart_hw(Id)>, Config.kernel_hz, Line<pin>,
                                     TxDma, RxDma, Buffer, Wait>;
};
}  // namespace onewire_detail

/// 1-Wire master on USART `Id`; Config.pin is one of its TX pins (checked against the pin database).
template <UsartId Id, OneWireUartConfig Config, class TxDma, class RxDma, OneWireBuffer& Buffer,
          devices::onewire::TransferWait Wait>
using OneWireUart = typename onewire_detail::Master<Id, Config, TxDma, RxDma, Buffer, Wait>::type;

}  // namespace rtos::port::stm32h5
