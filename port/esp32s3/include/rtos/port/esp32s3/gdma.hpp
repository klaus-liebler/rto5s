// SPDX-License-Identifier: MIT
//
// ESP32-S3 GDMA: the general DMA controller that the SPI, I2S, LCD_CAM, AES, SHA, ADC and RMT
// peripherals use. Five channels, each with a transmit (OUT: memory to peripheral) and a receive
// (IN: peripheral to memory) half; a half is connected to one peripheral and walks a linked list
// of descriptors in internal RAM.
//
//   gdma::enable();                                   // clock gate of the controller
//   gdma::Chain<4096> tx_chain;                       // descriptors for up to 4096 bytes
//   gdma::Channel<0>::start_tx(gdma::Peripheral::spi2, tx_chain.link(bytes));
//
// The channel is a template argument (a firmware assigns its channels at compile time, as its
// peripherals: no allocator). A descriptor holds at most 4092 bytes (ESP-IDF's
// DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED); a Chain<N> has the descriptors for N bytes. Buffers
// and descriptors must lie in internal RAM (the DMA's address field is 20 bits, above them
// 0x3FC: SRAM's data bus), receive buffers word-aligned with a length that is a multiple of 4.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/gdma_reg.h (channel stride 0xC0),
// reg_base.h (DR_REG_GDMA_BASE), system_reg.h (PERIP_CLK_EN1/RST_EN1 DMA bit 6); descriptor:
// esp_hal_dma/include/hal/dma_types.h; sequences: esp_hal_dma/esp32s3/include/hal/gdma_ll.h
// (reset_channel, connect_to_periph, set_desc_addr, start).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace rtos::port::esp32s3::gdma {

/// GDMA_PERI_IN_SEL / PERI_OUT_SEL values (soc/gdma_channel.h SOC_GDMA_TRIG_PERIPH_*).
enum class Peripheral : std::uint8_t { spi2 = 0, spi3 = 1, uhci0 = 2, i2s0 = 3, i2s1 = 4, lcd_cam = 5, aes = 6,
                                       sha = 7, adc = 8, rmt = 9, none = 0x3F };

/// dma_descriptor_t: dw0 = size [11:0], length [23:12], err_eof [28], suc_eof [30], owner [31].
struct alignas(4) Descriptor {
    volatile std::uint32_t dw0;
    const volatile void* buffer;
    Descriptor* next;
};
static_assert(sizeof(void*) != 4 || sizeof(Descriptor) == 12, "dma_descriptor_t: 12 bytes on the chip");

inline constexpr std::uint32_t max_descriptor_bytes = 4092;
inline constexpr std::uint32_t owner_dma = 1u << 31, suc_eof = 1u << 30;

[[nodiscard]] constexpr std::uint32_t descriptor_word(std::uint32_t size, std::uint32_t length, bool last) noexcept {
    return owner_dma | (last ? suc_eof : 0u) | (length & 0xFFF) << 12 | (size & 0xFFF);
}

/// Internal SRAM on the data bus, the only memory the GDMA reaches (soc.h SOC_DMA_LOW/HIGH).
[[nodiscard]] inline bool reachable(const volatile void* p, std::size_t n) noexcept {
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    return a >= 0x3FC8'8000 && a + n <= 0x3FD0'0000;
}

/// Descriptors for up to MaxBytes, linked over a buffer.
template <std::size_t MaxBytes>
class Chain {
    static constexpr std::size_t count = MaxBytes == 0 ? 1 : (MaxBytes + max_descriptor_bytes - 1) / max_descriptor_bytes;
    std::array<Descriptor, count> d_{};

public:
    static constexpr std::size_t max_bytes = MaxBytes;
    /// Links `bytes`; the last descriptor carries suc_eof. For a receive chain `size` counts:
    /// the hardware fills up to it; for a transmit chain `length` (both are set to the bytes).
    Descriptor* link(std::span<const std::byte> bytes) noexcept {
        contract_assert(bytes.size() <= MaxBytes && !bytes.empty());
        std::size_t i = 0;
        for (std::size_t at = 0; at < bytes.size(); at += max_descriptor_bytes, ++i) {
            const std::size_t n = bytes.size() - at < max_descriptor_bytes ? bytes.size() - at : max_descriptor_bytes;
            const bool last = at + n == bytes.size();
            d_[i].dw0 = descriptor_word(static_cast<std::uint32_t>(n), static_cast<std::uint32_t>(n), last);
            d_[i].buffer = bytes.data() + at;
            d_[i].next = last ? nullptr : &d_[i + 1];
        }
        return d_.data();
    }
    /// After a receive: the bytes the hardware wrote (the descriptors' lengths up to the one it
    /// marked suc_eof).
    [[nodiscard]] std::size_t received() const noexcept {
        std::size_t n = 0;
        for (const auto& d : d_) {
            const std::uint32_t w = d.dw0;
            n += (w >> 12) & 0xFFF;
            if ((w & suc_eof) != 0 || d.next == nullptr) {
                break;
            }
        }
        return n;
    }
};

namespace detail {
inline constexpr std::uintptr_t base = 0x6003'F000, stride = 0xC0;
inline constexpr std::uintptr_t in_conf0 = 0x00, in_int_raw = 0x08, in_int_clr = 0x14, in_link = 0x20, in_peri_sel = 0x48;
inline constexpr std::uintptr_t out_conf0 = 0x60, out_int_raw = 0x68, out_int_clr = 0x74, out_link = 0x80,
                                out_peri_sel = 0xA8;
inline constexpr std::uintptr_t misc_conf = 0x3C8;
inline constexpr std::uintptr_t perip_clk_en1 = 0x600C'001C, perip_rst_en1 = 0x600C'0024;
inline constexpr std::uint32_t gate = 1u << 6;
inline constexpr std::uint32_t rst = 1u << 0;
inline constexpr std::uint32_t out_eof_mode = 1u << 3;           // OUT_CONF0: EOF when the data left the FIFO
inline constexpr std::uint32_t in_link_start = 1u << 22, in_link_auto_ret = 1u << 20;
inline constexpr std::uint32_t out_link_start = 1u << 21;
inline constexpr std::uint32_t link_addr = 0xF'FFFF;
inline constexpr std::uint32_t in_suc_eof_int = 1u << 1, out_eof_int = 1u << 1, out_total_eof_int = 1u << 3;
inline constexpr std::uint32_t misc_clk_en = 1u << 4;

inline volatile std::uint32_t& reg(std::uintptr_t offset) noexcept {
    return *reinterpret_cast<volatile std::uint32_t*>(base + offset);
}
}  // namespace detail

/// The controller's clock gate (PERIP_CLK_EN1 DMA) out of reset, its register clock on. Once.
inline void enable() noexcept {
    using namespace detail;
    auto& clk = *reinterpret_cast<volatile std::uint32_t*>(perip_clk_en1);
    auto& rs = *reinterpret_cast<volatile std::uint32_t*>(perip_rst_en1);
    if ((clk & gate) == 0 || (rs & gate) != 0) {
        clk = clk | gate;
        rs = rs | gate;
        rs = rs & ~gate;
    }
    reg(misc_conf) = misc_clk_en;
}

template <unsigned Index>
struct Channel {
    static_assert(Index < 5, "GDMA channels 0..4");
    static constexpr unsigned index = Index;

    /// Transmit `chain` to `p`: reset the OUT half, connect it, start it at the first descriptor.
    static void start_tx(Peripheral p, const Descriptor* chain) noexcept {
        using namespace detail;
        reg(Index * stride + out_conf0) = out_eof_mode | rst;
        reg(Index * stride + out_conf0) = out_eof_mode;
        reg(Index * stride + out_peri_sel) = static_cast<std::uint32_t>(p);
        reg(Index * stride + out_int_clr) = ~0u;
        reg(Index * stride + out_link) = (reinterpret_cast<std::uintptr_t>(chain) & link_addr) | out_link_start;
    }
    /// Receive from `p` into `chain`.
    static void start_rx(Peripheral p, const Descriptor* chain) noexcept {
        using namespace detail;
        reg(Index * stride + in_conf0) = rst;
        reg(Index * stride + in_conf0) = 0;
        reg(Index * stride + in_peri_sel) = static_cast<std::uint32_t>(p);
        reg(Index * stride + in_int_clr) = ~0u;
        reg(Index * stride + in_link) = (reinterpret_cast<std::uintptr_t>(chain) & link_addr) | in_link_auto_ret |
                                        in_link_start;
    }
    /// Disconnect both halves (PERI_SEL to none), so that another peripheral may use the channel.
    static void release() noexcept {
        using namespace detail;
        reg(Index * stride + out_peri_sel) = static_cast<std::uint32_t>(Peripheral::none);
        reg(Index * stride + in_peri_sel) = static_cast<std::uint32_t>(Peripheral::none);
    }
    /// The transmit list's last descriptor has gone out (OUT_TOTAL_EOF).
    [[nodiscard]] static bool tx_done() noexcept {
        return (detail::reg(Index * detail::stride + detail::out_int_raw) & detail::out_total_eof_int) != 0;
    }
    /// A receive descriptor with suc_eof has been filled (IN_SUC_EOF: the peripheral ended the data).
    [[nodiscard]] static bool rx_done() noexcept {
        return (detail::reg(Index * detail::stride + detail::in_int_raw) & detail::in_suc_eof_int) != 0;
    }
};

}  // namespace rtos::port::esp32s3::gdma
