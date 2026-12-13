// SPDX-License-Identifier: EUPL-1.2
//
// Nooploop TOFSense-F/F2 single-point laser rangefinders in I2C mode (protocol NLink_TOFSense_IIC_Frame0,
// TOFSense-F User Manual V2.0, 7.3.4). Waveshare sells the TOFSense-F2 Mini as "TOF Laser Range Sensor
// Mini" (SKU 28761): 0.02 .. 7.8 m, 50 Hz, supply 4.3 .. 5.2 V, 3.3 V logic, I2C up to 400 kHz.
//
// The module leaves the factory in UART mode: I2C and its ID are set once with Nooploop's NAssistant
// (USB-TTL). Its 7-bit address is 0x08 + ID (tofsense::address(id)); a new ID takes effect after a
// power cycle. It measures continuously by itself: read() returns the latest result, no start, no
// interrupt line.
//
//   using Tof = rtos::devices::TofSense<I2c4, rtos::devices::tofsense::address(1)>;
//   if (Tof::probe()) { ... if (auto m = Tof::read(); m && m->valid) { m->distance_mm ... } }
//
// Registers are 32-bit words, little-endian; an access writes the register address, STOP, then reads
// (the manual's sequence: a separate transfer each, no repeated start).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "rtos/devices/i2c.hpp"

namespace rtos::devices {

namespace tofsense {
inline constexpr std::uint8_t reg_config = 0x0C;    ///< [2:0] interface (3 = I2C), [3] output mode, [15:8] ID
inline constexpr std::uint8_t reg_distance = 0x24;  ///< distance, mm (32 bit)
inline constexpr std::uint8_t reg_status = 0x28;    ///< [15:0] distance status (1 = valid), [31:16] signal strength
inline constexpr std::uint8_t interface_i2c = 3;
inline constexpr std::uint8_t base_address = 0x08;

/// The 7-bit address of the module with this ID (0 .. 111; TofSense checks the range).
[[nodiscard]] consteval std::uint8_t address(std::uint8_t id) { return static_cast<std::uint8_t>(base_address + id); }

[[nodiscard]] constexpr std::uint32_t le32(std::span<const std::byte, 4> b) noexcept {
    return std::to_integer<std::uint32_t>(b[0]) | (std::to_integer<std::uint32_t>(b[1]) << 8) |
           (std::to_integer<std::uint32_t>(b[2]) << 16) | (std::to_integer<std::uint32_t>(b[3]) << 24);
}
}  // namespace tofsense

/// One result of the module.
struct TofSenseReading {
    std::uint32_t distance_mm;
    bool valid;                    ///< the module's distance status: the distance is a measurement
    std::uint16_t signal_strength;  ///< larger = stronger return (depends on the target's reflectivity)
};

template <I2cBus Bus, std::uint8_t Address>
class TofSense {
    static_assert(Address >= tofsense::base_address && Address <= tofsense::base_address + 111, "address 0x08 + ID (0 .. 111)");

public:
    using bus = Bus;  ///< bus and address: for resource checks (rtos/distinct.hpp)
    static constexpr std::uint8_t address = Address;

    /// The module answers in I2C mode with the ID that belongs to this address.
    [[nodiscard]] static bool probe() noexcept {
        std::array<std::byte, 4> raw{};
        if (!read_registers(tofsense::reg_config, raw)) {
            return false;
        }
        const std::uint32_t config = tofsense::le32(raw);
        return (config & 0x07) == tofsense::interface_i2c && ((config >> 8) & 0xFF) == Address - tofsense::base_address;
    }

    /// The latest result (distance and status in one read), nullopt when the module does not answer.
    [[nodiscard]] static std::optional<TofSenseReading> read() noexcept {
        std::array<std::byte, 8> raw{};
        if (!read_registers(tofsense::reg_distance, raw)) {
            return std::nullopt;
        }
        const std::uint32_t status = tofsense::le32(std::span<const std::byte, 4>(raw.data() + 4, 4));
        return TofSenseReading{.distance_mm = tofsense::le32(std::span<const std::byte, 4>(raw.data(), 4)),
                               .valid = (status & 0xFFFF) == 1,
                               .signal_strength = static_cast<std::uint16_t>(status >> 16)};
    }

private:
    static bool read_registers(std::uint8_t reg, std::span<std::byte> rx) noexcept {
        const std::array<std::byte, 1> tx{std::byte{reg}};
        return ok(Bus::write_read(Address, tx, {})) && ok(Bus::write_read(Address, {}, rx));
    }
    template <class R>
    static constexpr bool ok(R r) noexcept {
        return r == R::Ok;
    }
};

}  // namespace rtos::devices
