// SPDX-License-Identifier: EUPL-1.2
//
// ESP32-S3 UART, interrupt-driven: the configuration is a template argument; the clock source is
// the 40 MHz crystal (UART_SCLK_SEL = 3, the reset value), so the baud rate does not depend on the
// CPU/APB clock tree. Dividers are computed as ESP-IDF's uart_ll_set_baudrate does and checked at
// compile time. The pins go through the GPIO matrix (not configured here: the console UART0 keeps
// the ROM's pins).
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/uart_reg.h, system_reg.h (clock gates
// and resets), hal/uart_ll.h (divider arithmetic, stop-bit encoding); FIFOs 128 bytes (soc_caps.h
// SOC_UART_FIFO_LEN); interrupt sources: soc/interrupts.h.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/sync/spsc_ring.hpp"

namespace rtos::port::esp32s3 {

enum class Parity : std::uint8_t { None, Even, Odd };

struct UartConfig {
    std::uint32_t baud = 115'200;
    Parity parity = Parity::None;
    bool two_stop_bits = false;
    bool loopback = false;  ///< UART_LOOPBACK: TX is fed back to RX inside the chip (tests)
};

/// One UART of the chip.
struct UartHw {
    std::uintptr_t base;
    std::uintptr_t clk_en;  ///< SYSTEM_PERIP_CLK_ENn_REG
    std::uintptr_t rst_en;  ///< SYSTEM_PERIP_RST_ENn_REG
    std::uint32_t bit;
    std::uint8_t source;    ///< interrupt matrix source
};

inline constexpr UartHw uart0_hw{0x6000'0000, 0x600C'0018, 0x600C'0020, 1u << 2, 27};
inline constexpr UartHw uart1_hw{0x6001'0000, 0x600C'0018, 0x600C'0020, 1u << 5, 28};
inline constexpr UartHw uart2_hw{0x6002'E000, 0x600C'001C, 0x600C'0024, 1u << 9, 29};

namespace uart_detail {
inline constexpr std::uint32_t sclk_hz = 40'000'000;  // XTAL_CLK
inline constexpr std::uint32_t fifo_size = 128;
inline constexpr std::uint32_t clkdiv_max = 0xFFF;    // UART_CLKDIV: 12 integer bits
inline constexpr std::uint32_t sclk_div_num_max = 0xFF;

// register offsets
inline constexpr std::uintptr_t fifo = 0x00, int_raw = 0x04, int_st = 0x08, int_ena = 0x0C, int_clr = 0x10,
                                clkdiv = 0x14, status = 0x1C, conf0 = 0x20, conf1 = 0x24, mem_conf = 0x60,
                                clk_conf = 0x78;
// INT_*
inline constexpr std::uint32_t int_rxfifo_full = 1u << 0, int_txfifo_empty = 1u << 1, int_parity_err = 1u << 2,
                               int_frm_err = 1u << 3, int_rxfifo_ovf = 1u << 4, int_rxfifo_tout = 1u << 8,
                               int_tx_done = 1u << 14;
inline constexpr std::uint32_t int_errors = int_parity_err | int_frm_err | int_rxfifo_ovf;
// STATUS
inline constexpr unsigned rxfifo_cnt_shift = 0, txfifo_cnt_shift = 16;
inline constexpr std::uint32_t fifo_cnt_mask = 0x3FF;
// CONF0
inline constexpr std::uint32_t parity_odd = 1u << 0, parity_en = 1u << 1, bit_num_8 = 3u << 2;
inline constexpr unsigned stop_bit_num_shift = 4;  // 1: one stop bit, 3: two (uart_ll.h)
inline constexpr std::uint32_t loopback = 1u << 14, rxfifo_rst = 1u << 17, txfifo_rst = 1u << 18,
                               mem_clk_en = 1u << 28;
// CONF1
inline constexpr unsigned txfifo_empty_thrhd_shift = 10;
inline constexpr std::uint32_t rx_tout_en = 1u << 23;
// MEM_CONF: RX_TOUT_THRHD [26:17] (bit times), RX_SIZE [3:1], TX_SIZE [6:4] (blocks of 128 bytes)
inline constexpr unsigned rx_tout_thrhd_shift = 17;
// CLK_CONF
inline constexpr unsigned sclk_div_num_shift = 12, sclk_sel_shift = 20;
inline constexpr std::uint32_t sclk_sel_xtal = 3, sclk_en = 1u << 22, rst_core = 1u << 23, tx_sclk_en = 1u << 24,
                               rx_sclk_en = 1u << 25;

/// Receive interrupt as soon as this many bytes wait, or after the line was idle for rx_timeout
/// bit times with fewer.
inline constexpr std::uint32_t rx_full_threshold = 64;
inline constexpr std::uint32_t rx_timeout_bits = 20;
/// Refill when the TX FIFO has drained to this.
inline constexpr std::uint32_t tx_empty_threshold = 16;
}  // namespace uart_detail

/// Register values of a UartConfig (computed at compile time).
struct UartRegisters {
    std::uint32_t clkdiv, clk_conf, conf0, conf1, mem_conf;
    std::uint32_t sclk_div;  ///< 1..256
    std::uint32_t div16;     ///< the baud divider in 1/16
};

[[nodiscard]] constexpr UartRegisters uart_registers(const UartConfig& c) noexcept {
    using namespace uart_detail;
    // uart_ll_set_baudrate: the smallest source divider that lets the 12-bit divider reach the rate
    const std::uint64_t per_div = static_cast<std::uint64_t>(clkdiv_max) * c.baud;
    const auto sclk_div = static_cast<std::uint32_t>((sclk_hz + per_div - 1) / per_div);
    const std::uint32_t div16 =
        sclk_div == 0 ? 0 : static_cast<std::uint32_t>((static_cast<std::uint64_t>(sclk_hz) << 4) / (static_cast<std::uint64_t>(c.baud) * sclk_div));
    const std::uint32_t parity = c.parity == Parity::None ? 0 : parity_en | (c.parity == Parity::Odd ? parity_odd : 0);
    return {.clkdiv = (div16 >> 4) | (div16 & 0xF) << 20,
            .clk_conf = (sclk_div - 1) << sclk_div_num_shift | sclk_sel_xtal << sclk_sel_shift | sclk_en | tx_sclk_en |
                        rx_sclk_en,
            .conf0 = mem_clk_en | parity | bit_num_8 | (c.two_stop_bits ? 3u : 1u) << stop_bit_num_shift |
                     (c.loopback ? loopback : 0),
            .conf1 = rx_full_threshold | tx_empty_threshold << txfifo_empty_thrhd_shift | rx_tout_en,
            .mem_conf = rx_timeout_bits << rx_tout_thrhd_shift | 1u << 4 | 1u << 1,
            .sclk_div = sclk_div,
            .div16 = div16};
}

/// Baud rate error of `c` in 1/10000 (0.01 %).
[[nodiscard]] constexpr std::uint32_t uart_baud_error(const UartConfig& c) noexcept {
    const UartRegisters r = uart_registers(c);
    if (r.div16 == 0) {
        return 10'000;
    }
    const std::uint64_t actual = (static_cast<std::uint64_t>(uart_detail::sclk_hz) << 4) / (static_cast<std::uint64_t>(r.div16) * r.sclk_div);
    const std::uint64_t diff = actual > c.baud ? actual - c.baud : c.baud - actual;
    return static_cast<std::uint32_t>(diff * 10'000 / c.baud);
}

template <UartConfig C>
consteval UartRegisters checked_uart_registers() {
    constexpr UartRegisters r = uart_registers(C);
    static_assert(C.baud > 0 && r.div16 >= 16, "baud rate too high for the 40 MHz UART clock (divider < 1)");
    static_assert(r.sclk_div >= 1 && r.sclk_div - 1 <= uart_detail::sclk_div_num_max, "baud rate too low (SCLK_DIV_NUM > 255)");
    static_assert((r.div16 >> 4) <= uart_detail::clkdiv_max);
    static_assert(uart_baud_error(C) <= 200, "baud rate error above 2 %");
    return r;
}

struct UartStats {
    std::uint32_t overruns = 0;      ///< RX FIFO overflow: the ISR came too late
    std::uint32_t frame_errors = 0;  ///< framing or parity error
    std::uint32_t rx_dropped = 0;    ///< receive ring full: the thread reads too slowly
};

/// Interrupt-driven UART. Route Hw.source to a CPU interrupt and call on_irq() from it; one thread
/// uses the read/write side.
template <UartHw Hw, UartConfig Config, std::size_t RxBytes = 256, std::size_t TxBytes = 256>
class BufferedUart {
public:
    static constexpr std::uintptr_t base = Hw.base;
    static constexpr std::uint8_t source = Hw.source;

    /// Clock on, reset, configure, FIFOs empty, receive interrupts on.
    void start() noexcept {
        using namespace uart_detail;
        constexpr UartRegisters r = checked_uart_registers<Config>();
        reg(Hw.clk_en) = reg(Hw.clk_en) | Hw.bit;
        reg(Hw.rst_en) = reg(Hw.rst_en) | Hw.bit;
        reg(Hw.rst_en) = reg(Hw.rst_en) & ~Hw.bit;
        at(int_ena) = 0;
        at(clk_conf) = r.clk_conf | rst_core;  // the core in reset while the clock settles (uart_ll / periph reset)
        at(clk_conf) = r.clk_conf;
        at(clkdiv) = r.clkdiv;
        at(mem_conf) = r.mem_conf;
        at(conf1) = r.conf1;
        at(conf0) = r.conf0 | rxfifo_rst | txfifo_rst;
        at(conf0) = r.conf0;
        at(int_clr) = ~0u;
        at(int_ena) = int_rxfifo_full | int_rxfifo_tout | int_errors;
    }

    // ---- thread side -------------------------------------------------------------------

    /// Queue `data` for sending; returns how much fit (never waits).
    std::size_t write(std::span<const std::byte> data) noexcept {
        const std::size_t n = tx_.write(data);
        if (n != 0) {
            // Read-modify-write races with the ISR clearing TXFIFO_EMPTY only harmlessly: at worst
            // one more interrupt that finds the ring empty.
            at(uart_detail::int_ena) = at(uart_detail::int_ena) | uart_detail::int_txfifo_empty;
        }
        return n;
    }

    [[nodiscard]] std::size_t tx_space() const noexcept { return tx_.space(); }

    /// Received bytes, up to out.size() (never waits).
    std::size_t read(std::span<std::byte> out) noexcept { return rx_.read(out); }

    [[nodiscard]] std::size_t available() const noexcept { return rx_.size(); }

    /// Everything queued has left the shift register.
    [[nodiscard]] bool tx_idle() const noexcept {
        using namespace uart_detail;
        return tx_.size() == 0 && ((at(status) >> txfifo_cnt_shift) & fifo_cnt_mask) == 0 &&
               (at(int_raw) & int_tx_done) != 0;
    }

    [[nodiscard]] const UartStats& stats() const noexcept { return stats_; }

    // ---- interrupt side ----------------------------------------------------------------

    void on_irq() noexcept {
        using namespace uart_detail;
        const std::uint32_t st = at(int_st);
        if ((st & int_errors) != 0) {
            stats_.overruns += (st & int_rxfifo_ovf) != 0;
            stats_.frame_errors += (st & (int_parity_err | int_frm_err)) != 0;
        }
        for (std::uint32_t n = (at(status) >> rxfifo_cnt_shift) & fifo_cnt_mask; n != 0; --n) {
            const auto b = static_cast<std::byte>(at(fifo) & 0xFF);
            if (rx_.write(std::span(&b, 1)) == 0) {
                ++stats_.rx_dropped;
            }
        }
        at(int_clr) = st & (int_rxfifo_full | int_rxfifo_tout | int_errors);  // after draining: FULL is a level
        if ((at(int_ena) & int_txfifo_empty) != 0) {
            std::uint32_t space = fifo_size - ((at(status) >> txfifo_cnt_shift) & fifo_cnt_mask);
            for (; space != 0; --space) {
                std::byte b;
                if (tx_.read(std::span(&b, 1)) == 0) {
                    at(int_ena) = at(int_ena) & ~int_txfifo_empty;
                    break;
                }
                at(fifo) = static_cast<std::uint32_t>(b);
            }
            at(int_clr) = int_txfifo_empty;
        }
    }

private:
    static volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
    static volatile std::uint32_t& at(std::uintptr_t offset) noexcept { return reg(Hw.base + offset); }

    ByteRing<RxBytes> rx_;
    ByteRing<TxBytes> tx_;
    UartStats stats_{};
};

}  // namespace rtos::port::esp32s3
