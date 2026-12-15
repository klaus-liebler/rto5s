// SPDX-License-Identifier: MIT
//
// Maxim DS2482-100: single-channel 1-Wire master on I2C (datasheet 19-4930 Rev 10).
// Satisfies onewire::OneWireMaster.
//
//   using Ow = rtos::devices::Ds2482<I2c1, {.address = 0x18}>;
//   Ow::init();                                       // device reset + configuration
//   rtos::devices::onewire::Search<Ow> search;  while (auto rom = search.next()) { ... }
//
// Every 1-Wire command returns at once on I2C; the chip clocks the slots itself and reports
// 1WB (busy) in the status register, which the driver polls until it clears: a reset takes
// tRSTL + tRSTH (max ~1.3 ms), a byte 8 × tSLOT (max 583 µs), a triplet 3 × tSLOT.
//
// Taken over from espidf-components/ds2482 (Klaus, MIT; itself after Maxim's application note
// sample code), command set checked against the datasheet. The DS2482-800 (8 channels, Channel
// Select 0xC3) is not covered.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "rtos/devices/i2c_sensor.hpp"
#include "rtos/devices/onewire.hpp"

namespace rtos::devices {

namespace ds2482 {

/// 7-bit address 0011 0 AD1 AD0 (datasheet figure 8).
inline constexpr std::uint8_t address_base = 0x18;

namespace cmd {
inline constexpr std::uint8_t device_reset = 0xF0;
inline constexpr std::uint8_t set_read_pointer = 0xE1;
inline constexpr std::uint8_t write_config = 0xD2;
inline constexpr std::uint8_t ow_reset = 0xB4;
inline constexpr std::uint8_t ow_single_bit = 0x87;
inline constexpr std::uint8_t ow_write_byte = 0xA5;
inline constexpr std::uint8_t ow_read_byte = 0x96;
inline constexpr std::uint8_t ow_triplet = 0x78;
}  // namespace cmd

/// Read pointer codes (table 1).
namespace pointer {
inline constexpr std::uint8_t status = 0xF0;
inline constexpr std::uint8_t read_data = 0xE1;
inline constexpr std::uint8_t config = 0xC3;
}  // namespace pointer

/// Status register.
namespace status {
inline constexpr std::uint8_t busy = 0x01;      // 1WB
inline constexpr std::uint8_t presence = 0x02;  // PPD
inline constexpr std::uint8_t shorted = 0x04;   // SD
inline constexpr std::uint8_t logic_level = 0x08;
inline constexpr std::uint8_t reset = 0x10;     // RST
inline constexpr std::uint8_t single_bit = 0x20;
inline constexpr std::uint8_t triplet_second = 0x40;
inline constexpr std::uint8_t direction = 0x80;
}  // namespace status

/// Configuration register, lower nibble (the upper nibble is written as its complement).
namespace config_bit {
inline constexpr std::uint8_t active_pullup = 0x01;  // APU
inline constexpr std::uint8_t strong_pullup = 0x04;  // SPU
inline constexpr std::uint8_t overdrive = 0x08;      // 1WS
}  // namespace config_bit

struct Config {
    std::uint8_t address = address_base;
    bool active_pullup = true;  ///< APU: recommended for more than a few devices on the line
    /// Status reads while waiting for 1WB to clear. A status read at 400 kHz takes ~25 µs on
    /// the bus, so 200 cover a reset (1.3 ms) with margin also at 100 kHz.
    unsigned busy_polls = 200;
};

[[nodiscard]] constexpr std::uint8_t config_byte(std::uint8_t lower) noexcept {
    return static_cast<std::uint8_t>(((~lower & 0x0Fu) << 4) | (lower & 0x0Fu));
}
static_assert(config_byte(config_bit::active_pullup) == 0xE1);

}  // namespace ds2482

template <I2cBus Bus, ds2482::Config C = {}>
class Ds2482 {
    static_assert((C.address & ~0x03u) == ds2482::address_base, "DS2482-100 address is 0x18..0x1B");
    using Dev = I2cDevice<Bus, C.address>;
    static constexpr std::uint8_t base_config = C.active_pullup ? ds2482::config_bit::active_pullup : 0;

public:
    /// Device reset, then the configuration (which clears RST). False: no DS2482.
    static bool init() noexcept {
        if (!Dev::command(ds2482::cmd::device_reset)) {
            return false;
        }
        std::array<std::byte, 1> st{};
        if (!Dev::read(st) || (std::to_integer<std::uint8_t>(st[0]) & ds2482::status::reset) == 0) {
            return false;
        }
        return write_config(base_config);
    }

    /// Reset pulse; true if a device answered with a presence pulse (and the line is not shorted).
    static bool reset() noexcept {
        if (!Dev::command(ds2482::cmd::ow_reset)) {
            return false;
        }
        const auto st = wait_idle();
        last_status_ = st.value_or(0);
        return st && (*st & ds2482::status::presence) != 0 && (*st & ds2482::status::shorted) == 0;
    }

    static bool write_byte(std::uint8_t b) noexcept {
        return Dev::command(ds2482::cmd::ow_write_byte, b) && wait_idle().has_value();
    }

    /// The byte, then the strong pullup until the next 1-Wire command (SPU: datasheet "Strong
    /// Pullup"; the chip clears SPU itself when the pullup ends).
    static bool write_byte_power(std::uint8_t b) noexcept {
        return write_config(base_config | ds2482::config_bit::strong_pullup) && write_byte(b);
    }

    static std::optional<std::uint8_t> read_byte() noexcept {
        if (!Dev::command(ds2482::cmd::ow_read_byte) || !wait_idle()) {
            return std::nullopt;
        }
        static constexpr std::array tx{std::byte{ds2482::cmd::set_read_pointer}, std::byte{ds2482::pointer::read_data}};
        std::array<std::byte, 1> v{};
        if (!Dev::write_read(tx, v)) {
            return std::nullopt;
        }
        return std::to_integer<std::uint8_t>(v[0]);
    }

    /// One time slot: writes `bit` (a 1 is also a read slot) and returns the line's level.
    static std::optional<bool> touch_bit(bool bit) noexcept {
        if (!Dev::command(ds2482::cmd::ow_single_bit, bit ? 0x80 : 0x00)) {
            return std::nullopt;
        }
        const auto st = wait_idle();
        if (!st) {
            return std::nullopt;
        }
        return (*st & ds2482::status::single_bit) != 0;
    }

    /// Search triplet: two read slots, then the write slot of the direction (`direction` decides
    /// only when both read bits are 0, table 3).
    static std::optional<onewire::Triplet> triplet(bool direction) noexcept {
        if (!Dev::command(ds2482::cmd::ow_triplet, direction ? 0x80 : 0x00)) {
            return std::nullopt;
        }
        const auto st = wait_idle();
        if (!st) {
            return std::nullopt;
        }
        return onewire::Triplet{.id_bit = (*st & ds2482::status::single_bit) != 0,
                                .complement_bit = (*st & ds2482::status::triplet_second) != 0,
                                .direction = (*st & ds2482::status::direction) != 0};
    }

    /// Status after the last reset: PPD, SD (short), LL.
    [[nodiscard]] static std::uint8_t last_status() noexcept { return last_status_; }

private:
    static bool write_config(std::uint8_t lower) noexcept {
        if (!Dev::command(ds2482::cmd::write_config, ds2482::config_byte(lower))) {
            return false;
        }
        std::array<std::byte, 1> v{};  // the read pointer is at the configuration (to verify)
        return Dev::read(v) && std::to_integer<std::uint8_t>(v[0]) == lower;
    }

    /// Commands leave the read pointer at the status register: read it until 1WB clears.
    static std::optional<std::uint8_t> wait_idle() noexcept {
        std::array<std::byte, 1> st{};
        for (unsigned i = 0; i < C.busy_polls; ++i) {
            if (!Dev::read(st)) {
                return std::nullopt;
            }
            const auto v = std::to_integer<std::uint8_t>(st[0]);
            if ((v & ds2482::status::busy) == 0) {
                return v;
            }
        }
        return std::nullopt;
    }

    static inline std::uint8_t last_status_ = 0;
};

}  // namespace rtos::devices
