// SPDX-License-Identifier: MIT
//
// ESP32-S3 1-Wire master on the RMT (concept rtos::devices::onewire::OneWireMaster): a transmit channel
// puts the reset pulse and the time slots on an open-drain pad, a receive channel records the same pad,
// so the lengths of the low pulses tell presence, the bits read, and whether the line followed. The bus
// has its external pull-up (DS18B20: 4.7 kOhm). Timing, limits and sources:
// rtos/devices/onewire_line.hpp (rto5s_config::onewire sets the pulses, in ticks of 1 us here).
//
//   using Bus = OneWireRmt<{.tx_channel = 0, .rx_channel = 4, .pin = {4}, .source_hz = clocks.apb_hz()}, Wait>;
//   Bus::init();                                        // RMT, channels, pad; then its interrupt:
//   intmatrix::map(Bus::source) = cpu_int;              // a level-1 CPU interrupt of the application
//   xt::enable_interrupt(cpu_int);
//   extern "C" void rtos_xtensa_irq_3() noexcept { Bus::on_interrupt(); }
//   rtos::devices::Ds18b20Bus<Bus, 4> sensors;
//
// The calling thread sleeps in Wait (onewire::TransferWait) until both channels are done: the transmitter
// has sent the last slot (after a reset also tRSTH), and the receiver has seen no edge for longer than the
// longest pulse. The interrupt of the RMT is shared by its channels: on_interrupt() handles only its own
// two, so other drivers with RMT interrupts can be called next to it.
//
// Strong pullup (write_byte_power, for parasite-powered devices): when the last slot is out, the interrupt
// makes the pad push-pull; the idle transmitter drives it high, until the next reset or transfer. The
// slot ends tREC after its low instead of filling the usual slot, so that the DS18B20's tSPON (10 us after
// the command) is left for the interrupt. It signals the kernel too, so it runs at a kernel-aware level:
// the application must not mask interrupts for longer than about 7 us.
//
// Registers: rmt.hpp, gpio.hpp (GPIO_PINn_PAD_DRIVER); ESP-IDF v6.0 soc/rmt_reg.h (RMT_INT_ENA),
// soc/interrupts.h (ETS_RMT_INTR_SOURCE).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "rtos/devices/onewire.hpp"
#include "rtos/devices/onewire_line.hpp"
#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/esp32s3/rmt.hpp"

namespace rtos::port::esp32s3 {

struct OneWireRmtConfig {
    std::uint8_t tx_channel = 0;  ///< 0..3
    std::uint8_t rx_channel = 4;  ///< 4..7
    gpio::Pin pin;
    std::uint32_t source_hz;      ///< the RMT's group clock: clocks.apb_hz()
};

/// The symbols of the 1-Wire line, one tick = 1 us.
namespace onewire_rmt {
inline constexpr std::uint32_t tick_hz = 1'000'000;

struct Ticks {
    std::uint32_t reset_low, reset_high, write1_low, sample, write0_low, slot;
};
[[nodiscard]] constexpr Ticks ticks(const devices::onewire::LineTiming& t) noexcept {
    return {t.reset_low / 1000, t.reset_high / 1000, t.write1_low / 1000, t.sample / 1000, t.write0_low / 1000, t.slot / 1000};
}

[[nodiscard]] constexpr rmt::Symbol reset_symbol(const Ticks& t) noexcept {
    return rmt::symbol(false, t.reset_low, true, t.reset_high);
}
/// Write 1 and read: the short low; write 0: the long one.
[[nodiscard]] constexpr rmt::Symbol slot_symbol(bool bit, const Ticks& t) noexcept {
    const std::uint32_t low = bit ? t.write1_low : t.write0_low;
    return rmt::symbol(false, low, true, t.slot - low);
}
/// The slot before the strong pullup: ends 2 us after its low, but not before the shortest slot (60 us
/// and the recovery).
[[nodiscard]] constexpr rmt::Symbol last_slot_symbol(bool bit, const Ticks& t) noexcept {
    const std::uint32_t low = bit ? t.write1_low : t.write0_low;
    return rmt::symbol(false, low, true, low + 2 < 62 ? 62 - low : 2);
}
/// No edge for this long ends a reception: longer than every pulse of the transfer.
[[nodiscard]] constexpr std::uint16_t idle_ticks(bool reset, const Ticks& t) noexcept {
    return static_cast<std::uint16_t>((reset ? t.reset_low : t.slot) + 20);
}

/// The received reset: our pulse, then a low of the devices. The line must go high after both (a level
/// that lasts until the reception ends has the duration 0).
[[nodiscard]] constexpr bool presence(std::span<const rmt::Symbol> received) noexcept {
    if (received.size() < 2) {
        return false;
    }
    for (const rmt::Symbol s : received) {
        if (rmt::level0(s) || rmt::duration0(s) == 0) {
            return false;
        }
    }
    return true;
}
/// The bits of received slots (bit 0 first): low for less than the sample time is a 1. nullopt: not `n`
/// slots.
[[nodiscard]] constexpr std::optional<std::uint8_t> bits(std::span<const rmt::Symbol> received, std::size_t n,
                                                         const Ticks& t) noexcept {
    if (received.size() != n) {
        return std::nullopt;
    }
    unsigned value = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t low = rmt::duration0(received[i]);
        if (rmt::level0(received[i]) || low == 0) {
            return std::nullopt;
        }
        value |= (low < t.sample ? 1u : 0u) << i;
    }
    return static_cast<std::uint8_t>(value);
}
}  // namespace onewire_rmt

template <OneWireRmtConfig Config, devices::onewire::TransferWait Wait>
class OneWireRmt {
    static constexpr onewire_rmt::Ticks t = onewire_rmt::ticks(devices::onewire::configured_pulse_timing);
    static_assert(onewire_rmt::idle_ticks(true, t) < rmt::max_duration);
    using Tx = rmt::Tx<rmt::TxConfig{.channel = Config.tx_channel, .pin = Config.pin, .source_hz = Config.source_hz,
                                     .resolution_hz = onewire_rmt::tick_hz, .idle_high = true}>;
    using Rx = rmt::Rx<rmt::RxConfig{.channel = Config.rx_channel, .pin = Config.pin, .source_hz = Config.source_hz,
                                     .resolution_hz = onewire_rmt::tick_hz, .idle_ticks = onewire_rmt::idle_ticks(false, t),
                                     .filter_cycles = Config.source_hz / onewire_rmt::tick_hz}>;  // 1 us: glitches

public:
    static constexpr unsigned source = source::rmt;  ///< the interrupt source to map to a CPU interrupt

    /// RMT, channels, pad. The caller maps `source` and enables the CPU interrupt.
    static void init() noexcept {
        rmt::enable();
        Tx::init_channel();
        Rx::init_channel();
        power_ = false;
        powered_ = false;
        constexpr auto in = static_cast<gpio::InSignal>(static_cast<unsigned>(gpio::InSignal::RMT_SIG_IN0) + Config.rx_channel - 4);
        constexpr auto out = static_cast<gpio::OutSignal>(static_cast<unsigned>(gpio::OutSignal::RMT_SIG_OUT0) + Config.tx_channel);
        constexpr std::array pins{gpio::peripheral_inout(Config.pin, in, out, /*open_drain=*/true)};
        gpio::configure<pins>();
        rmt::acknowledge(Tx::end_bit | Rx::end_bit);
        rmt::enable_interrupts(Tx::end_bit | Rx::end_bit);
    }

    /// Reset pulse; true: at least one device answered. Ends a strong pullup.
    [[nodiscard]] static bool reset() noexcept {
        const std::array symbols{onewire_rmt::reset_symbol(t)};
        std::array<rmt::Symbol, 4> received{};
        const auto n = transfer(symbols, true, false, received);
        return n && onewire_rmt::presence(std::span(received).first(*n));
    }
    /// False: the line did not follow (shorted, no pull-up) or the transfer did not finish.
    [[nodiscard]] static bool write_byte(std::uint8_t byte) noexcept { return slots(byte, 8, false) == byte; }
    /// write_byte, then the strong pullup until the next operation.
    [[nodiscard]] static bool write_byte_power(std::uint8_t byte) noexcept {
        return slots(byte, 8, true) == byte && powered_;
    }
    [[nodiscard]] static std::optional<std::uint8_t> read_byte() noexcept { return slots(0xFF, 8, false); }

    /// Two read slots, then the write slot of the direction: the devices' bit where they agree, `direction`
    /// where both answer.
    [[nodiscard]] static std::optional<devices::onewire::Triplet> triplet(bool direction) noexcept {
        const auto read = slots(0b11, 2, false);
        if (!read) {
            return std::nullopt;
        }
        const bool id = (*read & 1u) != 0, complement = (*read & 2u) != 0;
        const bool taken = (id || complement) ? id : direction;
        if (slots(taken ? 1 : 0, 1, false) != (taken ? 1 : 0)) {
            return std::nullopt;
        }
        return devices::onewire::Triplet{.id_bit = id, .complement_bit = complement, .direction = taken};
    }

    /// The strong pullup is on (write_byte_power).
    [[nodiscard]] static bool powered() noexcept { return powered_; }

    static void on_interrupt() noexcept {
        const std::uint32_t events = rmt::pending() & (Tx::end_bit | Rx::end_bit);
        if (events == 0) {
            return;
        }
        rmt::acknowledge(events);
        if ((events & Tx::end_bit) != 0 && power_) {
            power_ = false;
            open_drain(false);
            powered_ = true;
        }
        const std::uint32_t left = waiting_ & ~events;
        if (waiting_ != 0 && left == 0) {
            Wait::signal();
        }
        waiting_ = left;
    }

private:
    static std::optional<std::uint8_t> slots(std::uint8_t value, std::size_t n, bool power) noexcept {
        std::array<rmt::Symbol, 8> symbols{};
        for (std::size_t i = 0; i < n; ++i) {
            const bool bit = ((value >> i) & 1u) != 0;
            symbols[i] = power && i + 1 == n ? onewire_rmt::last_slot_symbol(bit, t) : onewire_rmt::slot_symbol(bit, t);
        }
        std::array<rmt::Symbol, 9> received{};
        const auto count = transfer(std::span(symbols).first(n), false, power, received);
        return count ? onewire_rmt::bits(std::span(received).first(*count), n, t) : std::nullopt;
    }

    /// How many symbols came back; nullopt: timeout.
    static std::optional<std::size_t> transfer(std::span<const rmt::Symbol> symbols, bool reset, bool power,
                                               std::span<rmt::Symbol> received) noexcept {
        Wait::reset();
        end_power();
        power_ = power;
        waiting_ = Tx::end_bit | Rx::end_bit;
        Rx::start(onewire_rmt::idle_ticks(reset, t));
        Tx::send(symbols);
        const std::uint32_t us = reset ? 2 * (t.reset_low + t.reset_high) : (symbols.size() + 2) * t.slot;
        if (Wait::wait(2 * us + 1000)) {
            return Rx::read(received);
        }
        waiting_ = 0;
        power_ = false;
        Tx::stop();
        (void)Rx::read(received);  // receiving off
        end_power();
        return std::nullopt;
    }

    static void end_power() noexcept {
        if (powered_) {
            open_drain(true);
            powered_ = false;
        }
    }
    static void open_drain(bool on) noexcept {
        auto& pin = gpio::detail::r(gpio::reg::pin(Config.pin.number));
        pin = on ? pin | gpio::field::pad_driver : pin & ~gpio::field::pad_driver;
    }

    static inline volatile std::uint32_t waiting_ = 0;  ///< the end events still to come
    static inline volatile bool power_ = false;         ///< the running transfer ends with the strong pullup
    static inline volatile bool powered_ = false;       ///< the strong pullup is on
};

}  // namespace rtos::port::esp32s3
