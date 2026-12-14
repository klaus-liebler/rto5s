// SPDX-License-Identifier: MIT
//
// ESP32-S3 I2S, standard (Philips) format, stereo, master: the transmitter makes BCK and WS, the
// receiver of the same port shares them (TX_CONF.SIG_LOOPBACK, ESP-IDF's full duplex), samples go
// from and to memory through two GDMA channels.
//
//   using Codec = I2s<{.port = 0, .sample_rate_hz = 48'000, .bits = 16, .bck = {4}, .ws = {5},
//                      .dout = {6}, .din = {7}, .tx_dma = 1, .rx_dma = 2, .dma_max_bytes = 4096}>;
//   Codec::init();
//   Codec::start(tx_bytes, rx_bytes);   // both at once; either may be empty
//   while (!Codec::rx_done()) {}        // rx_bytes filled
//   Codec::stop();
//
// Frame: two slots (left, right) of `bits` each, data width = slot width, WS low for the left slot
// and changing one BCK before the MSB (bit shift), MSB first; in memory one sample per 1, 2 or 4
// bytes (8, 16, 24/32 bits), little endian, left then right. Clocks from PLL_F160M (160 MHz):
// MCLK = sample rate * mclk_multiple, by the fractional divider N + b/a (ESP-IDF's
// hal_utils_calc_clk_div_frac_accurate, computed at compile time), BCK = MCLK / bck_div, with
// bck_div = mclk_multiple / (2 * bits) a whole number >= 2. The transmitter stops when its data
// runs out (TX_STOP_EN): no clocks after the last frame; a receive buffer longer than what the
// transmitter sends never completes. The receive length is at most 4095 bytes (RX_EOF_NUM).
// Not here: slave mode, TDM with more slots, PDM, mono, 24-bit packing, interrupts.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/i2s_reg.h (I2S0 0x6000F000, I2S1
// 0x6002D000), system_reg.h (PERIP_CLK_EN0/RST_EN0 I2S0 bit 4, I2S1 bit 21), gpio_sig_map.h
// (I2S0O_BCK 22, I2S0O_WS 24, I2S0O_SD/I2S0I_SD 25; I2S1 28, 29, 30); sequences:
// esp_hal_i2s/esp32s3/include/hal/i2s_ll.h (raw clock division order, update before start),
// esp_hal_i2s/i2s_hal.c (i2s_hal_std_set_tx_slot/rx_slot), esp_driver_i2s/i2s_std.c (clocks),
// i2s_common.c (RX_EOF_NUM = the receive buffer's bytes).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/port/esp32s3/gdma.hpp"
#include "rtos/port/esp32s3/gpio.hpp"

namespace rtos::port::esp32s3::i2s {

inline constexpr std::uint32_t source_hz = 160'000'000;  // PLL_F160M

/// MCLK = source / (integer + numerator / denominator).
struct MclkDivision {
    std::uint32_t integer = 0, numerator = 0, denominator = 2;
};

/// hal_utils_calc_clk_div_frac_accurate with ESP-IDF's I2S limits (integer 1..255, fraction
/// denominators below 512); integer 0: not reachable.
[[nodiscard]] constexpr MclkDivision mclk_division(std::uint32_t src_hz, std::uint32_t mclk_hz) noexcept {
    constexpr std::uint32_t max_fract = 512, max_integ = 256, min_integ = 1;
    MclkDivision d{};
    if (mclk_hz == 0) {
        return d;
    }
    std::uint32_t integ = src_hz / mclk_hz;
    const std::uint32_t error = src_hz % mclk_hz;
    if (error != 0) {
        if (error < mclk_hz - mclk_hz / (max_fract - 1) * 2) {
            std::uint32_t min = ~0u;
            for (std::uint32_t a = 2; min != 0 && a < max_fract; ++a) {
                const std::uint32_t b = static_cast<std::uint32_t>((std::uint64_t{a} * error + mclk_hz / 2) / mclk_hz);
                const std::uint64_t lhs = std::uint64_t{mclk_hz} * b, rhs = std::uint64_t{error} * a;
                const std::uint64_t sub = lhs > rhs ? lhs - rhs : rhs - lhs;
                if (sub < min) {
                    d.denominator = a;
                    d.numerator = b;
                    min = static_cast<std::uint32_t>(sub);
                }
            }
        } else {
            ++integ;
        }
    }
    if (integ < min_integ || integ >= max_integ) {
        return {};
    }
    d.integer = integ;
    return d;
}

/// The MCLK the division gives (rounded as ESP-IDF does).
[[nodiscard]] constexpr std::uint32_t mclk_hz(std::uint32_t src_hz, MclkDivision d) noexcept {
    if (d.integer == 0) {
        return 0;
    }
    if (d.numerator == 0) {
        return src_hz / d.integer;
    }
    const std::uint64_t t = std::uint64_t{d.integer} * d.denominator + d.numerator;
    return static_cast<std::uint32_t>((std::uint64_t{src_hz} * d.denominator + t / 2) / t);
}

/// CLKM_DIV_CONF fields for a division (i2s_ll_tx_set_mclk): yn1 [27], x [26:18], y [17:9], z [8:0].
[[nodiscard]] constexpr std::uint32_t clkm_div_conf(MclkDivision d) noexcept {
    std::uint32_t x = 0, y = 0, z = 0, yn1 = 0;
    if (d.denominator != 0 && d.numerator != 0) {
        yn1 = d.numerator * 2 > d.denominator ? 1u : 0u;
        z = yn1 ? d.denominator - d.numerator : d.numerator;
        x = d.denominator / z - 1;
        y = d.denominator % z;
    }
    return yn1 << 27 | (x & 0x1FF) << 18 | (y & 0x1FF) << 9 | (z & 0x1FF);
}

/// TX_CONF1 / RX_CONF1 for the standard format: MSB shift, chan/half-sample/data bits, BCK
/// divider, WS width one slot (TX also BCK_NO_DLY, its reset value).
[[nodiscard]] constexpr std::uint32_t conf1(unsigned bits, unsigned bck_div, bool tx) noexcept {
    const std::uint32_t b = bits - 1;
    return (tx ? 1u << 30 : 0u) | 1u << 29 | b << 24 | b << 18 | b << 13 | (bck_div - 1) << 7 | b;
}

namespace detail {
inline constexpr std::uintptr_t base[2] = {0x6000'F000, 0x6002'D000};
inline constexpr std::uint32_t gate[2] = {1u << 4, 1u << 21};
inline constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
inline constexpr std::uintptr_t int_raw = 0x0C, int_clr = 0x18, rx_conf = 0x20, tx_conf = 0x24, rx_conf1 = 0x28,
                                tx_conf1 = 0x2C, rx_clkm_conf = 0x30, tx_clkm_conf = 0x34, rx_clkm_div_conf = 0x38,
                                tx_clkm_div_conf = 0x3C, rx_tdm_ctrl = 0x50, tx_tdm_ctrl = 0x54, rx_eof_num = 0x64;
// TX_CONF / RX_CONF
inline constexpr std::uint32_t reset = 1u << 0, fifo_reset = 1u << 1, run = 1u << 2, slave_mod = 1u << 3,
                               update = 1u << 8, mono_fst_vld = 1u << 9, pcm_bypass = 1u << 12, tx_stop_en = 1u << 13,
                               left_align = 1u << 15, tdm_en = 1u << 19, sig_loopback = 1u << 27;
// CLKM_CONF: CLKM_DIV_NUM [7:0], CLK_ACTIVE [26], CLK_SEL [28:27] (2: PLL_F160M), TX: CLK_EN [29]
inline constexpr std::uint32_t clk_active = 1u << 26, clk_sel_pll160 = 2u << 27, clk_en = 1u << 29;
inline constexpr std::uint32_t two_slots = 1u << 16 | 3u;  // TDM_TOT_CHAN_NUM 1, channels 0 and 1
}  // namespace detail

}  // namespace rtos::port::esp32s3::i2s

namespace rtos::port::esp32s3 {

struct I2sConfig {
    std::uint8_t port;                      ///< 0..1
    std::uint32_t sample_rate_hz;
    std::uint8_t bits = 16;                 ///< 8, 16, 24 or 32 per slot
    std::uint32_t mclk_multiple = 256;      ///< MCLK / sample rate
    gpio::Pin bck, ws;
    gpio::Pin dout = {0xFF};                ///< 0xFF: no transmit data pin
    gpio::Pin din = {0xFF};                 ///< 0xFF: none; the same pad as dout reads it back
    std::uint8_t tx_dma = 0, rx_dma = 1;    ///< GDMA channels 0..4
    std::size_t dma_max_bytes = 4092;
};

template <I2sConfig Config>
class I2s {
    static constexpr i2s::MclkDivision div = i2s::mclk_division(i2s::source_hz, Config.sample_rate_hz * Config.mclk_multiple);
    static constexpr std::uint32_t bck_div = Config.mclk_multiple / (2u * Config.bits);
    static_assert(Config.port < 2, "I2S ports 0..1");
    static_assert(Config.bits == 8 || Config.bits == 16 || Config.bits == 24 || Config.bits == 32, "I2S slot bits: 8/16/24/32");
    static_assert(div.integer >= 2, "I2S: MCLK (sample rate * mclk_multiple) out of 160 MHz / 2..255");
    static_assert(Config.mclk_multiple % (2u * Config.bits) == 0 && bck_div >= 2 && bck_div <= 64,
                  "I2S: mclk_multiple must be 2..64 frames of 2 * bits");
    static_assert(Config.tx_dma < 5 && Config.rx_dma < 5 && Config.tx_dma != Config.rx_dma, "I2S: two GDMA channels 0..4");
    static_assert(gpio::usable(Config.bck) && gpio::usable(Config.ws), "I2S BCK/WS: usable GPIOs");
    static constexpr bool has_dout = Config.dout.number != 0xFF, has_din = Config.din.number != 0xFF;
    static_assert(!has_dout || gpio::usable(Config.dout), "I2S DOUT: a usable GPIO");
    static_assert(!has_din || gpio::usable(Config.din), "I2S DIN: a usable GPIO");

    static constexpr std::uintptr_t base = i2s::detail::base[Config.port];
    static volatile std::uint32_t& reg(std::uintptr_t off) noexcept {
        return *reinterpret_cast<volatile std::uint32_t*>(base + off);
    }
    static volatile std::uint32_t& sys(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }

    using TxDma = gdma::Channel<Config.tx_dma>;
    using RxDma = gdma::Channel<Config.rx_dma>;
    static constexpr gdma::Peripheral dma_peripheral = Config.port == 0 ? gdma::Peripheral::i2s0 : gdma::Peripheral::i2s1;
    static constexpr unsigned sig_bck = Config.port == 0 ? 22 : 28, sig_ws = Config.port == 0 ? 24 : 29,
                              sig_sd = Config.port == 0 ? 25 : 30;

    static constexpr auto pins = [] {
        using gpio::OutSignal, gpio::InSignal;
        constexpr bool loop = has_dout && has_din && Config.dout.number == Config.din.number;
        constexpr std::size_t n = 2 + (has_dout ? 1 : 0) + (has_din && !loop ? 1 : 0);
        std::array<gpio::PinConfig, n> p{};
        p[0] = gpio::peripheral_output(Config.bck, static_cast<OutSignal>(sig_bck));
        p[1] = gpio::peripheral_output(Config.ws, static_cast<OutSignal>(sig_ws));
        std::size_t i = 2;
        if constexpr (loop) {
            p[i++] = gpio::peripheral_inout(Config.dout, static_cast<InSignal>(sig_sd), static_cast<OutSignal>(sig_sd),
                                            false, gpio::Pull::None);
        } else {
            if constexpr (has_dout) {
                p[i++] = gpio::peripheral_output(Config.dout, static_cast<OutSignal>(sig_sd));
            }
            if constexpr (has_din) {
                p[i++] = gpio::peripheral_input(Config.din, static_cast<InSignal>(sig_sd));
            }
        }
        return p;
    }();

    struct Chains {
        gdma::Chain<Config.dma_max_bytes> tx, rx;
    };
    static inline Chains chains_{};

    static void set_clock(std::uintptr_t clkm_conf, std::uintptr_t clkm_div_conf, std::uint32_t extra) noexcept {
        using namespace i2s::detail;
        // i2s_ll_tx_set_raw_clk_div: a small division first, then the target in this order
        reg(clkm_conf) = extra | clk_active | clk_sel_pll160 | 2;
        reg(clkm_div_conf) = 1u << 9;  // y 1, x z yn1 0
        reg(clkm_div_conf) = i2s::clkm_div_conf(div);
        reg(clkm_conf) = extra | clk_active | clk_sel_pll160 | div.integer;
    }
    static void pulse(std::uintptr_t conf, std::uint32_t bits) noexcept {
        reg(conf) = reg(conf) | bits;
        reg(conf) = reg(conf) & ~bits;
    }
    static void apply(std::uintptr_t conf) noexcept {
        reg(conf) = reg(conf) | i2s::detail::update;
        while ((reg(conf) & i2s::detail::update) != 0) {
        }
    }

public:
    static constexpr i2s::MclkDivision mclk_division = div;
    static constexpr std::uint32_t mclk_hz = i2s::mclk_hz(i2s::source_hz, div);
    static constexpr std::uint32_t bck_divider = bck_div;

    /// Clock gate, clocks, both directions in the standard format (receiver sharing the
    /// transmitter's BCK/WS), GDMA clock, pins.
    static void init() noexcept {
        using namespace i2s::detail;
        const std::uint32_t g = gate[Config.port];
        sys(perip_clk_en0) = sys(perip_clk_en0) | g;
        sys(perip_rst_en0) = sys(perip_rst_en0) | g;
        sys(perip_rst_en0) = sys(perip_rst_en0) & ~g;
        gdma::enable();
        set_clock(tx_clkm_conf, tx_clkm_div_conf, clk_en);
        set_clock(rx_clkm_conf, rx_clkm_div_conf, 0);  // MCLK_SEL 0: MCLK from the transmitter
        reg(tx_conf) = sig_loopback | tdm_en | left_align | tx_stop_en | pcm_bypass | mono_fst_vld;
        reg(tx_conf1) = i2s::conf1(Config.bits, bck_div, true);
        reg(tx_tdm_ctrl) = two_slots;
        reg(rx_conf) = tdm_en | left_align | pcm_bypass | slave_mod;
        reg(rx_conf1) = i2s::conf1(Config.bits, bck_div, false);
        reg(rx_tdm_ctrl) = two_slots;
        pulse(tx_conf, reset | fifo_reset);
        pulse(rx_conf, reset | fifo_reset);
        apply(tx_conf);
        apply(rx_conf);
        gpio::configure<pins>();
    }

    /// Receive `rx` (up to 4095 bytes, word-aligned, a multiple of 4, in internal RAM) and send
    /// `tx` (in internal RAM) at the same time; either may be empty. The clocks run while the
    /// transmitter has data.
    static void start(std::span<const std::byte> tx, std::span<std::byte> rx) noexcept {
        using namespace i2s::detail;
        contract_assert(tx.size() <= Config.dma_max_bytes && rx.size() <= Config.dma_max_bytes && rx.size() <= 4095);
        contract_assert(rx.empty() || (gdma::reachable(rx.data(), rx.size()) && rx.size() % 4 == 0 &&
                                       reinterpret_cast<std::uintptr_t>(rx.data()) % 4 == 0));
        contract_assert(tx.empty() || gdma::reachable(tx.data(), tx.size()));
        reg(int_clr) = ~0u;
        if (!rx.empty()) {
            reg(rx_conf) = reg(rx_conf) & ~run;
            pulse(rx_conf, reset | fifo_reset);
            reg(rx_eof_num) = static_cast<std::uint32_t>(rx.size());
            RxDma::start_rx(dma_peripheral, chains_.rx.link(std::span<const std::byte>(rx.data(), rx.size())));
            apply(rx_conf);
            reg(rx_conf) = reg(rx_conf) | run;
        }
        if (!tx.empty()) {
            reg(tx_conf) = reg(tx_conf) & ~run;
            pulse(tx_conf, reset | fifo_reset);
            TxDma::start_tx(dma_peripheral, chains_.tx.link(tx));
            apply(tx_conf);
            reg(tx_conf) = reg(tx_conf) | run;
        }
    }

    /// The receive buffer is full (the GDMA's IN_SUC_EOF).
    [[nodiscard]] static bool rx_done() noexcept { return RxDma::rx_done(); }
    /// The transmit data has left the GDMA (the last frames may still be on the wire).
    [[nodiscard]] static bool tx_done() noexcept { return TxDma::tx_done(); }

    /// Both directions stop; the GDMA channels are released.
    static void stop() noexcept {
        using namespace i2s::detail;
        reg(tx_conf) = reg(tx_conf) & ~run;
        reg(rx_conf) = reg(rx_conf) & ~run;
        TxDma::release();
        RxDma::release();
    }
};

}  // namespace rtos::port::esp32s3
