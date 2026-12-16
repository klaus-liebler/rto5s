// SPDX-License-Identifier: MIT
//
// ESP32-S3 SD/MMC host (Synopsys DesignWare): one slot through the GPIO matrix, 1-bit bus, the card
// clock, commands with their responses, polled.
//
//   using Sd = SdmmcHost<{.slot = 0, .clk = {14}, .cmd = {15}, .d0 = {2}, .clock_hz = 400'000}>;
//   Sd::init();
//   auto r = Sd::command(8, 0x1AA, sdmmc::Response::short_crc);   // SEND_IF_COND
//   if (r.status == sdmmc::Status::timeout) ...                     // no card (or an MMC)
//
// Clock: PLL_F160M / host_div (2..16, SDMMC.clock) / (2 * card_div) (CLKDIV, 0 = bypass), chosen
// as ESP-IDF does (sd_host_slot_get_clk_dividers: 400 kHz = 160 MHz / 10 / 40) and computed at
// compile time; the card clock runs without pause (no low-power gating), so that a card sees it
// between commands too. Card detect and write protect are held "present, writable" through the
// matrix; CMD and D0 are push-pull with pull-ups, the host's driver switched by the controller.
// Response timeout: 255 card clocks (ESP-IDF's value). Not here: data transfers (IDMAC), 4/8-bit
// bus, the card protocol (initialisation, block reads/writes), DDR/UHS, interrupts. The board has
// no card: the self-test checks the clock on the pad and a command without an answer.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/sdmmc_struct.h (SDMMC 0x60028000:
// CTRL 0x00, CLKDIV 0x08, CLKSRC 0x0C, CLKENA 0x10, TMOUT 0x14, CTYPE 0x18, INTMASK 0x24, CMDARG
// 0x28, CMD 0x2C, RESP0..3 0x30, RINTSTS 0x44, STATUS 0x48, CLOCK 0x800), system_reg.h
// (PERIP_CLK_EN1/RST_EN1 SDIO_HOST bit 7), gpio_sig_map.h (slot 0: SDHOST_CCLK_OUT_1 172, CCMD 178,
// CDATA_1n 180 + n, CARD_DETECT_N_1 194, CARD_WRITE_PRT_1 196; slot 1: 173, 179, 213 + n, 195,
// 197); sequences: hal/sdmmc_ll.h, esp_driver_sdmmc/src/sd_host_sdmmc.c.
#pragma once

#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/gpio.hpp"

namespace rtos::port::esp32s3::sdmmc {

inline constexpr std::uint32_t source_hz = 160'000'000;  // PLL_F160M (SDMMC_CLK_SRC_DEFAULT)

struct Dividers {
    std::uint32_t host_div;  ///< 2..16: SDMMC.clock
    std::uint32_t card_div;  ///< 0..255: CLKDIV (0 = bypass, else / 2n)
    [[nodiscard]] constexpr std::uint32_t hz() const noexcept {
        return source_hz / host_div / (card_div == 0 ? 1 : 2 * card_div);
    }
};

/// The dividers for a card clock, as sd_host_slot_get_clk_dividers picks them: 400 kHz and 20/40
/// MHz exactly, others the nearest that does not exceed `hz`. {0, 0}: below what the dividers reach.
[[nodiscard]] constexpr Dividers dividers(std::uint32_t hz) noexcept {
    if (hz >= 40'000'000) {
        return {4, 0};
    }
    if (hz == 20'000'000) {
        return {8, 0};
    }
    if (hz == 400'000) {
        return {10, 20};
    }
    if (hz == 0) {
        return {0, 0};
    }
    std::uint32_t host = source_hz / hz;
    if (host > 15) {
        const std::uint32_t card = (source_hz / 2 + 2 * hz - 1) / (2 * hz);
        return card <= 255 ? Dividers{2, card} : Dividers{0, 0};
    }
    if (source_hz % hz != 0) {
        ++host;
    }
    return {host < 2 ? 2 : host, 0};
}

/// SDMMC.clock for a host divider: PLL_F160M (CLK_SEL 23), DIV_FACTOR_N = L = div - 1, H = div / 2
/// - 1 (half duty), PHASE_DOUT 90 degrees (sdmmc_ll_init_phase_delay).
[[nodiscard]] constexpr std::uint32_t clock_reg(std::uint32_t host_div) noexcept {
    const std::uint32_t l = host_div - 1, h = host_div / 2 - 1;
    return 1u << 23 | l << 17 | l << 13 | h << 9 | 1u;
}

enum class Response : std::uint8_t { none, short_crc, short_no_crc, long_crc };
enum class Status : std::uint8_t { ok, timeout, crc_error, response_error, not_taken };

struct Result {
    Status status;
    std::array<std::uint32_t, 4> response;  ///< RESP0..3: a short response in [0], a long one [0] lowest
};

/// CMD for a command (sdmmc_hw_cmd_t): index, response flags, WAIT_PRVDATA_COMPLETE, SEND_INIT (80
/// clocks before it: the first command after power-up), card number, USE_HOLD_REG, START_CMD.
[[nodiscard]] constexpr std::uint32_t cmd_reg(std::uint32_t index, Response r, bool send_init, std::uint32_t slot) noexcept {
    const std::uint32_t resp = r == Response::none          ? 0u
                               : r == Response::short_no_crc ? 1u << 6
                               : r == Response::short_crc    ? (1u << 6 | 1u << 8)
                                                             : (1u << 6 | 1u << 7 | 1u << 8);
    return (index & 0x3F) | resp | 1u << 13 | (send_init ? 1u << 15 : 0u) | slot << 16 | 1u << 29 | 1u << 31;
}
/// CMD for a clock update (UPDATE_CLOCK_REGISTERS_ONLY: no command on the bus).
[[nodiscard]] constexpr std::uint32_t clock_update_cmd(std::uint32_t slot) noexcept {
    return 1u << 13 | slot << 16 | 1u << 21 | 1u << 29 | 1u << 31;
}

namespace detail {
inline constexpr std::uintptr_t base = 0x6002'8000;
inline constexpr std::uintptr_t ctrl = base + 0x00, clkdiv = base + 0x08, clksrc = base + 0x0C, clkena = base + 0x10,
                                tmout = base + 0x14, ctype = base + 0x18, intmask = base + 0x24, cmdarg = base + 0x28,
                                cmd = base + 0x2C, resp0 = base + 0x30, rintsts = base + 0x44, clock_cfg = base + 0x800;
inline constexpr std::uintptr_t perip_clk_en1 = 0x600C'001C, perip_rst_en1 = 0x600C'0024;
inline constexpr std::uint32_t gate = 1u << 7;
inline constexpr std::uint32_t ctrl_resets = 7u;            // CONTROLLER_RESET, FIFO_RESET, DMA_RESET
inline constexpr std::uint32_t int_re = 1u << 1, int_cmd_done = 1u << 2, int_rcrc = 1u << 6, int_rto = 1u << 8;
inline constexpr std::uint32_t start_cmd = 1u << 31;
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace detail

}  // namespace rtos::port::esp32s3::sdmmc

namespace rtos::port::esp32s3 {

struct SdmmcConfig {
    std::uint8_t slot = 0;         ///< 0 or 1 (both through the GPIO matrix on the S3)
    gpio::Pin clk, cmd, d0;
    std::uint32_t clock_hz = 400'000;  ///< the identification clock; at most 400 kHz before CMD3
    std::uint32_t poll_limit = 1'000'000;  ///< register polls before a command counts as not taken
};

template <SdmmcConfig Config>
class SdmmcHost {
    static_assert(Config.slot < 2, "SDMMC: slot 0 or 1");
    static_assert(gpio::usable(Config.clk) && gpio::usable(Config.cmd) && gpio::usable(Config.d0), "SDMMC: usable GPIOs");
    static constexpr sdmmc::Dividers div = sdmmc::dividers(Config.clock_hz);
    static_assert(div.host_div != 0, "SDMMC: clock_hz below 160 MHz / 2 / 510");
    static_assert(div.hz() <= Config.clock_hz || Config.clock_hz >= 40'000'000, "SDMMC: the clock may not exceed clock_hz");

    static constexpr unsigned s = Config.slot;
    static constexpr std::array pins{
        gpio::peripheral_output(Config.clk, static_cast<gpio::OutSignal>(172 + s)),
        gpio::peripheral_bidirectional(Config.cmd, static_cast<gpio::InSignal>(178 + s), static_cast<gpio::OutSignal>(178 + s)),
        gpio::peripheral_bidirectional(Config.d0, static_cast<gpio::InSignal>(s == 0 ? 180 : 213),
                                       static_cast<gpio::OutSignal>(s == 0 ? 180 : 213))};

    static bool send(std::uint32_t cmd, std::uint32_t arg) noexcept {
        using namespace sdmmc::detail;
        std::uint32_t n = 0;
        while ((at(sdmmc::detail::cmd) & start_cmd) != 0) {
            if (++n > Config.poll_limit) {
                return false;
            }
        }
        at(cmdarg) = arg;
        at(sdmmc::detail::cmd) = cmd;
        while ((at(sdmmc::detail::cmd) & start_cmd) != 0) {
            if (++n > Config.poll_limit) {
                return false;
            }
        }
        return true;
    }

public:
    static constexpr std::uint32_t clock_hz = div.hz();

    /// Clock gate out of reset, controller reset, host and card clock, timeouts, pins (card detect
    /// and write protect held), 1-bit bus. False if the controller did not take the clock update.
    static bool init() noexcept {
        using namespace sdmmc::detail;
        at(perip_clk_en1) = at(perip_clk_en1) | gate;
        at(perip_rst_en1) = at(perip_rst_en1) | gate;
        at(perip_rst_en1) = at(perip_rst_en1) & ~gate;
        at(clock_cfg) = sdmmc::clock_reg(2);
        at(ctrl) = ctrl_resets;
        for (std::uint32_t n = 0; (at(ctrl) & ctrl_resets) != 0; ++n) {
            if (n > Config.poll_limit) {
                return false;
            }
        }
        at(rintsts) = ~0u;
        at(intmask) = 0;                 // polled
        gpio::configure<pins>();
        gpio::constant_input(static_cast<gpio::InSignal>(194 + s), false);  // CARD_DETECT_N: present
        gpio::constant_input(static_cast<gpio::InSignal>(196 + s), false);  // WRITE_PRT: writable
        at(ctype) = at(ctype) & ~(0x1'0001u << s);                            // 1-bit

        at(clkena) = at(clkena) & ~(0x1'0001u << s);   // card clock off, then the dividers
        if (!send(sdmmc::clock_update_cmd(s), 0)) {
            return false;
        }
        at(clkdiv) = (at(clkdiv) & ~(0xFFu << (8 * s))) | div.card_div << (8 * s);
        at(clksrc) = (at(clksrc) & ~(3u << (2 * s))) | s << (2 * s);   // slot n: divider n
        at(clock_cfg) = sdmmc::clock_reg(div.host_div);
        if (!send(sdmmc::clock_update_cmd(s), 0)) {
            return false;
        }
        at(clkena) = at(clkena) | 1u << s;             // on, no low-power gating
        if (!send(sdmmc::clock_update_cmd(s), 0)) {
            return false;
        }
        const std::uint32_t data_cycles = clock_hz / 10;   // 100 ms
        at(tmout) = (data_cycles > 0xFF'FFFF ? 0xFF'FFFFu : data_cycles) << 8 | 0xFF;
        return true;
    }

    /// Send command `index` with `arg` and wait for its end: the response, or why there is none.
    /// `init_clocks`: 80 clocks before the command (the first one after power-up, CMD0).
    static sdmmc::Result command(std::uint8_t index, std::uint32_t arg, sdmmc::Response response,
                                 bool init_clocks = false) noexcept {
        using namespace sdmmc::detail;
        at(rintsts) = ~0u;
        if (!send(sdmmc::cmd_reg(index, response, init_clocks, s), arg)) {
            return {sdmmc::Status::not_taken, {}};
        }
        std::uint32_t st = 0;
        for (std::uint32_t n = 0; ((st = at(rintsts)) & (int_cmd_done | int_rto)) == 0; ++n) {
            if (n > Config.poll_limit) {
                return {sdmmc::Status::not_taken, {}};
            }
        }
        at(rintsts) = st;
        sdmmc::Result r{sdmmc::Status::ok, {at(resp0), at(resp0 + 4), at(resp0 + 8), at(resp0 + 12)}};
        if ((st & int_rto) != 0) {
            r.status = sdmmc::Status::timeout;
        } else if ((st & int_rcrc) != 0 && response != sdmmc::Response::short_no_crc) {
            r.status = sdmmc::Status::crc_error;
        } else if ((st & int_re) != 0) {
            r.status = sdmmc::Status::response_error;
        }
        return r;
    }
};

}  // namespace rtos::port::esp32s3
