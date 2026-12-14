// SPDX-License-Identifier: MIT
//
// ESP32-S3 UHCI: a UART's data through GDMA, without the CPU per byte (fast links, bulk logs):
//
//   using Link = Uhci<{.uart = 1, .line = {.baud = 921'600}, .tx = {17}, .rx = {18},
//                      .tx_dma = 0, .rx_dma = 1, .dma_max_bytes = 1024, .rx_packet = 256}>;
//   Link::init();
//   Link::receive(buffer);  ... Link::received() -> bytes once Link::rx_done()
//   Link::transmit(data);   ... Link::tx_done()
//
// The UART is configured here (as BufferedUart does, its interrupts off); UHCI0 attaches to it.
// A receive ends (GDMA IN_SUC_EOF) after rx_packet bytes (LEN_EOF, UHCI_PKT_THRS) or, with
// rx_idle_eof, when the line has been idle for the UART's RX timeout. No framing (the separator
// and escape characters are off, as ESP-IDF's uhci driver sets them: "otherwise uhci will lose
// data"), no CRC, no software flow control.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/uhci_reg.h (UHCI0 0x60014000:
// CONF0 0x00 [CLK_EN 11, LEN_EOF_EN 9, UART_IDLE_EOF_EN 8, SEPER_EN 5, UARTn_CE 2..4], INT_CLR
// 0x10, CONF1 0x18, ESCAPE_CONF 0x24, PKT_THRES 0x80 [12:0]), system_reg.h (PERIP_CLK_EN0 / RST_EN0
// UHCI0 bit 8); sequence: esp_hal_uart/esp32s3/include/hal/uhci_ll.h, esp_driver_uart/src/uhci.c
// (uhci_new_controller, uhci_receive, uhci_transmit).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/port/esp32s3/gdma.hpp"
#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/uart.hpp"

namespace rtos::port::esp32s3::uhci {
namespace detail {
inline constexpr std::uintptr_t base = 0x6001'4000;
inline constexpr std::uintptr_t conf0 = base + 0x00, int_clr = base + 0x10, conf1 = base + 0x18,
                                escape_conf = base + 0x24, pkt_thres = base + 0x80;
inline constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
inline constexpr std::uint32_t gate = 1u << 8;
inline constexpr std::uint32_t clk_en = 1u << 11, len_eof_en = 1u << 9, idle_eof_en = 1u << 8;
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace detail

/// CONF0 for a UART and the receive end conditions (uhci_ll_init, attach_uart_port, set_eof_mode;
/// SEPER_EN, HEAD_EN, CRC off).
[[nodiscard]] constexpr std::uint32_t conf0(unsigned uart, bool len_eof, bool idle_eof) noexcept {
    return detail::clk_en | 1u << (2 + uart) | (len_eof ? detail::len_eof_en : 0u) | (idle_eof ? detail::idle_eof_en : 0u);
}
}  // namespace rtos::port::esp32s3::uhci

namespace rtos::port::esp32s3 {

struct UhciConfig {
    std::uint8_t uart = 1;                  ///< 0..2
    UartConfig line{};
    gpio::Pin tx = {0xFF}, rx = {0xFF};     ///< 0xFF: no pad (loopback)
    std::uint8_t tx_dma = 0, rx_dma = 1;    ///< GDMA channels
    std::size_t dma_max_bytes = 1024;
    std::uint16_t rx_packet = 128;          ///< LEN_EOF after this many bytes (1..8191); 0: off
    bool rx_idle_eof = false;               ///< end a receive when the line goes idle
};

template <UhciConfig Config>
class Uhci {
    static_assert(Config.uart < 3, "UHCI: UART0..2");
    static_assert(Config.tx_dma < 5 && Config.rx_dma < 5 && Config.tx_dma != Config.rx_dma, "UHCI: two GDMA channels");
    static_assert(Config.rx_packet < 8192, "UHCI_PKT_THRS: 13 bits");
    static_assert(Config.rx_packet != 0 || Config.rx_idle_eof, "UHCI: a receive must end somehow");
    static_assert(Config.rx_packet <= Config.dma_max_bytes, "UHCI: a packet fits the receive chain");
    static constexpr UartHw hw = Config.uart == 0 ? uart0_hw : Config.uart == 1 ? uart1_hw : uart2_hw;
    static constexpr UartRegisters r = checked_uart_registers<Config.line>();
    static constexpr bool has_tx = Config.tx.number != 0xFF, has_rx = Config.rx.number != 0xFF;
    static_assert(!has_tx || gpio::usable(Config.tx), "UHCI TX: a usable GPIO");
    static_assert(!has_rx || gpio::usable(Config.rx), "UHCI RX: a usable GPIO");
    static constexpr auto pins = [] {
        std::array<gpio::PinConfig, (has_tx ? 1 : 0) + (has_rx ? 1 : 0)> p{};
        std::size_t i = 0;
        if constexpr (has_tx) {
            p[i++] = gpio::peripheral_output(Config.tx, static_cast<gpio::OutSignal>(12 + 3 * Config.uart));
        }
        if constexpr (has_rx) {
            p[i++] = gpio::peripheral_input(Config.rx, static_cast<gpio::InSignal>(12 + 3 * Config.uart), gpio::Pull::Up);
        }
        return p;
    }();

    using TxDma = gdma::Channel<Config.tx_dma>;
    using RxDma = gdma::Channel<Config.rx_dma>;
    static inline gdma::Chain<Config.dma_max_bytes> tx_chain_{}, rx_chain_{};

    static volatile std::uint32_t& uart(std::uintptr_t offset) noexcept { return uhci::detail::at(hw.base + offset); }

public:
    /// The UART (line settings, FIFOs empty, no interrupts), UHCI0 attached to it, GDMA, pins.
    static void init() noexcept {
        using namespace uart_detail;
        if constexpr (!has_rx) {
            // loopback: tie the RX signal high first - a pad still routed to it from earlier use
            // and held low would start a frame in the freshly reset UART before loopback takes
            // over (a garbage byte ahead of the data, measured on the board)
            gpio::constant_input(static_cast<gpio::InSignal>(12 + 3 * Config.uart), true);
        }
        uhci::detail::at(hw.clk_en) = uhci::detail::at(hw.clk_en) | hw.bit;
        uhci::detail::at(hw.rst_en) = uhci::detail::at(hw.rst_en) | hw.bit;
        uhci::detail::at(hw.rst_en) = uhci::detail::at(hw.rst_en) & ~hw.bit;
        uart(int_ena) = 0;
        uart(clk_conf) = r.clk_conf | rst_core;
        uart(clk_conf) = r.clk_conf;
        uart(clkdiv) = r.clkdiv;
        uart(mem_conf) = r.mem_conf;
        uart(uart_detail::conf1) = r.conf1;
        uart(uart_detail::conf0) = r.conf0 | rxfifo_rst | txfifo_rst;
        uart(uart_detail::conf0) = r.conf0;
        uart(int_clr) = ~0u;

        using namespace uhci::detail;
        at(perip_clk_en0) = at(perip_clk_en0) | gate;
        at(perip_rst_en0) = at(perip_rst_en0) | gate;
        at(perip_rst_en0) = at(perip_rst_en0) & ~gate;
        at(uhci::detail::conf0) = clk_en;
        at(uhci::detail::conf0) = uhci::conf0(Config.uart, Config.rx_packet != 0, Config.rx_idle_eof);
        at(uhci::detail::conf1) = 0;
        at(escape_conf) = 0;
        if constexpr (Config.rx_packet != 0) {
            at(pkt_thres) = Config.rx_packet;
        }
        at(uhci::detail::int_clr) = ~0u;
        gdma::enable();
        if constexpr (pins.size() != 0) {
            gpio::configure<pins>();
        }
    }

    /// Receive into `buffer` (internal RAM, a multiple of 4 bytes, up to dma_max_bytes) until a
    /// packet ends; rx_done() then, received() bytes are in it.
    static void receive(std::span<std::byte> buffer) noexcept {
        contract_assert(!buffer.empty() && buffer.size() <= Config.dma_max_bytes && buffer.size() % 4 == 0 &&
                        gdma::reachable(buffer.data(), buffer.size()));
        RxDma::start_rx(gdma::Peripheral::uhci0, rx_chain_.link(buffer));
    }
    [[nodiscard]] static bool rx_done() noexcept { return RxDma::rx_done(); }
    /// Bytes the finished receive wrote (the descriptors' lengths up to the one with SUC_EOF).
    [[nodiscard]] static std::size_t received() noexcept { return rx_chain_.received(); }

    /// Send `data` (internal RAM, up to dma_max_bytes); tx_done() once GDMA has handed the last
    /// byte to the UART (it may still be in the UART's FIFO).
    static void transmit(std::span<const std::byte> data) noexcept {
        contract_assert(!data.empty() && data.size() <= Config.dma_max_bytes && gdma::reachable(data.data(), data.size()));
        TxDma::start_tx(gdma::Peripheral::uhci0, tx_chain_.link(data));
    }
    [[nodiscard]] static bool tx_done() noexcept { return TxDma::tx_done(); }

    /// The GDMA channels free for other peripherals.
    static void release() noexcept {
        TxDma::release();
        RxDma::release();
    }
};

}  // namespace rtos::port::esp32s3
