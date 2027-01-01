// SPDX-License-Identifier: MIT
//
// ESP32-S3 TWAI: classic CAN (2.0B, up to 1 Mbit/s), an SJA1000 in PeliCAN mode. The same frame
// and status types and the same calls as the STM32 CAN drivers (rtos/devices/can.hpp
// CanController), so code above it does not care which controller it has:
//
//   using Can = Twai<{.apb_hz = clocks.apb_hz(), .bitrate = 500'000, .tx = {5}, .rx = {4}}>;
//   Can::init();                          // pins, bit timing, accept all, join the bus
//   Can::send({.id = 0x123, .extended = true, .length = 2, .data = {1, 2}});
//   CanFrame f;  while (Can::receive(f)) { ... }
//   CanStatus s = Can::status();          // error counters, error passive, bus off, last error
//
// The configuration is a template argument: the bit timing is computed at compile time from the
// APB clock (the TWAI's only clock on the S3) - the most time quanta per bit (25 .. 8) with which
// it divides exactly into the bit rate with an even prescaler 2..16384, the segments in the
// controller's ranges (TSEG1 1..16, TSEG2 1..8), the sample point nearest to sample_permille,
// SJW = min(TSEG2, 4) - and checked. The acceptance filter takes every frame (single filter,
// mask all ones); the receive FIFO holds 64 bytes (5 extended frames of 8 bytes); one transmit
// buffer.
//
// self_test: the controller does not need an acknowledge (MOD.STM) and every frame is sent with
// self reception (CMR.SRR): with tx and rx on the same pad, frames come back without a
// transceiver or another node (ESP-IDF's enable_self_test + loopback).
//
// Bus off: the SJA1000 enters reset mode; recover() (or auto_bus_off_recovery, checked in send()
// and status()) leaves it, and the controller rejoins after 128 x 11 recessive bits
// (twai_hal_start_bus_recovery).
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/twai_struct.h, reg_base.h
// (DR_REG_TWAI_BASE), interrupt_core0_reg.h (CAN_INT_MAP 0x094: source 37), system_reg.h
// (PERIP_CLK_EN0/RST_EN0 TWAI bit 19), gpio_sig_map.h (TWAI_TX/RX 116); sequences and ranges:
// esp_hal_twai/esp32s3/include/hal/twai_ll.h, esp_hal_twai/twai_hal_v1.c (init, start, stop).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/devices/can.hpp"
#include "rtos/port/esp32s3/gpio.hpp"

namespace rtos::port::esp32s3 {

using devices::CanFrame;
using devices::CanStatus;

struct TwaiConfig {
    std::uint32_t apb_hz;                   ///< clocks.apb_hz()
    std::uint32_t bitrate = 500'000;
    gpio::Pin tx;                           ///< to the transceiver's TXD
    gpio::Pin rx;                           ///< from its RXD (the same pad as tx: loopback for self_test)
    std::uint32_t sample_permille = 875;
    bool self_test = false;                 ///< MOD.STM + self reception: no acknowledge needed
    bool listen_only = false;               ///< MOD.LOM: never drives the bus
    bool auto_bus_off_recovery = true;
};

struct TwaiTiming {
    std::uint32_t prescaler = 0, tseg1 = 0, tseg2 = 0, sjw = 0;  // in time quanta (not register values)
    bool valid = false;
    [[nodiscard]] constexpr std::uint32_t quanta() const noexcept { return 1 + tseg1 + tseg2; }
    [[nodiscard]] constexpr std::uint32_t sample_permille() const noexcept { return 1000 * (1 + tseg1) / quanta(); }
};

/// Bit timing for the TWAI (twai_ll.h: BRP even 2..16384, TSEG1 1..16, TSEG2 1..8, SJW 1..4).
[[nodiscard]] constexpr TwaiTiming twai_bit_timing(std::uint32_t apb_hz, std::uint32_t bitrate,
                                                   std::uint32_t sample_permille) noexcept {
    if (bitrate == 0) {
        return {};
    }
    for (std::uint32_t n = 25; n >= 8; --n) {
        const std::uint64_t per_bit = static_cast<std::uint64_t>(bitrate) * n;
        if (apb_hz % per_bit != 0) {
            continue;
        }
        const auto prescaler = static_cast<std::uint32_t>(apb_hz / per_bit);
        if (prescaler < 2 || prescaler > 16384 || prescaler % 2 != 0) {
            continue;
        }
        const std::uint32_t sample = (n * sample_permille + 500) / 1000;
        const std::uint32_t tseg1 = sample - 1;
        const std::uint32_t tseg2 = n - sample;
        if (tseg1 < 1 || tseg1 > 16 || tseg2 < 1 || tseg2 > 8) {
            continue;
        }
        return {prescaler, tseg1, tseg2, tseg2 < 4 ? tseg2 : 4, true};
    }
    return {};
}

/// BTR0 and BTR1 of a bit timing (twai_ll_set_bus_timing: BRP field = prescaler / 2 - 1).
[[nodiscard]] constexpr std::uint32_t twai_btr0(const TwaiTiming& t) noexcept {
    return (t.sjw - 1) << 14 | (t.prescaler / 2 - 1);
}
[[nodiscard]] constexpr std::uint32_t twai_btr1(const TwaiTiming& t) noexcept {
    return (t.tseg2 - 1) << 4 | (t.tseg1 - 1);
}

/// The 13 bytes of the transmit buffer for a frame (twai_ll_format_frame_buffer): frame
/// information (FF, RTR, DLC), the identifier big-endian and left-aligned, the data.
[[nodiscard]] constexpr std::array<std::uint8_t, 13> twai_tx_buffer(const CanFrame& f) noexcept {
    std::array<std::uint8_t, 13> b{};
    const std::uint8_t length = f.length > 8 ? 8 : f.length;
    b[0] = static_cast<std::uint8_t>((f.extended ? 0x80u : 0u) | length);
    std::size_t at = 0;
    if (f.extended) {
        const std::uint32_t id = (f.id & 0x1FFF'FFFFu) << 3;
        b[1] = static_cast<std::uint8_t>(id >> 24);
        b[2] = static_cast<std::uint8_t>(id >> 16);
        b[3] = static_cast<std::uint8_t>(id >> 8);
        b[4] = static_cast<std::uint8_t>(id);
        at = 5;
    } else {
        const std::uint32_t id = (f.id & 0x7FFu) << 5;
        b[1] = static_cast<std::uint8_t>(id >> 8);
        b[2] = static_cast<std::uint8_t>(id);
        at = 3;
    }
    for (std::size_t i = 0; i < length; ++i) {
        b[at + i] = f.data[i];
    }
    return b;
}

/// A frame from the 13 bytes of the receive buffer (twai_ll_parse_frame_header/data); remote
/// frames come through with length 0.
[[nodiscard]] constexpr CanFrame twai_rx_frame(const std::array<std::uint8_t, 13>& b) noexcept {
    CanFrame f;
    f.extended = (b[0] & 0x80u) != 0;
    const bool remote = (b[0] & 0x40u) != 0;
    const std::uint8_t dlc = b[0] & 0x0Fu;
    f.length = remote ? 0 : (dlc > 8 ? 8 : dlc);
    std::size_t at = 0;
    if (f.extended) {
        f.id = (std::uint32_t{b[1]} << 24 | std::uint32_t{b[2]} << 16 | std::uint32_t{b[3]} << 8 | b[4]) >> 3;
        at = 5;
    } else {
        f.id = (std::uint32_t{b[1]} << 8 | b[2]) >> 5;
        at = 3;
    }
    for (std::size_t i = 0; i < f.length; ++i) {
        f.data[i] = b[at + i];
    }
    return f;
}

/// CanLastError of an error code capture (ECC: ERRC [7:6] bit/form/stuff/other, SEG [4:0]).
[[nodiscard]] constexpr std::uint8_t twai_last_error(std::uint32_t ecc) noexcept {
    using E = devices::CanLastError;
    const auto code = [](E e) { return static_cast<std::uint8_t>(e); };
    switch ((ecc >> 6) & 3u) {
        case 0: return code(E::Bit1);  // the SJA1000 does not tell bit 0 from bit 1
        case 1: return code(E::Form);
        case 2: return code(E::Stuff);
        default: break;
    }
    const std::uint32_t seg = ecc & 0x1Fu;
    if (seg == 25 || seg == 27) {  // ACK slot, ACK delimiter
        return code(E::Ack);
    }
    if (seg == 8 || seg == 24) {  // CRC sequence, CRC delimiter
        return code(E::Crc);
    }
    return code(E::Form);
}

namespace twai_detail {
inline constexpr std::uintptr_t base = 0x6002'B000;
inline constexpr std::uintptr_t mod = 0x00, cmr = 0x04, sr = 0x08, ir = 0x0C, ier = 0x10, btr0 = 0x18, btr1 = 0x1C,
                                alc = 0x2C, ecc = 0x30, ewl = 0x34, rxerr = 0x38, txerr = 0x3C, buffer = 0x40,
                                rmc = 0x74, cdr = 0x7C;
inline constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
inline constexpr std::uint32_t gate = 1u << 19;
// MOD
inline constexpr std::uint32_t mod_rm = 1u << 0, mod_lom = 1u << 1, mod_stm = 1u << 2, mod_afm = 1u << 3;
// CMR
inline constexpr std::uint32_t cmr_tr = 1u << 0, cmr_at = 1u << 1, cmr_rrb = 1u << 2, cmr_cdo = 1u << 3,
                               cmr_srr = 1u << 4;
// SR
inline constexpr std::uint32_t sr_rbs = 1u << 0, sr_dos = 1u << 1, sr_tbs = 1u << 2, sr_tcs = 1u << 3,
                               sr_es = 1u << 6, sr_bs = 1u << 7, sr_ms = 1u << 8;
// IR / IER
inline constexpr std::uint32_t int_ri = 1u << 0;
inline constexpr std::uint32_t ewl_default = 96;  // TWAI_HAL_INIT_EWL

inline volatile std::uint32_t& reg(std::uintptr_t offset) noexcept {
    return *reinterpret_cast<volatile std::uint32_t*>(base + offset);
}
}  // namespace twai_detail

template <TwaiConfig Config>
class Twai {
    static constexpr TwaiTiming timing = twai_bit_timing(Config.apb_hz, Config.bitrate, Config.sample_permille);
    static_assert(timing.valid, "no bit timing: APB does not divide into the bit rate (8..25 quanta, even prescaler)");
    static_assert(timing.sample_permille() + 50 >= Config.sample_permille &&
                      timing.sample_permille() <= Config.sample_permille + 50,
                  "sample point more than 5 % away from the requested one");
    static_assert(gpio::usable(Config.tx) && gpio::usable(Config.rx), "TWAI pins: GPIOs that exist and are not flash/PSRAM");
    static_assert(!Config.self_test || !Config.listen_only, "self test transmits, listen-only does not");

    static constexpr auto pins = [] {
        if constexpr (Config.tx == Config.rx) {
            return std::array{gpio::PinConfig{.pin = Config.tx, .mode = gpio::Mode::Output, .pull = gpio::Pull::Up,
                                              .has_out_signal = true, .out_signal = gpio::OutSignal::TWAI_TX,
                                              .has_in_signal = true, .in_signal = gpio::InSignal::TWAI_RX}};
        } else {
            return std::array{gpio::peripheral_output(Config.tx, gpio::OutSignal::TWAI_TX),
                              gpio::peripheral_input(Config.rx, gpio::InSignal::TWAI_RX, gpio::Pull::Up)};
        }
    }();

public:
    static constexpr unsigned source = 37;  ///< interrupt matrix source (CAN_INT_MAP)
    static constexpr TwaiTiming bit_timing = timing;
    // (not named btr0/btr1: inside the member functions those would hide the register offsets)
    static constexpr std::uint32_t btr0_value = twai_btr0(timing), btr1_value = twai_btr1(timing);

    /// Pins, clock, reset, bit timing, filter (accept all), counters 0; the controller joins the
    /// bus (after 11 recessive bits). False if it does not leave reset mode.
    static bool init() noexcept {
        using namespace twai_detail;
        gpio::configure<pins>();
        auto& clk = *reinterpret_cast<volatile std::uint32_t*>(perip_clk_en0);
        auto& rst = *reinterpret_cast<volatile std::uint32_t*>(perip_rst_en0);
        clk = clk | gate;
        rst = rst | gate;
        rst = rst & ~gate;
        // twai_hal_init + twai_hal_configure + twai_hal_start
        reg(mod) = mod_rm;
        if ((reg(mod) & mod_rm) == 0) {
            return false;
        }
        reg(mod) = mod_rm | mod_lom;  // freeze REC while configuring
        reg(btr0) = btr0_value;
        reg(btr1) = btr1_value;
        for (std::uintptr_t i = 0; i < 4; ++i) {
            reg(buffer + 4 * i) = 0;           // ACR0..3: code
            reg(buffer + 0x10 + 4 * i) = 0xFF;  // AMR0..3: every bit "don't care"
        }
        reg(ewl) = ewl_default;
        reg(txerr) = 0;
        reg(rxerr) = 0;
        reg(ier) = 0;
        (void)on_interrupt();  // reading IR clears the latched interrupts
        reg(mod) = mod_rm | mod_afm | (Config.self_test ? mod_stm : 0u) | (Config.listen_only ? mod_lom : 0u);
        reg(mod) = mod_afm | (Config.self_test ? mod_stm : 0u) | (Config.listen_only ? mod_lom : 0u);
        return (reg(mod) & mod_rm) == 0;
    }

    /// Queue a frame in the transmit buffer; false if it is still busy (or the controller is
    /// off the bus).
    static bool send(const CanFrame& f) noexcept {
        using namespace twai_detail;
        const std::uint32_t s = reg(sr);
        if ((s & sr_bs) != 0 || (reg(mod) & mod_rm) != 0) {
            if constexpr (Config.auto_bus_off_recovery) {
                recover();
            }
            return false;
        }
        if ((s & sr_tbs) == 0) {
            return false;
        }
        const auto b = twai_tx_buffer(f);
        for (std::size_t i = 0; i < b.size(); ++i) {
            reg(buffer + 4 * i) = b[i];
        }
        reg(cmr) = Config.self_test ? cmr_srr : cmr_tr;
        return true;
    }

    /// Take the oldest received frame; false if none waits. A frame that overran the FIFO still
    /// counts in RMC and comes to the head with SR.MS set: it is released and skipped
    /// (twai_hal_read_rx_fifo with TWAI_LL_SUPPORT_RX_STATUS; measured on the board: five
    /// 13-byte frames into the 64-byte FIFO gave five receive buffers, the last one missed).
    static bool receive(CanFrame& f) noexcept {
        using namespace twai_detail;
        std::uint32_t s = reg(sr);
        while ((s & (sr_rbs | sr_ms)) == (sr_rbs | sr_ms)) {
            reg(cmr) = cmr_rrb;
            s = reg(sr);
        }
        if ((s & sr_rbs) == 0) {
            return false;
        }
        std::array<std::uint8_t, 13> b{};
        for (std::size_t i = 0; i < b.size(); ++i) {
            b[i] = static_cast<std::uint8_t>(reg(buffer + 4 * i));
        }
        f = twai_rx_frame(b);
        reg(cmr) = cmr_rrb;  // release the FIFO slot
        return true;
    }

    /// Frames lost because the receive FIFO was full (since the last call).
    [[nodiscard]] static bool rx_overflowed() noexcept {
        using namespace twai_detail;
        const bool lost = (reg(sr) & sr_dos) != 0;
        if (lost) {
            reg(cmr) = cmr_cdo;
        }
        return lost;
    }

    /// Interrupt on a received frame (route `source` to a CPU interrupt). It stays asserted while a
    /// frame waits: reading IR does not clear RI, only releasing the frame does (SJA1000, 6.4.6),
    /// and clearing IER in the handler did not help on the chip (QEMU's model differs). So the
    /// handler itself calls receive() until it returns false; a handler that only wakes a thread
    /// is entered again at once and no thread ever runs.
    static void enable_rx_irq() noexcept { twai_detail::reg(twai_detail::ier) = twai_detail::int_ri; }
    /// From the interrupt handler: the latched interrupt flags (IR; reading clears all but RI).
    static std::uint32_t on_interrupt() noexcept { return twai_detail::reg(twai_detail::ir); }

    [[nodiscard]] static CanStatus status() noexcept {
        using namespace twai_detail;
        const std::uint32_t s = reg(sr);
        const auto tec = static_cast<std::uint8_t>(reg(txerr));
        const auto rec = static_cast<std::uint8_t>(reg(rxerr));
        const bool bus_off = (s & sr_bs) != 0;
        if (bus_off && Config.auto_bus_off_recovery) {
            recover();
        }
        // ECC holds the last error since reset; with both counters 0 there was none (or the
        // counters have recovered: none that matters).
        const std::uint8_t last = tec == 0 && rec == 0 && !bus_off ? 0 : twai_last_error(reg(ecc));
        return {tec, rec, tec >= 128 || rec >= 128, bus_off, last};
    }

    /// The transmit buffer is free and the last frame went out.
    [[nodiscard]] static bool tx_idle() noexcept {
        using namespace twai_detail;
        return (reg(sr) & (sr_tbs | sr_tcs)) == (sr_tbs | sr_tcs);
    }

    /// Leave bus-off: out of the reset mode the controller entered; it rejoins after 128 x 11
    /// recessive bits.
    static void recover() noexcept {
        using namespace twai_detail;
        if ((reg(mod) & mod_rm) != 0) {
            reg(mod) = reg(mod) & ~mod_rm;
        }
    }

    /// Off the bus (reset mode), as twai_hal_stop.
    static void stop() noexcept {
        using namespace twai_detail;
        reg(mod) = mod_rm | mod_afm | mod_lom;
        (void)on_interrupt();  // reading IR clears the latched interrupts
    }
};

}  // namespace rtos::port::esp32s3
