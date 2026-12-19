// SPDX-License-Identifier: MIT
//
// The streams of the STM32's DMA1/DMA2 with FIFOs (STM32H743: RM0433 chapter DMA, STM32F407: RM0090
// chapter 10; registers and bits are the same in both SVDs). What differs is the way a request
// reaches a stream: the H7's DMAMUX1 routes any request to any stream (stm32h7/dma.hpp), on the F4
// SxCR.CHSEL picks one of the eight requests wired to the stream (stm32f4/dma.hpp).
//
// Direct mode (no FIFO), single transfers of `items` data (SxNDTR, at most 65535), one request per item.
#pragma once

#include <cstddef>
#include <cstdint>

#include "rtos/port/cortex_m/registers.hpp"

namespace rtos::port::stm32 {

enum class DmaDirection : std::uint8_t { MemoryToPeripheral, PeripheralToMemory };

namespace dma_stream_detail {
[[nodiscard]] constexpr std::uint32_t log2(std::uint8_t bytes) noexcept { return bytes == 4 ? 2 : (bytes == 2 ? 1 : 0); }
inline constexpr std::uint32_t cr_en = 1u << 0, cr_teie = 1u << 2, cr_tcie = 1u << 4, cr_dir_m2p = 1u << 6,
                               cr_minc = 1u << 10;
inline constexpr std::uint32_t cr_psize_pos = 11, cr_msize_pos = 13, cr_pl_pos = 16;
// LISR/HISR, LIFCR/HIFCR: 6 bits per stream (FEIF, -, DMEIF, TEIF, HTIF, TCIF) at 0, 6, 16, 22
inline constexpr std::uint32_t flag_teif = 1u << 3, flag_tcif = 1u << 5, flags_all = 0x3Du;
[[nodiscard]] constexpr unsigned flag_shift(unsigned stream) noexcept {
    constexpr unsigned shifts[4] = {0, 6, 16, 22};
    return shifts[stream % 4];
}
}  // namespace dma_stream_detail

/// SxCR without EN, the interrupt enables and the F4's CHSEL.
[[nodiscard]] constexpr std::uint32_t dma_stream_cr(DmaDirection direction, bool memory_increment,
                                                    std::uint8_t peripheral_bytes, std::uint8_t memory_bytes,
                                                    std::uint8_t priority) noexcept {
    using namespace dma_stream_detail;
    return (direction == DmaDirection::MemoryToPeripheral ? cr_dir_m2p : 0u) | (memory_increment ? cr_minc : 0u) |
           (log2(peripheral_bytes) << cr_psize_pos) | (log2(memory_bytes) << cr_msize_pos) |
           (static_cast<std::uint32_t>(priority) << cr_pl_pos);
}

/// NVIC line of DMA `controller` (1, 2) stream `stream`: DMAx_Streamy_IRQn, the same numbers on the
/// H743 (stm32h743xx.h) and the F407 (SVD STM32F407).
[[nodiscard]] constexpr std::uint8_t dma_irq(unsigned controller, unsigned stream) noexcept {
    if (controller == 1) {
        return stream == 7 ? std::uint8_t{47} : static_cast<std::uint8_t>(11 + stream);
    }
    return stream <= 4 ? static_cast<std::uint8_t>(56 + stream) : static_cast<std::uint8_t>(68 + stream - 5);
}

struct DmaStreamHw {
    std::uintptr_t controller_base;  ///< DMA1 or DMA2
    unsigned stream;                 ///< 0..7
    std::uint32_t cr;                ///< dma_stream_cr(), plus CHSEL on the F4
};

/// One stream; the chip's DmaChannel adds init() (clock, request routing) and the configuration.
template <DmaStreamHw Hw>
class DmaStream {
    static_assert(Hw.stream <= 7, "the streams are 0..7");
    static constexpr DmaStreamHw hw = Hw;
    static constexpr std::uintptr_t stream = hw.controller_base + 0x10 + 0x18 * hw.stream;
    static constexpr unsigned shift = dma_stream_detail::flag_shift(hw.stream);

public:
    /// Move `items` data between `memory` and the register at `peripheral_address`; false if
    /// the stream is still busy or `items` is 0 or above 65535.
    static bool start(std::uintptr_t peripheral_address, const void* memory, std::size_t items,
                      bool interrupt = false) noexcept {
        using namespace dma_stream_detail;
        if (items == 0 || items > 0xFFFF || busy()) {
            return false;
        }
        disable();
        IFCR::write(flags_all << shift);
        PAR::write(static_cast<std::uint32_t>(peripheral_address));
        M0AR::write(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(memory)));
        NDTR::write(static_cast<std::uint32_t>(items));
        FCR::write(0);  // direct mode
        CR::write(hw.cr | (interrupt ? cr_tcie | cr_teie : 0u) | cr_en);
        return true;
    }

    /// The last transfer completed (TCIF).
    [[nodiscard]] static bool done() noexcept { return ((ISR::read() >> shift) & dma_stream_detail::flag_tcif) != 0; }
    /// A bus error stopped the stream (TEIF; the hardware cleared EN).
    [[nodiscard]] static bool failed() noexcept { return ((ISR::read() >> shift) & dma_stream_detail::flag_teif) != 0; }
    /// Enabled and data left to move.
    [[nodiscard]] static bool busy() noexcept {
        return (CR::read() & dma_stream_detail::cr_en) != 0 && (NDTR::read() & 0xFFFFu) != 0;
    }
    /// Data items still to move.
    [[nodiscard]] static std::uint32_t remaining() noexcept { return NDTR::read() & 0xFFFFu; }
    /// In the ISR: acknowledge the flags.
    static void clear() noexcept { IFCR::write(dma_stream_detail::flags_all << shift); }

    /// Abort: disable the stream (it becomes idle, the registers writable again).
    static void stop() noexcept {
        disable();
        IFCR::write(dma_stream_detail::flags_all << shift);
    }

private:
    /// EN = 0 takes effect after the current data item: wait until the stream reads disabled.
    static void disable() noexcept {
        CR::write(CR::read() & ~dma_stream_detail::cr_en);
        while ((CR::read() & dma_stream_detail::cr_en) != 0) {
        }
    }

    using ISR = cortex_m::Reg<hw.controller_base + (hw.stream < 4 ? 0x00 : 0x04)>;
    using IFCR = cortex_m::Reg<hw.controller_base + (hw.stream < 4 ? 0x08 : 0x0C)>;
    using CR = cortex_m::Reg<stream + 0x00>;
    using NDTR = cortex_m::Reg<stream + 0x04>;
    using PAR = cortex_m::Reg<stream + 0x08>;
    using M0AR = cortex_m::Reg<stream + 0x0C>;
    using FCR = cortex_m::Reg<stream + 0x14>;
};

}  // namespace rtos::port::stm32
