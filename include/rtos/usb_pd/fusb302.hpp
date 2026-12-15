// SPDX-License-Identifier: MIT
//
// onsemi FUSB302B USB Type-C/PD controller on I2C as the PHY of rtos::usb_pd::Sink (for chips
// without UCPD, e.g. the ESP32-S3). Datasheet: FUSB302B/D (onsemi).
//
//   using Bus = esp32s3::I2cMaster<...>;               // up to 1 MHz (Fm+)
//   rtos::usb_pd::Fusb302<Bus> phy;                    // address 0x22 (FUSB302BMPX/BUCX)
//   rtos::usb_pd::PollTimer timer;                     // the Sink's deadlines, checked by the thread
//   rtos::usb_pd::Sink<decltype(phy), decltype(timer)> sink{phy, timer};
//   phy.init();  sink.request_power(12'000);
//   thread (when INT_N is low, and at least every few ms):
//       phy.poll(sink);  if (timer.take(now_us)) sink.on_timer();  sink.poll(on_event);
//
// Unlike UCPD, the FUSB302B is behind I2C, which an interrupt handler cannot wait for: the
// PHY, the deadlines and the application calls all run in one thread (Guard = NoGuard).
// I2C is too slow for the Sink's own GoodCRC (tTransmit 195 µs), so the chip answers received
// messages itself (AUTO_CRC) and retries its transmissions (AUTO_RETRY):
// - a GoodCRC the Sink sends is not transmitted; the PHY reports it as sent;
// - I_TXSENT (our message was acknowledged) is reported as "sent" plus a GoodCRC with the
//   message's ID; I_RETRYFAIL as "not sent" (the Sink then retries itself);
// - GoodCRCs in the receive FIFO (acknowledgements of our messages) are dropped.
// Attach: VBUS valid (VBUSOK), then the CC line with the source's Rp (BC_LVL above 200 mV),
// measured on CC1 and CC2 in two polls; detach when VBUS goes away.
//
// The predecessor in espidf-components/usb-pd ("PD_UFP", Ryan Ma, MIT) had its own protocol
// and policy layer; here only the PHY remains, the protocol is rto5s's Sink.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

#include "rtos/devices/i2c_sensor.hpp"
#include "rtos/time.hpp"
#include "rtos/usb_pd/sink.hpp"

namespace rtos::usb_pd {

namespace fusb302 {

/// 7-bit addresses (table 15): FUSB302BUCX/BMPX/BVMPX 0x22, B01 0x23, B10 0x24, B11 0x25.
inline constexpr std::uint8_t address = 0x22;

namespace reg {
inline constexpr std::uint8_t device_id = 0x01;
inline constexpr std::uint8_t switches0 = 0x02;
inline constexpr std::uint8_t switches1 = 0x03;
inline constexpr std::uint8_t measure = 0x04;
inline constexpr std::uint8_t control0 = 0x06;
inline constexpr std::uint8_t control1 = 0x07;
inline constexpr std::uint8_t control2 = 0x08;
inline constexpr std::uint8_t control3 = 0x09;
inline constexpr std::uint8_t mask = 0x0A;
inline constexpr std::uint8_t power = 0x0B;
inline constexpr std::uint8_t reset = 0x0C;
inline constexpr std::uint8_t maska = 0x0E;
inline constexpr std::uint8_t maskb = 0x0F;
inline constexpr std::uint8_t status0a = 0x3C;  // .. 0x42: status0a, status1a, interrupta, interruptb, status0, status1, interrupt
inline constexpr std::uint8_t fifo = 0x43;
}  // namespace reg

// Switches0
inline constexpr std::uint8_t pdwn1 = 0x01, pdwn2 = 0x02, meas_cc1 = 0x04, meas_cc2 = 0x08;
// Switches1: POWERROLE 7 (0 sink), SPECREV 6:5 (01 = 2.0), DATAROLE 4 (0 UFP), AUTO_CRC 2, TXCC2 1, TXCC1 0
inline constexpr std::uint8_t specrev_2_0 = 0x20, auto_crc = 0x04, txcc1 = 0x01, txcc2 = 0x02;
// Control0: TX_FLUSH 6, INT_MASK 5, HOST_CUR 3:2 (01 default)
inline constexpr std::uint8_t tx_flush = 0x40, host_cur_default = 0x04;
// Control1: RX_FLUSH 2
inline constexpr std::uint8_t rx_flush = 0x04;
// Control3: SEND_HARD_RESET 6, N_RETRIES 2:1, AUTO_RETRY 0
inline constexpr std::uint8_t send_hard_reset = 0x40, auto_retry = 0x01;
// Power: PWR0 bandgap/wake, PWR1 receiver + references, PWR2 measure, PWR3 oscillator
inline constexpr std::uint8_t power_detect = 0x07, power_all = 0x0F;
// Reset
inline constexpr std::uint8_t sw_res = 0x01, pd_reset = 0x02;
// Interrupta
inline constexpr std::uint8_t i_hardrst = 0x01, i_txsent = 0x04, i_hardsent = 0x08, i_retryfail = 0x10;
// Status0
inline constexpr std::uint8_t bc_lvl = 0x03, vbusok = 0x80;
// Status1
inline constexpr std::uint8_t rx_empty = 0x20;
// Interrupt
inline constexpr std::uint8_t i_crc_chk = 0x10, i_vbusok = 0x80;

/// TX FIFO tokens (table 41).
namespace token {
inline constexpr std::uint8_t txon = 0xA1, sop1 = 0x12, sop2 = 0x13, packsym = 0x80, jam_crc = 0xFF, eop = 0x14,
                              txoff = 0xFE;
}
/// First byte of a received packet: bits 7:5 (table 42).
inline constexpr std::uint8_t rx_sop = 0xE0;

/// Retries the chip makes before I_RETRYFAIL (N_RETRIES; nRetryCount of PD 3.x).
inline constexpr std::uint8_t retries = 2;

/// The TX FIFO bytes of an SOP message: Sync-1 ×3, Sync-2, PACKSYM + payload, JAM_CRC, EOP,
/// TXOFF, TXON. Returns the length.
inline std::size_t tx_sequence(const Message& m, std::span<std::uint8_t, 41> out) noexcept {
    std::size_t n = 0;
    out[n++] = reg::fifo;
    for (const std::uint8_t t : {token::sop1, token::sop1, token::sop1, token::sop2}) {
        out[n++] = t;
    }
    const auto payload = m.payload();
    out[n++] = static_cast<std::uint8_t>(token::packsym | payload.size());
    for (const std::byte b : payload) {
        out[n++] = std::to_integer<std::uint8_t>(b);
    }
    for (const std::uint8_t t : {token::jam_crc, token::eop, token::txoff, token::txon}) {
        out[n++] = t;
    }
    return n;
}

}  // namespace fusb302

/// Deadlines of the Sink checked by the polling thread (DeadlineTimer): now() is the time
/// last passed to take().
class PollTimer {
public:
    [[nodiscard]] std::uint32_t now() const noexcept { return now_; }
    void arm(std::uint32_t at) noexcept {
        at_ = at;
        armed_ = true;
    }
    void disarm() noexcept { armed_ = false; }
    /// True (once) when the armed deadline has passed: then call Sink::on_timer().
    bool take(std::uint32_t now_us) noexcept {
        now_ = now_us;
        if (!armed_ || !rtos::reached(now_us, at_)) {
            return false;
        }
        armed_ = false;
        return true;
    }

private:
    std::uint32_t now_ = 0, at_ = 0;
    bool armed_ = false;
};

template <devices::I2cBus Bus, std::uint8_t Address = fusb302::address>
class Fusb302 {
    using Dev = devices::I2cDevice<Bus, Address>;

public:
    /// Software reset, ID check, detection set-up. False: no FUSB302 at the address.
    bool init() noexcept {
        if (!write(fusb302::reg::reset, fusb302::sw_res)) {
            return false;
        }
        const auto id = read<1>(fusb302::reg::device_id);
        if (!id || ((*id)[0] & 0x80u) == 0) {  // version ID 1xxx (A, B, C ...)
            return false;
        }
        cc_ = 0;
        measuring_ = Measure::idle;
        return write(fusb302::reg::power, fusb302::power_detect) &&
               write(fusb302::reg::switches0, fusb302::pdwn1 | fusb302::pdwn2) && write(fusb302::reg::switches1, 0) &&
               write(fusb302::reg::mask, static_cast<std::uint8_t>(~(fusb302::i_vbusok | fusb302::i_crc_chk))) &&
               write(fusb302::reg::maska, static_cast<std::uint8_t>(~(fusb302::i_hardrst | fusb302::i_txsent |
                                                                       fusb302::i_hardsent | fusb302::i_retryfail))) &&
               write(fusb302::reg::maskb, 0x01) &&
               write(fusb302::reg::control3, static_cast<std::uint8_t>((fusb302::retries << 1) | fusb302::auto_retry)) &&
               write(fusb302::reg::control0, fusb302::host_cur_default);  // INT_MASK = 0: INT_N active
    }

    /// Phy: send a message (copied into the TX FIFO). A GoodCRC is the chip's job (AUTO_CRC).
    bool transmit(const Message& m) noexcept {
        if (cc_ == 0) {
            return false;
        }
        if (m.type() == MessageType::GoodCrc) {
            good_crc_pending_ = true;  // reported "sent" by poll(), after the Sink's on_message returned
            return true;
        }
        std::array<std::uint8_t, 41> seq{};
        const std::size_t n = fusb302::tx_sequence(m, seq);
        if (!write(fusb302::reg::control0, fusb302::host_cur_default | fusb302::tx_flush) ||
            !Dev::write(std::as_bytes(std::span{seq}.first(n)))) {
            return false;
        }
        tx_id_ = m.message_id();
        tx_revision_ = m.spec_revision();
        return true;
    }

    bool transmit_hard_reset() noexcept {
        return cc_ != 0 &&
               write(fusb302::reg::control3, static_cast<std::uint8_t>(fusb302::send_hard_reset | (fusb302::retries << 1) |
                                                                       fusb302::auto_retry));
    }

    /// CC line of the attached source (1, 2), or 0.
    [[nodiscard]] std::uint8_t cc() const noexcept { return cc_; }

    /// Service the chip: attach/detach, received messages, transmit results. From the thread,
    /// when INT_N is low and at least every few milliseconds (the attach measurement takes two
    /// calls).
    void poll(PhyEvents& events) noexcept {
        const auto st = read<7>(fusb302::reg::status0a);
        if (!st) {
            return;
        }
        const std::uint8_t interrupta = (*st)[2], status0 = (*st)[4], status1 = (*st)[5];
        if (cc_ == 0) {
            detect(status0, events);
            return;
        }
        if ((status0 & fusb302::vbusok) == 0) {
            detach(events);
            return;
        }
        if ((interrupta & (fusb302::i_hardrst | fusb302::i_hardsent)) != 0) {
            (void)write(fusb302::reg::reset, fusb302::pd_reset);
            (void)write(fusb302::reg::control1, fusb302::rx_flush);
            good_crc_pending_ = false;
            events.on_hard_reset();
            return;
        }
        if ((interrupta & fusb302::i_txsent) != 0) {
            events.on_transmitted(true);
            Message ack{};
            ack.init(MessageType::GoodCrc, 0, tx_revision_);
            ack.set_message_id(tx_id_);
            ack.cc = cc_;
            ack.header = static_cast<std::uint16_t>(ack.header | 0x0100u);  // the source's power role: source
            events.on_message(ack);
            report_good_crc(events);
        } else if ((interrupta & fusb302::i_retryfail) != 0) {
            events.on_transmitted(false);
        }
        if ((status1 & fusb302::rx_empty) == 0) {
            receive(events);
        }
    }

private:
    enum class Measure : std::uint8_t { idle, cc1, cc2 };

    void detect(std::uint8_t status0, PhyEvents& events) noexcept {
        if ((status0 & fusb302::vbusok) == 0) {
            if (measuring_ != Measure::idle) {
                measuring_ = Measure::idle;
                (void)write(fusb302::reg::switches0, fusb302::pdwn1 | fusb302::pdwn2);
            }
            return;
        }
        switch (measuring_) {
            case Measure::idle:  // BC_LVL needs the measure block on the line: one poll to settle
                measuring_ = Measure::cc1;
                (void)write(fusb302::reg::switches0, fusb302::pdwn1 | fusb302::pdwn2 | fusb302::meas_cc1);
                return;
            case Measure::cc1:
                level_cc1_ = status0 & fusb302::bc_lvl;
                measuring_ = Measure::cc2;
                (void)write(fusb302::reg::switches0, fusb302::pdwn1 | fusb302::pdwn2 | fusb302::meas_cc2);
                return;
            case Measure::cc2:
                break;
        }
        const std::uint8_t level_cc2 = status0 & fusb302::bc_lvl;
        measuring_ = Measure::idle;
        if (level_cc1_ == level_cc2) {
            return;  // no Rp seen (or both: not a plain source), measure again
        }
        const std::uint8_t cc = level_cc1_ > level_cc2 ? 1 : 2;
        const bool ok =
            write(fusb302::reg::switches0, fusb302::pdwn1 | fusb302::pdwn2 | (cc == 1 ? fusb302::meas_cc1 : fusb302::meas_cc2)) &&
            write(fusb302::reg::switches1, fusb302::specrev_2_0 | fusb302::auto_crc | (cc == 1 ? fusb302::txcc1 : fusb302::txcc2)) &&
            write(fusb302::reg::power, fusb302::power_all) && write(fusb302::reg::control0, fusb302::host_cur_default | fusb302::tx_flush) &&
            write(fusb302::reg::control1, fusb302::rx_flush) && write(fusb302::reg::reset, fusb302::pd_reset);
        if (ok) {
            cc_ = cc;
            good_crc_pending_ = false;
            events.on_attach(cc);
        }
    }

    void detach(PhyEvents& events) noexcept {
        cc_ = 0;
        good_crc_pending_ = false;
        (void)write(fusb302::reg::switches1, 0);
        (void)write(fusb302::reg::switches0, fusb302::pdwn1 | fusb302::pdwn2);
        (void)write(fusb302::reg::power, fusb302::power_detect);
        events.on_attach(0);
    }

    /// Every packet in the RX FIFO: SOP token, header, objects, CRC (4 bytes, discarded).
    void receive(PhyEvents& events) noexcept {
        for (int packets = 0; packets < 8; ++packets) {
            const auto head = read<3>(fusb302::reg::fifo);
            if (!head) {
                return;
            }
            Message m{};
            m.cc = cc_;
            m.sop = ((*head)[0] & 0xE0u) == fusb302::rx_sop ? Sop::Sop : Sop::Invalid;
            m.header = static_cast<std::uint16_t>((*head)[1] | ((*head)[2] << 8));
            std::array<std::byte, 4 * Message::max_objects + 4> rest{};
            const std::size_t n = 4 * m.object_count() + 4;
            if (!Dev::write_read(std::array{std::byte{fusb302::reg::fifo}}, std::span{rest}.first(n))) {
                return;
            }
            std::memcpy(m.objects.data(), rest.data(), n - 4);
            if (m.sop == Sop::Sop && m.type() != MessageType::GoodCrc) {
                events.on_message(m);
                report_good_crc(events);
            }
            const auto st1 = read<1>(0x41);
            if (!st1 || ((*st1)[0] & fusb302::rx_empty) != 0) {
                return;
            }
        }
    }

    void report_good_crc(PhyEvents& events) noexcept {
        if (good_crc_pending_) {
            good_crc_pending_ = false;
            events.on_transmitted(true);
        }
    }

    bool write(std::uint8_t r, std::uint8_t v) noexcept { return Dev::command(r, v); }

    template <std::size_t N>
    std::optional<std::array<std::uint8_t, N>> read(std::uint8_t r) noexcept {
        std::array<std::byte, N> rx{};
        if (!Dev::write_read(std::array{std::byte{r}}, rx)) {
            return std::nullopt;
        }
        std::array<std::uint8_t, N> out{};
        for (std::size_t i = 0; i < N; ++i) {
            out[i] = std::to_integer<std::uint8_t>(rx[i]);
        }
        return out;
    }

    std::uint8_t cc_ = 0;
    Measure measuring_ = Measure::idle;
    std::uint8_t level_cc1_ = 0;
    unsigned tx_id_ = 0, tx_revision_ = 1;
    bool good_crc_pending_ = false;
};

}  // namespace rtos::usb_pd
