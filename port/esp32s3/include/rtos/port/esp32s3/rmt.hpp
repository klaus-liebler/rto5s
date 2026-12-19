// SPDX-License-Identifier: MIT
//
// ESP32-S3 RMT: pulse trains out (channels 0..3) and in (channels 4..7), as level/duration
// symbols in the RMT's own RAM. For WS2812 LEDs, IR remote controls, one-wire style protocols,
// measuring pulses.
//
//   using Led = rmt::Tx<{.channel = 0, .pin = {48}, .source_hz = clocks.apb_hz(), .resolution_hz = 10'000'000}>;
//   rmt::enable();
//   Led::init();
//   Led::send(symbols);                   // at most Led::max_symbols
//   while (!Led::done()) {}
//
//   using Ir = rmt::Rx<{.channel = 4, .pin = {5}, .source_hz = ..., .resolution_hz = 1'000'000,
//                       .idle_ticks = 12'000}>;
//   Ir::init(); Ir::start();
//   ... Ir::done() ... Ir::read(buffer)   // the symbols up to the idle gap
//
// A symbol (rmt_symbol_word_t) is two parts: level0 for duration0 ticks, then level1 for
// duration1 ticks, durations 0..32767; a duration of 0 ends a transmission, and ends what a
// receiver recorded (the part in which the line went idle). A tick is 1/resolution_hz.
//
// Clock: the group clock is APB (80 MHz) undivided, the same for all channels (rmt::enable);
// each channel divides it by 1..256, so resolution_hz is source_hz / 1..256 (312.5 kHz .. 80
// MHz, a whole divider: checked at compile time).
//
// Memory: each channel uses its own block of 48 words (MEM_SIZE 1): a transmission holds up to
// 47 symbols plus the end marker, a reception up to 48. A transmit channel may take the blocks of
// the transmit channels behind it as well (TxConfig::mem_blocks, MEM_SIZE: 48 * blocks - 1
// symbols; rmt_ll.h rmt_ll_tx_set_mem_blocks). Longer trains (block wrap with refill,
// DMA on channel 3/7), carrier modulation and demodulation, loop and sync modes are not used.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/rmt_reg.h, reg_base.h
// (DR_REG_RMT_BASE 0x60016000), ld/esp32s3.peripherals.ld (RMTMEM 0x60016800), soc_caps.h (48
// words per channel), system_reg.h (PERIP_CLK_EN0/RST_EN0 RMT bit 9), gpio_sig_map.h
// (RMT_SIG_OUT0..3 / RMT_SIG_IN0..3: 81..84); symbol: esp_hal_rmt/include/hal/rmt_types.h;
// sequences: esp_hal_rmt/esp32s3/include/hal/rmt_ll.h, esp_hal_rmt/rmt_hal.c,
// esp_driver_rmt/src/rmt_tx.c, rmt_rx.c.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/port/esp32s3/gpio.hpp"

namespace rtos::port::esp32s3::rmt {

using Symbol = std::uint32_t;

inline constexpr std::uint32_t max_duration = 0x7FFF;
inline constexpr std::size_t block_words = 48;  // SOC_RMT_MEM_WORDS_PER_CHANNEL

[[nodiscard]] constexpr Symbol symbol(bool level0, std::uint32_t duration0, bool level1, std::uint32_t duration1) noexcept {
    return (duration0 & max_duration) | (level0 ? 1u << 15 : 0u) | (duration1 & max_duration) << 16 |
           (level1 ? 1u << 31 : 0u);
}
[[nodiscard]] constexpr std::uint32_t duration0(Symbol s) noexcept { return s & max_duration; }
[[nodiscard]] constexpr bool level0(Symbol s) noexcept { return (s >> 15 & 1) != 0; }
[[nodiscard]] constexpr std::uint32_t duration1(Symbol s) noexcept { return s >> 16 & max_duration; }
[[nodiscard]] constexpr bool level1(Symbol s) noexcept { return (s >> 31) != 0; }

/// The channel divider for a resolution: source_hz / resolution_hz if that is a whole 1..256, else 0.
[[nodiscard]] constexpr std::uint32_t channel_divider(std::uint32_t source_hz, std::uint32_t resolution_hz) noexcept {
    if (resolution_hz == 0 || source_hz % resolution_hz != 0) {
        return 0;
    }
    const std::uint32_t d = source_hz / resolution_hz;
    return d >= 1 && d <= 256 ? d : 0;
}

struct TxConfig {
    std::uint8_t channel;          ///< 0..3
    gpio::Pin pin;
    std::uint32_t source_hz;       ///< the group clock: clocks.apb_hz()
    std::uint32_t resolution_hz;   ///< ticks per second
    bool idle_high = false;        ///< the level the pad holds when nothing is sent
    /// RAM blocks of 48 words (MEM_SIZE): the channel's own and the following ones, which the
    /// channels behind it then cannot use; 1..4 - channel.
    std::uint8_t mem_blocks = 1;
};

struct RxConfig {
    std::uint8_t channel;          ///< 4..7
    gpio::Pin pin;
    std::uint32_t source_hz;
    std::uint32_t resolution_hz;
    std::uint16_t idle_ticks;      ///< no edge for this long ends the reception (1..32767)
    std::uint8_t filter_cycles = 0;  ///< pulses shorter than this many group-clock cycles are ignored; 0: no filter
    gpio::Pull pull = gpio::Pull::None;
};

namespace detail {
inline constexpr std::uintptr_t base = 0x6001'6000, mem = 0x6001'6800;
inline constexpr std::uintptr_t int_raw = 0x70, int_st = 0x74, int_ena = 0x78, int_clr = 0x7C, sys_conf = 0xC0;
inline constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
inline constexpr std::uint32_t gate = 1u << 9;
// SYS_CONF: APB_FIFO_MASK (RAM by address), SCLK_DIV_NUM 0 (/1), SCLK_SEL 1 (APB), SCLK_ACTIVE, CLK_EN
inline constexpr std::uint32_t sys_conf_value = 1u << 0 | 1u << 24 | 1u << 26 | 1u << 31;
// TX CHnCONF0 (0x20 + 4n)
inline constexpr std::uint32_t tx_start = 1u << 0, mem_rd_rst = 1u << 1, tx_apb_mem_rst = 1u << 2,
                               idle_out_lv = 1u << 5, idle_out_en = 1u << 6, tx_stop = 1u << 7,
                               tx_conf_update = 1u << 24;
inline constexpr unsigned tx_div_shift = 8, tx_mem_size_shift = 16;
// RX CHmCONF0 / CONF1 (0x30 + 8(m-4), +4)
inline constexpr unsigned rx_idle_thres_shift = 8, rx_mem_size_shift = 24;
inline constexpr std::uint32_t rx_en = 1u << 0, mem_wr_rst = 1u << 1, rx_apb_mem_rst = 1u << 2, mem_owner_hw = 1u << 3,
                               rx_filter_en = 1u << 4, rx_conf_update = 1u << 15;
inline constexpr unsigned rx_filter_thres_shift = 5;

inline volatile std::uint32_t& reg(std::uintptr_t offset) noexcept {
    return *reinterpret_cast<volatile std::uint32_t*>(base + offset);
}
inline volatile std::uint32_t* block(unsigned channel) noexcept {
    return reinterpret_cast<volatile std::uint32_t*>(mem + channel * block_words * 4);
}
}  // namespace detail

/// The RMT's clock gate out of reset, the group clock (APB / 1), RAM access by address. Before the
/// channels' init; again (by a second driver on the RMT) it changes nothing.
inline void enable() noexcept {
    using namespace detail;
    auto& clk = *reinterpret_cast<volatile std::uint32_t*>(perip_clk_en0);
    auto& rs = *reinterpret_cast<volatile std::uint32_t*>(perip_rst_en0);
    if ((clk & gate) == 0 || (rs & gate) != 0) {
        clk = clk | gate;
        rs = rs | gate;
        rs = rs & ~gate;  // INT_ENA is 0: the channels are polled unless their driver enables interrupts
    }
    reg(sys_conf) = sys_conf_value;
}

/// Interrupts of the channels (bits as in RMT_INT_RAW: CHn_TX_END n, CHm_RX_END 12 + m). One CPU
/// interrupt serves the whole RMT (source::rmt). From threads of the same priority or before the start.
inline void enable_interrupts(std::uint32_t bits) noexcept { detail::reg(detail::int_ena) = detail::reg(detail::int_ena) | bits; }
/// The enabled interrupts that are raised.
[[nodiscard]] inline std::uint32_t pending() noexcept { return detail::reg(detail::int_st); }
inline void acknowledge(std::uint32_t bits) noexcept { detail::reg(detail::int_clr) = bits; }

template <TxConfig Config>
class Tx {
    static_assert(Config.channel < 4, "RMT transmit channels: 0..3");
    static_assert(gpio::usable(Config.pin), "RMT pin: a GPIO that exists and is not flash/PSRAM");
    static constexpr std::uint32_t div = channel_divider(Config.source_hz, Config.resolution_hz);
    static_assert(div != 0, "RMT resolution: source_hz / resolution_hz must be a whole 1..256");
    static_assert(Config.mem_blocks >= 1 && Config.channel + Config.mem_blocks <= 4,
                  "RMT transmit memory: 1..4 - channel blocks (the transmit channels' blocks)");
    static constexpr std::uintptr_t conf0 = 0x20 + 4u * Config.channel;
    static constexpr std::uint32_t conf_value = (div & 0xFF) << detail::tx_div_shift |
                                                std::uint32_t{Config.mem_blocks} << detail::tx_mem_size_shift |
                                                detail::idle_out_en | (Config.idle_high ? detail::idle_out_lv : 0u);

public:
    static constexpr std::uint32_t end_bit = 1u << Config.channel;  ///< CHn_TX_END
    static constexpr std::size_t max_symbols = block_words * Config.mem_blocks - 1;

    /// The channel's clock and idle level; the caller configures the pad.
    static void init_channel() noexcept { detail::reg(conf0) = conf_value | detail::tx_conf_update; }
    /// The channel and its pad (RMT_SIG_OUTn through the GPIO matrix).
    static void init() noexcept {
        init_channel();
        constexpr auto sig = static_cast<gpio::OutSignal>(static_cast<unsigned>(gpio::OutSignal::RMT_SIG_OUT0) + Config.channel);
        constexpr std::array pins{gpio::peripheral_output(Config.pin, sig)};
        gpio::configure<pins>();
    }
    /// Sends the symbols (rmt_tx.c: reset the read pointer, fill the block, end marker, start).
    static void send(std::span<const Symbol> symbols) noexcept {
        contract_assert(!symbols.empty() && symbols.size() <= max_symbols);
        using namespace detail;
        reg(conf0) = conf_value | mem_rd_rst | tx_apb_mem_rst;
        reg(conf0) = conf_value;
        volatile std::uint32_t* b = block(Config.channel);
        for (std::size_t i = 0; i < symbols.size(); ++i) {
            b[i] = symbols[i];
        }
        b[symbols.size()] = 0;  // duration 0: the end
        reg(int_clr) = end_bit;
        reg(conf0) = conf_value | tx_conf_update | tx_start;
    }
    /// The last symbol has gone out (TX_END); the pad is at the idle level.
    [[nodiscard]] static bool done() noexcept { return (detail::reg(detail::int_raw) & end_bit) != 0; }
    /// Stops a transmission at once.
    static void stop() noexcept { detail::reg(conf0) = conf_value | detail::tx_stop | detail::tx_conf_update; }
};

template <RxConfig Config>
class Rx {
    static_assert(Config.channel >= 4 && Config.channel < 8, "RMT receive channels: 4..7");
    static_assert(gpio::usable(Config.pin), "RMT pin: a GPIO that exists and is not flash/PSRAM");
    static constexpr std::uint32_t div = channel_divider(Config.source_hz, Config.resolution_hz);
    static_assert(div != 0, "RMT resolution: source_hz / resolution_hz must be a whole 1..256");
    static_assert(Config.idle_ticks >= 1 && Config.idle_ticks <= max_duration, "RMT idle threshold: 1..32767 ticks");
    static constexpr unsigned m = Config.channel - 4u;
    static constexpr std::uintptr_t conf0 = 0x30 + 8u * m, conf1 = conf0 + 4, status = 0x60 + 4u * m;
    static constexpr std::uint32_t conf0_value(std::uint32_t idle_ticks) noexcept {
        return (div & 0xFF) | idle_ticks << detail::rx_idle_thres_shift | 1u << detail::rx_mem_size_shift;
    }
    static constexpr std::uint32_t conf1_value =
        (Config.filter_cycles != 0 ? detail::rx_filter_en | std::uint32_t{Config.filter_cycles}
                                                               << detail::rx_filter_thres_shift
                                   : 0u);

public:
    static constexpr std::uint32_t end_bit = 1u << (16 + m);  ///< CHm_RX_END
    static constexpr std::size_t max_symbols = block_words;

    /// The channel's clock, idle threshold and filter; the caller configures the pad.
    static void init_channel() noexcept {
        detail::reg(conf0) = conf0_value(Config.idle_ticks);
        detail::reg(conf1) = conf1_value | detail::rx_conf_update;
    }
    /// The channel and its pad (RMT_SIG_INm through the GPIO matrix).
    static void init() noexcept {
        init_channel();
        constexpr auto sig = static_cast<gpio::InSignal>(static_cast<unsigned>(gpio::InSignal::RMT_SIG_IN0) + m);
        constexpr std::array pins{gpio::peripheral_input(Config.pin, sig, Config.pull)};
        gpio::configure<pins>();
    }
    /// Starts receiving (rmt_rx.c rmt_receive: reset the write pointer, the RMT owns the block, RX_EN).
    static void start() noexcept {
        using namespace detail;
        reg(int_clr) = end_bit | 1u << (20 + m);
        reg(conf1) = conf1_value | mem_wr_rst | rx_apb_mem_rst | mem_owner_hw;
        reg(conf1) = conf1_value | mem_owner_hw | rx_en | rx_conf_update;
    }
    /// start() with another idle threshold than the configured one (1..32767 ticks).
    static void start(std::uint16_t idle_ticks) noexcept {
        contract_assert(idle_ticks >= 1 && idle_ticks <= max_duration);
        detail::reg(conf0) = conf0_value(idle_ticks);
        start();
    }
    /// The line has been idle for idle_ticks after the last edge (RX_END).
    [[nodiscard]] static bool done() noexcept { return (detail::reg(detail::int_raw) & end_bit) != 0; }
    /// After done(): receiving off, the block back to the CPU, the recorded symbols into `out`;
    /// returns how many (the last one ends with a duration of 0).
    static std::size_t read(std::span<Symbol> out) noexcept {
        using namespace detail;
        reg(conf1) = conf1_value | rx_conf_update;
        const std::uint32_t waddr = reg(status) & 0x3FF;  // MEM_WADDR_EX: words into the RMT RAM
        std::size_t n = waddr - Config.channel * block_words;
        n = n > block_words ? block_words : n;
        n = n > out.size() ? out.size() : n;
        const volatile std::uint32_t* b = block(Config.channel);
        for (std::size_t i = 0; i < n; ++i) {
            out[i] = b[i];
        }
        return n;
    }
};

}  // namespace rtos::port::esp32s3::rmt
