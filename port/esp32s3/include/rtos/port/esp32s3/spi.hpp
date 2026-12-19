// SPDX-License-Identifier: MIT
//
// ESP32-S3 SPI master on GPSPI2 (FSPI): the same calls as the STM32 SPI masters
// (stm32/spi.hpp), so device drivers take either.
//
//   using Bus = SpiMaster<{.apb_hz = clocks.apb_hz(), .max_bus_hz = 10'000'000,
//                          .sck = {12}, .mosi = {11}, .miso = {13}}>;
//   Bus::init();
//   Bus::transfer(tx, rx);                // full duplex, tx.size() == rx.size()
//   Bus::write(tx);  Bus::read(rx);       // half of it, the other side 0xFF / ignored
//
// The configuration is a template argument: the clock divider (SCK = APB / (pre * n), pre
// 1..16, n 2..64) is the fastest one whose SCK does not exceed max_bus_hz, the larger n among
// equal ones (finer duty cycle, as ESP-IDF's spi_ll_master_cal_clock prefers), computed and
// checked at compile time; init() writes constants. 8-bit frames, MSB or LSB first, modes 0..3.
// The pins go through the GPIO matrix (up to 40 MHz; with MISO, ESP-IDF's spi_get_freq_limit
// applies the matrix's input delay); mosi == miso gives one pad that the master drives and
// reads: a loopback without a wire. Software chip select, as on the STM32: the device driver
// drives its CS as a GPIO (the hardware CS lines are off).
//
// Without DMA a transfer runs in chunks of the 64-byte data buffer (W0..W15): each chunk is
// written, sent and read back while the CPU polls TRANS_DONE (between chunks SCK pauses: harmless
// for SPI devices that frame by CS). Timeout on SYSTIMER.
//
// With a GDMA channel (dma_channel) a transfer of dma_min_bytes to dma_max_bytes whose buffers lie in
// internal RAM goes in one piece from and to memory (gdma.hpp). The GDMA writes whole words: up to 3
// received bytes before the first word boundary and after the last one go through the buffer.
// read() fills `rx` with the fill byte and sends it from there: a byte has gone out before the one that
// replaces it has come in.
//
// How the CPU waits for a DMA transfer is the second template argument:
//   * SpiPolled (default): it polls TRANS_DONE
//   * a devices::SpiWait policy: the calling thread sleeps until the TRANS_DONE interrupt. Route
//     `source` to a CPU interrupt at a kernel-aware level and call on_irq() there.
//       using Bus = SpiMaster<{..., .dma_channel = 0, .dma_min_bytes = rtos::config::spi::dma_min_bytes}, Wait>;
//       intmatrix::map(Bus::source) = cpu_int;  xt::enable_interrupt(cpu_int);
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/spi_reg.h, reg_base.h
// (DR_REG_SPI2_BASE), system_reg.h (PERIP_CLK_EN0/RST_EN0 SPI2 bit 6), gpio_sig_map.h
// (FSPICLK 101, FSPIQ 102, FSPID 103); sequences: esp_hal_gpspi/esp32s3/include/hal/spi_ll.h
// (master_init, set_mode, cal_clock, write/read_buffer, apply_config, user_start, usr_is_done).
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#include "rtos/devices/spi.hpp"
#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/gdma.hpp"
#include "rtos/port/esp32s3/registers.hpp"

namespace rtos::port::esp32s3 {

struct SpiConfig {
    std::uint32_t apb_hz;           ///< clocks.apb_hz(): the master clock (MST_CLK_SEL = PLL/APB)
    std::uint32_t max_bus_hz;       ///< SCK must not exceed this
    gpio::Pin sck, mosi, miso;
    std::uint8_t mode = 0;          ///< SPI mode 0..3 (CPOL = bit 1, CPHA = bit 0)
    bool lsb_first = false;
    std::int8_t dma_channel = -1;   ///< GDMA channel 0..4 for long transfers; -1: none
    std::uint32_t dma_min_bytes = 64;    ///< shorter ones go through the buffer (rtos::config::spi)
    std::uint32_t dma_max_bytes = 4092;  ///< the longest DMA transfer (descriptors in RAM: 12 B per 4092)
};

/// Default: the CPU polls until a DMA transfer has ended.
struct SpiPolled {};

struct SpiClock {
    std::uint32_t pre = 0, n = 0;   // divider values (not register values)
    [[nodiscard]] constexpr std::uint32_t hz(std::uint32_t apb_hz) const noexcept { return pre * n == 0 ? 0 : apb_hz / (pre * n); }
};

/// The fastest divider with apb / (pre * n) <= max_hz; the larger n among equal frequencies. {0, 0}
/// if even the slowest (apb / 1024) is too fast.
[[nodiscard]] constexpr SpiClock spi_clock(std::uint32_t apb_hz, std::uint32_t max_hz) noexcept {
    SpiClock best{};
    std::uint32_t best_hz = 0;
    for (std::uint32_t n = 2; n <= 64; ++n) {
        for (std::uint32_t pre = 1; pre <= 16; ++pre) {
            const std::uint32_t f = apb_hz / (pre * n);
            if (f <= max_hz) {
                if (f >= best_hz) {
                    best_hz = f;
                    best = {pre, n};
                }
                break;  // a larger pre only gets slower
            }
        }
    }
    return best;
}

/// SPI_CLOCK: CLKCNT_L = n - 1 [5:0], CLKCNT_H = round(n / 2) - 1 [11:6] (50 % duty), CLKCNT_N =
/// n - 1 [17:12], CLKDIV_PRE = pre - 1 [21:18], CLK_EQU_SYSCLK 0.
[[nodiscard]] constexpr std::uint32_t spi_clock_reg(const SpiClock& c) noexcept {
    const std::uint32_t h = (128 * c.n + 127) / 256;  // spi_ll_master_cal_clock, duty 128/256
    return (c.n - 1) | (h - 1) << 6 | (c.n - 1) << 12 | (c.pre - 1) << 18;
}

/// The words of a receive buffer of `n` >= 8 bytes at `address` that the GDMA writes, and the bytes before them.
struct SpiDmaSplit {
    std::size_t head, body;
};
[[nodiscard]] constexpr SpiDmaSplit spi_dma_split(std::uintptr_t address, std::size_t n) noexcept {
    const std::size_t head = (4 - address % 4) % 4;
    return {head, (n - head) / 4 * 4};
}

namespace spi_detail {
inline constexpr std::uintptr_t base = 0x6002'4000;
inline constexpr std::uintptr_t cmd = 0x00, ctrl = 0x08, user = 0x10, user1 = 0x14, user2 = 0x18,
                                clock_reg = 0x0C, ms_dlen = 0x1C, misc = 0x20, dma_conf = 0x30, dma_int_ena = 0x34,
                                dma_int_clr = 0x38, dma_int_raw = 0x3C, w0 = 0x98, slave = 0xE0, clk_gate = 0xE8;
// DMA_CONF: FIFO resets (spi_ll_dma_tx/rx_fifo_reset), the DMA enables
inline constexpr std::uint32_t dma_afifo_rst = 1u << 31, rx_afifo_rst = 1u << 29, dma_tx_ena = 1u << 28,
                               dma_rx_ena = 1u << 27;
inline constexpr std::uint32_t outfifo_empty_err = 1u << 1, infifo_full_err = 1u << 0;
inline constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
inline constexpr std::uint32_t gate = 1u << 6;
inline constexpr std::uint32_t cmd_usr = 1u << 24, cmd_update = 1u << 23;
inline constexpr std::uint32_t ctrl_d_pol = 1u << 19, ctrl_q_pol = 1u << 18, ctrl_wr_lsb = 1u << 25,
                               ctrl_rd_lsb = 1u << 23;
inline constexpr std::uint32_t user_doutdin = 1u << 0, user_ck_out_edge = 1u << 9, user_usr_miso = 1u << 28,
                               user_usr_mosi = 1u << 27;
inline constexpr std::uint32_t misc_cs_all_dis = 0x3F, misc_ck_idle_edge = 1u << 29;
inline constexpr std::uint32_t trans_done = 1u << 12;
inline constexpr std::uint32_t clk_en = 1u << 0, mst_clk_active = 1u << 1, mst_clk_sel = 1u << 2;
inline constexpr std::size_t buffer_bytes = 64;

inline volatile std::uint32_t& reg(std::uintptr_t offset) noexcept {
    return *reinterpret_cast<volatile std::uint32_t*>(base + offset);
}
}  // namespace spi_detail

template <SpiConfig Config, class Wait = SpiPolled>
class SpiMaster {
    static constexpr SpiClock clk = spi_clock(Config.apb_hz, Config.max_bus_hz);
    static_assert(clk.n != 0, "SPI: max_bus_hz below APB / 1024");
    static_assert(clk.hz(Config.apb_hz) <= 40'000'000, "SPI: through the GPIO matrix at most 40 MHz");
    static_assert(Config.mode < 4, "SPI mode 0..3");
    static_assert(gpio::usable(Config.sck) && gpio::usable(Config.mosi) && gpio::usable(Config.miso),
                  "SPI pins: GPIOs that exist and are not flash/PSRAM");
    static_assert(Config.dma_channel < 5, "GDMA channels 0..4");
    static constexpr bool use_dma = Config.dma_channel >= 0;
    static constexpr bool interrupt_driven = !std::is_same_v<Wait, SpiPolled>;
    static_assert(!use_dma || (Config.dma_min_bytes >= 8 && Config.dma_max_bytes >= Config.dma_min_bytes &&
                               Config.dma_max_bytes * 8 <= 0x4'0000),
                  "SPI DMA: from 8 bytes (a whole word at any alignment), MS_DLEN holds at most 32 KB");
    static_assert(!interrupt_driven || (use_dma && devices::SpiWait<Wait>),
                  "Wait: SpiPolled, or an SpiWait policy together with a dma_channel");
    using Dma = gdma::Channel<use_dma ? static_cast<unsigned>(Config.dma_channel) : 0u>;
    struct DmaChains {
        gdma::Chain<Config.dma_max_bytes> tx, rx;
    };
    static inline DmaChains chains_{};  // .bss: internal RAM, where the GDMA reads descriptors

    static constexpr auto pins = [] {
        if constexpr (Config.mosi == Config.miso) {
            return std::array{gpio::peripheral_output(Config.sck, gpio::OutSignal::FSPICLK),
                              gpio::PinConfig{.pin = Config.mosi, .mode = gpio::Mode::Output, .has_out_signal = true,
                                              .out_signal = gpio::OutSignal::FSPID, .has_in_signal = true,
                                              .in_signal = gpio::InSignal::FSPIQ}};
        } else {
            return std::array{gpio::peripheral_output(Config.sck, gpio::OutSignal::FSPICLK),
                              gpio::peripheral_output(Config.mosi, gpio::OutSignal::FSPID),
                              gpio::peripheral_input(Config.miso, gpio::InSignal::FSPIQ, gpio::Pull::Up)};
        }
    }();

    // spi_ll_master_set_mode: CPOL -> CK_IDLE_EDGE, CPHA xor CPOL -> CK_OUT_EDGE
    static constexpr bool cpol = (Config.mode & 2) != 0, cpha = (Config.mode & 1) != 0;

public:
    static constexpr std::uint32_t bus_hz = clk.hz(Config.apb_hz);
    static constexpr std::uint32_t clock_value = spi_clock_reg(clk);
    static constexpr std::uint32_t user_value = spi_detail::user_doutdin | spi_detail::user_usr_mosi |
                                                spi_detail::user_usr_miso |
                                                (cpol != cpha ? spi_detail::user_ck_out_edge : 0u);
    static constexpr std::uint32_t ctrl_value = spi_detail::ctrl_d_pol | spi_detail::ctrl_q_pol |
                                                (Config.lsb_first ? spi_detail::ctrl_wr_lsb | spi_detail::ctrl_rd_lsb : 0u);
    static constexpr std::uint32_t misc_value = spi_detail::misc_cs_all_dis | (cpol ? spi_detail::misc_ck_idle_edge : 0u);
    static constexpr unsigned source = esp32s3::source::spi2;  ///< interrupt matrix source

    /// Pins, clock gate and reset, the master configuration (spi_ll_master_init + set_mode + clock).
    static void init() noexcept {
        using namespace spi_detail;
        auto& clk_en0 = *reinterpret_cast<volatile std::uint32_t*>(perip_clk_en0);
        clk_en0 = clk_en0 | gate;
        reset();
        gpio::configure<pins>();
        if constexpr (use_dma) {
            gdma::enable();
        }
    }

    /// Full duplex: rx[i] is what came in while tx[i] went out; tx.size() == rx.size().
    static bool transfer(std::span<const std::byte> tx, std::span<std::byte> rx,
                         std::uint32_t timeout_us = 10'000) noexcept {
        contract_assert(tx.size() == rx.size());
        return run(tx.size(), tx.data(), rx.data(), timeout_us);
    }
    /// Sends tx, ignores what comes in.
    static bool write(std::span<const std::byte> tx, std::uint32_t timeout_us = 10'000) noexcept {
        return run(tx.size(), tx.data(), nullptr, timeout_us);
    }
    /// Receives rx.size() bytes while sending `fill`.
    static bool read(std::span<std::byte> rx, std::byte fill = std::byte{0xFF}, std::uint32_t timeout_us = 10'000) noexcept {
        std::array<std::byte, 1> f{fill};
        return run(rx.size(), f.data(), rx.data(), timeout_us, true);
    }

    /// The SPI's interrupt (`source`): the DMA transfer has ended, its interrupt goes off.
    static void on_irq() noexcept
        requires interrupt_driven
    {
        using namespace spi_detail;
        if ((reg(dma_int_ena) & reg(dma_int_raw) & trans_done) != 0) {
            reg(dma_int_ena) = 0;
            Wait::signal();
        }
    }

private:
    static constexpr std::uint32_t ticks_per_us = systimer::hz / 1'000'000;

    /// Peripheral reset and the configuration: also what stops a transfer that timed out.
    static void reset() noexcept {
        using namespace spi_detail;
        auto& rst_en0 = *reinterpret_cast<volatile std::uint32_t*>(perip_rst_en0);
        rst_en0 = rst_en0 | gate;
        rst_en0 = rst_en0 & ~gate;
        reg(clk_gate) = clk_en | mst_clk_active | mst_clk_sel;
        reg(user1) = 0;            // CS setup/hold times 0 (the CS lines are off)
        reg(slave) = 0;            // master
        reg(dma_conf) = 0;
        reg(dma_int_ena) = 0;
        reg(ctrl) = ctrl_value;
        reg(clock_reg) = clock_value;
        reg(user) = user_value;
        reg(user2) = 0;
        reg(misc) = misc_value;
        apply();
    }

    static void apply() noexcept {
        using namespace spi_detail;
        reg(cmd) = cmd_update;  // spi_ll_apply_config: the registers go to the SPI clock domain
        while ((reg(cmd) & cmd_update) != 0) {
        }
    }

    /// One DMA transfer (spi_master.c s_spi_prepare_data + spi_hal_hw_prepare_rx/tx + user_start).
    static bool run_dma(std::size_t n, const std::byte* tx, std::byte* rx, std::uint32_t timeout_us,
                        std::uint32_t t0) noexcept {
        using namespace spi_detail;
        if constexpr (interrupt_driven) {
            Wait::reset();
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);  // the buffers are written before the registers
        reg(dma_conf) = dma_afifo_rst | rx_afifo_rst;
        reg(dma_int_clr) = outfifo_empty_err | infifo_full_err | trans_done;
        if (rx != nullptr) {
            Dma::start_rx(gdma::Peripheral::spi2, chains_.rx.link(std::span<const std::byte>(rx, n)));
        }
        Dma::start_tx(gdma::Peripheral::spi2, chains_.tx.link(std::span(tx, n)));
        reg(dma_conf) = dma_tx_ena | (rx != nullptr ? dma_rx_ena : 0u);
        reg(user) = rx != nullptr ? user_value : user_value & ~user_usr_miso;
        reg(ms_dlen) = static_cast<std::uint32_t>(n * 8 - 1);
        apply();
        if constexpr (interrupt_driven) {
            reg(dma_int_ena) = trans_done;
        }
        reg(cmd) = cmd_usr;
        bool ok = true;
        if constexpr (interrupt_driven) {
            ok = Wait::wait(timeout_us);
            reg(dma_int_ena) = 0;
        } else {
            const std::uint32_t limit = timeout_us * ticks_per_us;
            while ((reg(dma_int_raw) & trans_done) == 0) {
                if (systimer::now32() - t0 > limit) {
                    ok = false;
                    break;
                }
            }
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);  // read what the GDMA wrote
        Dma::release();
        if (ok) {
            reg(dma_conf) = 0;
            reg(user) = user_value;
        } else {
            reset();
        }
        return ok;
    }

    static bool run(std::size_t n, const std::byte* tx, std::byte* rx, std::uint32_t timeout_us,
                    bool repeat_tx = false) noexcept {
        const std::uint32_t t0 = systimer::now32();
        if constexpr (use_dma) {
            if (n >= Config.dma_min_bytes && n <= Config.dma_max_bytes && (repeat_tx || gdma::reachable(tx, n)) &&
                (rx == nullptr || gdma::reachable(rx, n))) {
                const SpiDmaSplit s = rx == nullptr ? SpiDmaSplit{0, n} : spi_dma_split(reinterpret_cast<std::uintptr_t>(rx), n);
                const std::size_t end = s.head + s.body;
                const auto tx_at = [&](std::size_t i) { return repeat_tx ? tx : tx + i; };
                const auto rx_at = [&](std::size_t i) { return rx == nullptr ? nullptr : rx + i; };
                const std::byte* out = tx_at(s.head);
                if (repeat_tx) {
                    std::fill_n(rx + s.head, s.body, tx[0]);
                    out = rx + s.head;
                }
                return run_buffer(s.head, tx, rx, timeout_us, t0, repeat_tx) &&
                       run_dma(s.body, out, rx_at(s.head), timeout_us, t0) &&
                       run_buffer(n - end, tx_at(end), rx_at(end), timeout_us, t0, repeat_tx);
            }
        }
        return run_buffer(n, tx, rx, timeout_us, t0, repeat_tx);
    }

    /// In chunks of the data buffer, polled.
    static bool run_buffer(std::size_t n, const std::byte* tx, std::byte* rx, std::uint32_t timeout_us, std::uint32_t t0,
                           bool repeat_tx) noexcept {
        using namespace spi_detail;
        const std::uint32_t limit = timeout_us * ticks_per_us;
        for (std::size_t done = 0; done < n;) {
            const std::size_t chunk = n - done < buffer_bytes ? n - done : buffer_bytes;
            for (std::size_t i = 0; i < chunk; i += 4) {
                std::uint32_t word = 0;
                for (std::size_t b = 0; b < 4 && i + b < chunk; ++b) {
                    const std::byte v = repeat_tx ? tx[0] : tx[done + i + b];
                    word |= static_cast<std::uint32_t>(v) << (8 * b);
                }
                reg(w0 + i) = word;
            }
            reg(ms_dlen) = static_cast<std::uint32_t>(chunk * 8 - 1);
            apply();
            reg(dma_int_clr) = trans_done;
            reg(cmd) = cmd_usr;
            while ((reg(dma_int_raw) & trans_done) == 0) {
                if (systimer::now32() - t0 > limit) {
                    reset();
                    return false;
                }
            }
            if (rx != nullptr) {
                for (std::size_t i = 0; i < chunk; i += 4) {
                    const std::uint32_t word = reg(w0 + i);
                    for (std::size_t b = 0; b < 4 && i + b < chunk; ++b) {
                        rx[done + i + b] = static_cast<std::byte>(word >> (8 * b));
                    }
                }
            }
            done += chunk;
        }
        return true;
    }
};

}  // namespace rtos::port::esp32s3
