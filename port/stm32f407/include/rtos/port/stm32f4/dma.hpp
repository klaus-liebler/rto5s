// SPDX-License-Identifier: MIT
//
// STM32F407 DMA1/DMA2 streams: single transfers between memory and a peripheral, paced by the
// peripheral's request (RM0090 Rev 22 chapter 10; registers, bits, IRQ numbers: SVD STM32F407). The
// streams are the same IP as on the STM32H743 (stm32/dma_stream.hpp), without its DMAMUX: every
// request is wired to one or two streams, SxCR.CHSEL picks it among the stream's eight (RM0090 tables
// 42/43). The table below has the USARTs' requests, from ST's STM32CubeMX database
// (DMA-STM32F417_dma_v2_0_Modes.xml); a stream that does not carry the request does not compile.
//
//   using Tx = DmaChannel<{.controller = 1, .stream = 6, .request = DmaRequest::Usart2Tx,
//                          .direction = DmaDirection::MemoryToPeripheral}>;
//
// The same interface as the other DMA drivers (init, start, done, failed, busy, remaining, clear,
// stop). Memory: DMA1/DMA2 do not reach the CCM data RAM (RM0090 2.1).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/port/stm32/dma_stream.hpp"
#include "rtos/port/stm32f4/chip.hpp"
#include "rtos/port/stm32f4/rcc.hpp"

namespace rtos::port::stm32f4 {

enum class DmaRequest : std::uint8_t {
    Usart1Rx, Usart1Tx, Usart2Rx, Usart2Tx, Usart3Rx, Usart3Tx, Usart6Rx, Usart6Tx,
};

using stm32::dma_irq, stm32::DmaDirection;

struct DmaConfig {
    unsigned controller = 1;           ///< DMA1 or DMA2
    unsigned stream;                   ///< 0..7 (one user each)
    DmaRequest request;
    DmaDirection direction;
    std::uint8_t memory_bytes = 1;     ///< 1, 2 or 4; = peripheral_bytes (direct mode)
    std::uint8_t peripheral_bytes = 1; ///< 1, 2 or 4
    bool memory_increment = true;
    std::uint8_t priority = 0;         ///< 0 (low) .. 3 (very high)
};

struct DmaRoute {
    DmaRequest request;
    std::uint8_t controller, stream, channel;
};
inline constexpr std::array dma_routes{
    DmaRoute{DmaRequest::Usart1Rx, 2, 2, 4}, DmaRoute{DmaRequest::Usart1Rx, 2, 5, 4},
    DmaRoute{DmaRequest::Usart1Tx, 2, 7, 4}, DmaRoute{DmaRequest::Usart2Rx, 1, 5, 4},
    DmaRoute{DmaRequest::Usart2Tx, 1, 6, 4}, DmaRoute{DmaRequest::Usart3Rx, 1, 1, 4},
    DmaRoute{DmaRequest::Usart3Tx, 1, 3, 4}, DmaRoute{DmaRequest::Usart3Tx, 1, 4, 7},
    DmaRoute{DmaRequest::Usart6Rx, 2, 1, 5}, DmaRoute{DmaRequest::Usart6Rx, 2, 2, 5},
    DmaRoute{DmaRequest::Usart6Tx, 2, 6, 5}, DmaRoute{DmaRequest::Usart6Tx, 2, 7, 5},
};

/// CHSEL of `request` on this stream; -1 if it is not wired there.
[[nodiscard]] constexpr int dma_chsel(unsigned controller, unsigned stream, DmaRequest request) noexcept {
    for (const DmaRoute& r : dma_routes) {
        if (r.request == request && r.controller == controller && r.stream == stream) {
            return r.channel;
        }
    }
    return -1;
}

/// SxCR for `c` without EN and the interrupt enables.
[[nodiscard]] constexpr std::uint32_t dma_cr(const DmaConfig& c) noexcept {
    return stm32::dma_stream_cr(c.direction, c.memory_increment, c.peripheral_bytes, c.memory_bytes, c.priority) |
           (static_cast<std::uint32_t>(dma_chsel(c.controller, c.stream, c.request)) & 7u) << 25;
}

template <DmaConfig Config>
class DmaChannel : public stm32::DmaStream<{.controller_base = periph_base + (Config.controller == 1 ? 0x2'6000u : 0x2'6400u),
                                            .stream = Config.stream, .cr = dma_cr(Config)}> {
    static_assert(Config.controller == 1 || Config.controller == 2, "the STM32F407 has DMA1 and DMA2");
    static_assert(dma_chsel(Config.controller, Config.stream, Config.request) >= 0,
                  "this request is not wired to this stream (RM0090 tables 42/43)");
    static_assert((Config.memory_bytes == 1 || Config.memory_bytes == 2 || Config.memory_bytes == 4) &&
                      Config.memory_bytes == Config.peripheral_bytes,
                  "direct mode: memory and peripheral data widths 1, 2 or 4 bytes, the same");
    static_assert(Config.priority <= 3, "priority 0..3");

public:
    static constexpr DmaConfig config = Config;
    /// The stream, DMA1 0-7 and DMA2 8-15 (resource checks, rtos/distinct.hpp: no stream twice).
    static constexpr unsigned id = (Config.controller - 1) * 8 + Config.stream;
    static constexpr std::uint8_t irq = dma_irq(Config.controller, Config.stream);

    static void init() noexcept {
        rcc::enable(Config.controller == 1 ? rcc::gate::dma1 : rcc::gate::dma2);
        DmaChannel::stop();
    }
};

}  // namespace rtos::port::stm32f4
