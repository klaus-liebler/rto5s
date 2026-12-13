// SPDX-License-Identifier: EUPL-1.2
//
// WCH CH224Q USB Power Delivery sink controller over I2C (datasheet CH224DS1-EN V2.0, 5.2.3): the
// protocol handshake status, the maximum current of the PD contract, the voltage request and the
// adapter's power data. The I2C interface is there when CFG1 selects the voltage by a single resistor
// (CFG2 = SCL, CFG3 = SDA, up to 400 kHz). The datasheet names two 7-bit addresses, 0x22 and 0x23,
// without saying what selects one: probe() finds it.
//
//   using Pd = rtos::devices::Ch224q<I2c3>;
//   if (Pd::probe()) { if (auto s = Pd::status(); s && s->pd()) { auto ma = Pd::max_current_ma(); } }
//
// Registers (Table 5-3): 0x09 status (read only), 0x0A voltage request (write only), 0x50 maximum
// current in 50 mA (valid while PD is the handshaken protocol), 0x51/0x52 AVS voltage in 25 mV (high
// byte first), 0x53 PPS voltage in 100 mV, 0x60..0x8F the adapter's SRCCAP (EPR_SRCCAP in EPR mode).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "rtos/devices/i2c.hpp"

namespace rtos::devices {

namespace ch224q {
inline constexpr std::uint8_t status = 0x09, voltage = 0x0A, current = 0x50, avs_high = 0x51, avs_low = 0x52, pps = 0x53,
                              power_data = 0x60;
inline constexpr std::size_t power_data_bytes = 0x30;  ///< 0x60..0x8F
inline constexpr std::array<std::uint8_t, 2> addresses{0x22, 0x23};
inline constexpr std::uint32_t current_step_ma = 50;
inline constexpr std::uint32_t pps_step_mv = 100, avs_step_mv = 25;
}  // namespace ch224q

/// The requested voltage (register 0x0A).
enum class Ch224Voltage : std::uint8_t { V5 = 0, V9 = 1, V12 = 2, V15 = 3, V20 = 4, V28 = 5, Pps = 6, Avs = 7 };

/// The protocol status (register 0x09): bits 0-4 a successful handshake of BC, QC2, QC3, PD, EPR; bit 5
/// the adapter offers EPR (more than 100 W), bit 6 AVS.
struct Ch224Status {
    std::uint8_t raw = 0;
    [[nodiscard]] constexpr bool bc() const noexcept { return (raw & 0x01) != 0; }
    [[nodiscard]] constexpr bool qc2() const noexcept { return (raw & 0x02) != 0; }
    [[nodiscard]] constexpr bool qc3() const noexcept { return (raw & 0x04) != 0; }
    [[nodiscard]] constexpr bool pd() const noexcept { return (raw & 0x08) != 0; }
    [[nodiscard]] constexpr bool epr() const noexcept { return (raw & 0x10) != 0; }
    [[nodiscard]] constexpr bool epr_offered() const noexcept { return (raw & 0x20) != 0; }
    [[nodiscard]] constexpr bool avs_offered() const noexcept { return (raw & 0x40) != 0; }
    /// Any protocol handshaken (BC, QC2, QC3, PD, EPR).
    [[nodiscard]] constexpr bool any() const noexcept { return (raw & 0x1F) != 0; }
};

template <I2cBus Bus>
class Ch224q {
public:
    using bus = Bus;  ///< for resource checks (rtos/distinct.hpp); the address is found at run time

    /// Finds the chip at one of its two addresses (reads the status register). false: neither answers.
    static bool probe() noexcept {
        for (const std::uint8_t a : ch224q::addresses) {
            std::array<std::byte, 1> rx{};
            if (transfer(a, std::array{std::byte{ch224q::status}}, rx)) {
                address_ = a;
                return true;
            }
        }
        address_ = 0;
        return false;
    }

    /// The address probe() found (0: none).
    [[nodiscard]] static std::uint8_t address() noexcept { return address_; }

    [[nodiscard]] static std::optional<Ch224Status> status() noexcept {
        const auto v = read8(ch224q::status);
        if (!v) return std::nullopt;
        return Ch224Status{*v};
    }

    /// The maximum current of the PD contract in mA (meaningful only while status().pd()).
    [[nodiscard]] static std::optional<std::uint32_t> max_current_ma() noexcept {
        const auto v = read8(ch224q::current);
        if (!v) return std::nullopt;
        return *v * ch224q::current_step_ma;
    }

    /// Requests a fixed voltage (5 .. 28 V; for PPS and AVS: request_pps(), request_avs()).
    static bool request(Ch224Voltage v) noexcept { return write8(ch224q::voltage, static_cast<std::uint8_t>(v)); }

    /// Requests a PPS voltage (100 mV steps, up to 25.5 V): the voltage first, then the mode (datasheet 0x53).
    static bool request_pps(std::uint32_t millivolts) noexcept {
        const std::uint32_t steps = millivolts / ch224q::pps_step_mv;
        if (steps > 0xFF) return false;
        return write8(ch224q::pps, static_cast<std::uint8_t>(steps)) && request(Ch224Voltage::Pps);
    }

    /// Requests an AVS voltage (25 mV steps): high byte first, then the mode (datasheet 0x51/0x52).
    static bool request_avs(std::uint32_t millivolts) noexcept {
        const std::uint32_t steps = millivolts / ch224q::avs_step_mv;
        if (steps > 0xFFFF) return false;
        return write8(ch224q::avs_high, static_cast<std::uint8_t>(steps >> 8)) &&
               write8(ch224q::avs_low, static_cast<std::uint8_t>(steps)) && request(Ch224Voltage::Avs);
    }

    /// The adapter's power data (0x60..0x8F, one continuous read): its SRCCAP, or EPR_SRCCAP in EPR mode.
    /// The datasheet does not describe the layout inside: the bytes as the chip gives them.
    static bool power_data(std::span<std::byte, ch224q::power_data_bytes> out) noexcept {
        return address_ != 0 && transfer(address_, std::array{std::byte{ch224q::power_data}}, out);
    }

private:
    template <class Tx>
    static bool transfer(std::uint8_t address, const Tx& tx, std::span<std::byte> rx) noexcept {
        using Result = decltype(Bus::write_read(address, std::span<const std::byte>{}, std::span<std::byte>{}));
        return Bus::write_read(address, std::span<const std::byte>(tx), rx) == Result::Ok;
    }
    static std::optional<std::uint8_t> read8(std::uint8_t reg) noexcept {
        std::array<std::byte, 1> rx{};
        if (address_ == 0 || !transfer(address_, std::array{std::byte{reg}}, rx)) return std::nullopt;
        return std::to_integer<std::uint8_t>(rx[0]);
    }
    static bool write8(std::uint8_t reg, std::uint8_t value) noexcept {
        return address_ != 0 && transfer(address_, std::array{std::byte{reg}, std::byte{value}}, {});
    }

    static inline std::uint8_t address_ = 0;
};

}  // namespace rtos::devices
