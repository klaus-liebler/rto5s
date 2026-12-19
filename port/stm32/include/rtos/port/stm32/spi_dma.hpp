// SPDX-License-Identifier: MIT
//
// STM32H5/H7 SPI master whose long transfers run by DMA while the calling thread sleeps. The calls are
// those of SpiMaster (stm32/spi.hpp; concept rtos::devices::SpiBus), so a device driver takes either:
//
//   using Polled = h5::SpiMaster<h5::SpiId::Spi1, {...}>;
//   using TxDma = h5::DmaChannel<{.channel = 0, .request = h5::DmaRequest::Spi1Tx,
//                                 .direction = h5::DmaDirection::MemoryToPeripheral}>;
//   using RxDma = h5::DmaChannel<{.channel = 1, .request = h5::DmaRequest::Spi1Rx,
//                                 .direction = h5::DmaDirection::PeripheralToMemory, .priority = 1}>;
//   using Spi = h5::SpiDmaMaster<Polled, TxDma, RxDma, Wait, rtos::config::spi::dma_min_bytes>;
//   extern "C" void SPI1_IRQHandler() noexcept { Spi::on_irq(); }   // a kernel-aware priority
//
// A transfer of at least MinBytes whose buffers the DMA can use goes by DMA: the thread starts it,
// sleeps in Wait::wait() and is woken by the SPI's end-of-transfer interrupt (EOT), one interrupt per
// transfer. Everything else - a few register bytes, a buffer the DMA does not reach - is polled, because
// a sleep and a wake-up cost more than the bytes take. Which memory counts as usable is the chip's
// business (dma_usable() in stm32h5/spi.hpp, stm32h7/spi.hpp).
//
// The receive channel should have the higher priority: if it falls behind, the RxFIFO overruns. A
// transfer that does not end within timeout_us is stopped, its channels too, and returns false; no DMA
// writes into `rx` after that. One thread at a time, as with every master.
#pragma once

#include <contracts>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/devices/spi.hpp"
#include "rtos/port/cortex_m/cycle_counter.hpp"
#include "rtos/port/stm32/spi.hpp"

namespace rtos::port::stm32 {

/// Buffers at `p` of `bytes`: the DMA reaches them and no cache lies between it and the CPU.
using DmaUsable = bool (*)(const void* p, std::size_t bytes) noexcept;

template <class Spi, class TxDma, class RxDma, devices::SpiWait Wait, std::size_t MinBytes, DmaUsable Usable>
class SpiDmaMaster {
    static_assert(MinBytes >= 1, "SpiDmaMaster: MinBytes is at least 1");
    static_assert(Spi::dma_request_tx != 0, "this SPI has no request at the chip's DMA");
    static_assert(static_cast<std::uint8_t>(TxDma::config.request) == Spi::dma_request_tx, "TxDma: not this SPI's TX request");
    static_assert(static_cast<std::uint8_t>(RxDma::config.request) == Spi::dma_request_rx, "RxDma: not this SPI's RX request");
    static_assert(TxDma::id != RxDma::id, "one DMA channel for each direction");
    using Direction = decltype(TxDma::config.direction);
    static_assert(TxDma::config.direction == Direction::MemoryToPeripheral &&
                      RxDma::config.direction == Direction::PeripheralToMemory,
                  "TxDma: memory to peripheral, RxDma: peripheral to memory");

public:
    static constexpr std::uintptr_t base = Spi::base;  ///< the instance (resource checks: rtos/distinct.hpp)
    static constexpr std::uint8_t irq = Spi::irq;
    static constexpr std::uint32_t bus_hz = Spi::bus_hz;

    /// The SPI and both DMA channels. The application enables the interrupt `irq` before the first
    /// transfer.
    static void init() noexcept {
        Spi::init();
        TxDma::init();
        RxDma::init();
    }

    static bool transfer(std::span<const std::byte> tx, std::span<std::byte> rx,
                         std::uint32_t timeout_us = 10'000) noexcept {
        contract_assert(tx.size() == rx.size() && tx.size() <= 0xFFFF);
        if (!by_dma(tx) || !by_dma(rx)) {
            return Spi::transfer(tx, rx, timeout_us);
        }
        Wait::reset();
        return Spi::template start_dma_transfer<TxDma, RxDma>(tx, rx) && ended(timeout_us) && received();
    }

    static bool write(std::span<const std::byte> tx, std::uint32_t timeout_us = 10'000) noexcept {
        contract_assert(tx.size() <= 0xFFFF);
        if (!by_dma(tx)) {
            return Spi::write(tx, timeout_us);
        }
        Wait::reset();
        return Spi::template start_dma_write<TxDma>(tx) && ended(timeout_us);
    }

    static bool read(std::span<std::byte> rx, std::byte fill = std::byte{0xFF},
                     std::uint32_t timeout_us = 10'000) noexcept {
        contract_assert(rx.size() <= 0xFFFF);
        if (!by_dma(rx)) {
            return Spi::read(rx, fill, timeout_us);
        }
        Wait::reset();
        return Spi::template start_dma_read<TxDma, RxDma>(rx, fill) && ended(timeout_us) && received();
    }

    /// The SPI's interrupt handler.
    static void on_irq() noexcept {
        if (Spi::finish_dma()) {
            Wait::signal();
        }
    }

private:
    static bool by_dma(std::span<const std::byte> bytes) noexcept {
        return bytes.size() >= MinBytes && Usable(bytes.data(), bytes.size());
    }

    static bool ended(std::uint32_t timeout_us) noexcept {
        if (Wait::wait(timeout_us)) {
            return true;
        }
        Spi::template abort_dma<TxDma, RxDma>();
        return false;
    }

    /// EOT means that the last bit was sampled; its byte leaves the RxFIFO a few bus cycles later.
    /// ST's HAL waits for the DMA first and enables the EOT interrupt then - two interrupts; by the time
    /// the thread runs the DMA is done, so this loop normally does not turn.
    static bool received() noexcept {
        const std::uint32_t start = cortex_m::CycleCounter::now();
        while (!RxDma::done()) {
            if (RxDma::failed() || cortex_m::CycleCounter::now() - start > grace_cycles) {
                Spi::template abort_dma<TxDma, RxDma>();
                return false;
            }
        }
        __asm volatile("dsb" ::: "memory");  // read what the DMA wrote
        return true;
    }
    static constexpr std::uint32_t grace_cycles = 10'000;  // at least 20 us
};

}  // namespace rtos::port::stm32
