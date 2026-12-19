// SPDX-License-Identifier: MIT
//
// STM32H563 SPI master: the shared STM32 driver (stm32/spi.hpp) with the H563's instances
// (RM0481 chapter SPI; addresses, clock gates, IRQ numbers: SVD v1.8).
//
//   constexpr SpiConfig hx711{.kernel_hz = board::pll1_q_hz, .max_bus_hz = 1'000'000};
//   using Scale = SpiMaster<SpiId::Spi2, hx711>;
//   Scale::init();
//   Scale::transfer(tx, rx);              // full duplex, tx.size() == rx.size()
//
// Long transfers by GPDMA1 while the thread sleeps: SpiDmaMaster (stm32/spi_dma.hpp).
//
// Kernel clock: RCC_CCIPR3 reset selection - pll1_q for SPI1-3, PCLK2 for SPI4.
#pragma once

#include <cstddef>
#include <cstdint>

#include "rtos/port/stm32/spi.hpp"
#include "rtos/port/stm32/spi_dma.hpp"
#include "rtos/port/stm32h5/chip.hpp"
#include "rtos/port/stm32h5/gpdma.hpp"
#include "rtos/port/stm32h5/rcc.hpp"

namespace rtos::port::stm32h5 {

using stm32::spi_bus_hz, stm32::spi_mbr, stm32::SpiConfig;

enum class SpiId : std::uint8_t { Spi1, Spi2, Spi3, Spi4 };

/// FIFO: ST HAL IS_SPI_FULL_INSTANCE (SPI1-3) 16 bytes, SPI4 8 bytes. DMA requests: stm32h5xx_hal_dma.h.
[[nodiscard]] consteval stm32::SpiHw spi_hw(SpiId id) {
    constexpr auto dma = [](DmaRequest r) { return static_cast<std::uint8_t>(r); };
    switch (id) {
        case SpiId::Spi1: return {periph_alias + 0x0001'3000, rcc::gate::spi1, 55, 16, dma(DmaRequest::Spi1Rx), dma(DmaRequest::Spi1Tx)};
        case SpiId::Spi2: return {periph_alias + 0x0000'3800, rcc::gate::spi2, 56, 16, dma(DmaRequest::Spi2Rx), dma(DmaRequest::Spi2Tx)};
        case SpiId::Spi3: return {periph_alias + 0x0000'3C00, rcc::gate::spi3, 57, 16, dma(DmaRequest::Spi3Rx), dma(DmaRequest::Spi3Tx)};
        case SpiId::Spi4: return {periph_alias + 0x0001'4C00, rcc::gate::spi4, 82, 8, dma(DmaRequest::Spi4Rx), dma(DmaRequest::Spi4Tx)};
    }
    return {};
}

template <SpiId Id, SpiConfig Config>
using SpiMaster = stm32::SpiMaster<spi_hw(Id), Config>;

/// Memory the SPI's DMA may use: the internal SRAM and the flash. No cache lies in front of the SRAM
/// for the CPU, and the flash only changes when it is programmed. External memory is behind DCACHE1.
[[nodiscard]] inline bool dma_usable(const void* p, std::size_t bytes) noexcept {
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    const auto in = [&](std::uintptr_t start, std::size_t size) {
        return a >= start && bytes <= size && a - start <= size - bytes;
    };
    return in(sram_base, sram_bytes) || in(flash_base, flash_bytes);
}

template <class Spi, class TxDma, class RxDma, devices::SpiWait Wait, std::size_t MinBytes>
using SpiDmaMaster = stm32::SpiDmaMaster<Spi, TxDma, RxDma, Wait, MinBytes, &dma_usable>;

}  // namespace rtos::port::stm32h5
