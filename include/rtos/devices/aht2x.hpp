// SPDX-License-Identifier: MIT
//
// Aosong AHT20/AHT21 (and the AHT2x-compatible DHT20): relative humidity and temperature over I2C,
// address 0x38. A PolledSensor (i2c_sensor.hpp):
//
//   using Climate = rtos::devices::Aht2x<I2c1>;
//   rtos::devices::SensorRunner<Climate> climate;   // climate.reading()->temperature_centi_c
//
// - init(): soft reset (0xBA), 20 ms; then the status byte: if bits 3 and 4 are not both set, the
//   three calibration registers 0x1B, 0x1C, 0x1E are re-initialized as in Aosong's sample code
//   (write {reg, 0, 0}, 5 ms, read 3 bytes, 10 ms, write {0xB0 | reg, byte 1, byte 2}).
// - trigger(): 0xAC 0x33 0x00, measurement 80 ms.
// - readout(): 7 bytes: status, 20 bits humidity, 20 bits temperature, CRC-8 (0x31, start 0xFF).
//   Still busy (status bit 7): again 10 ms. RH = raw / 2^20 * 100 %, T = raw / 2^20 * 200 - 50 °C.
//
// Ported from espidf-components/aht_sensor (MIT); command bytes, timing and conversion from that
// driver (which ran on Klaus's boards) and the AHT20 datasheet (Aosong, V1.0). The predecessor
// waited 500 ms per step and slept inside Initialize; here every step returns.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace aht2x {
inline constexpr std::uint8_t address = 0x38;
inline constexpr std::uint8_t cmd_soft_reset = 0xBA;
inline constexpr std::array<std::uint8_t, 3> cmd_trigger{0xAC, 0x33, 0x00};
inline constexpr std::uint8_t status_busy = 0x80, status_calibrated_mask = 0x18;
inline constexpr std::array<std::uint8_t, 3> calibration_registers{0x1B, 0x1C, 0x1E};

struct Reading {
    std::int32_t temperature_centi_c = 0;  ///< 0.01 °C
    std::uint32_t humidity_centi_pct = 0;  ///< 0.01 %RH
};

/// The 7 bytes of a measurement -> reading; false if busy or the CRC does not match.
[[nodiscard]] constexpr bool decode(const std::array<std::uint8_t, 7>& b, Reading& r) noexcept {
    if ((b[0] & status_busy) != 0 || crc8_31(b.data(), 6) != b[6]) {
        return false;
    }
    const std::uint32_t h = (std::uint32_t{b[1]} << 12) | (std::uint32_t{b[2]} << 4) | (b[3] >> 4);
    const std::uint32_t t = ((std::uint32_t{b[3]} & 0x0F) << 16) | (std::uint32_t{b[4]} << 8) | b[5];
    r.humidity_centi_pct = static_cast<std::uint32_t>((std::uint64_t{h} * 10'000) >> 20);
    r.temperature_centi_c = static_cast<std::int32_t>((std::uint64_t{t} * 20'000) >> 20) - 5'000;
    return true;
}
}  // namespace aht2x

template <I2cBus Bus, std::uint8_t Address = aht2x::address, std::uint32_t IntervalMs = 1'000>
class Aht2x {
    using Dev = I2cDevice<Bus, Address>;

public:
    using Reading = aht2x::Reading;
    using bus = Bus;  ///< bus and address: for resource checks (rtos/distinct.hpp)
    static constexpr std::uint8_t address = Address;

    [[nodiscard]] static bool probe() noexcept {
        phase_ = 0;
        return Dev::present();
    }

    static SensorStep init() noexcept {
        if (phase_ == 0) {
            phase_ = 1;
            return Dev::command(aht2x::cmd_soft_reset) ? SensorStep::again(20) : SensorStep::failed();
        }
        if (phase_ == 1) {
            std::array<std::byte, 1> status{};
            if (!Dev::read(status)) {
                return SensorStep::failed();
            }
            if ((std::to_integer<std::uint8_t>(status[0]) & aht2x::status_calibrated_mask) == aht2x::status_calibrated_mask) {
                return SensorStep::done();
            }
            phase_ = 2;
        }
        // phases 2..10: three sub-steps for each of the three calibration registers
        const unsigned index = (phase_ - 2) / 3, sub = (phase_ - 2) % 3;
        const std::uint8_t reg = aht2x::calibration_registers[index];
        ++phase_;
        const bool last = phase_ == 2 + 3 * aht2x::calibration_registers.size();
        switch (sub) {
            case 0:
                return Dev::command(reg, 0, 0) ? SensorStep::again(5) : SensorStep::failed();
            case 1: {
                std::array<std::byte, 3> rx{};
                if (!Dev::read(rx)) {
                    return SensorStep::failed();
                }
                calibration_[0] = std::to_integer<std::uint8_t>(rx[1]);
                calibration_[1] = std::to_integer<std::uint8_t>(rx[2]);
                return SensorStep::again(10);
            }
            default:
                if (!Dev::command(0xB0 | reg, calibration_[0], calibration_[1])) {
                    return SensorStep::failed();
                }
                return last ? SensorStep::done(10) : SensorStep::again(10);
        }
    }

    static SensorStep trigger() noexcept {
        return SensorStep::done_if(Dev::command(aht2x::cmd_trigger[0], aht2x::cmd_trigger[1], aht2x::cmd_trigger[2]), 80);
    }

    static SensorStep readout(Reading& r) noexcept {
        std::array<std::byte, 7> rx{};
        if (!Dev::read(rx)) {
            return SensorStep::failed();
        }
        std::array<std::uint8_t, 7> b{};
        for (std::size_t i = 0; i < b.size(); ++i) {
            b[i] = std::to_integer<std::uint8_t>(rx[i]);
        }
        if ((b[0] & aht2x::status_busy) != 0) {
            return SensorStep::again(10);
        }
        return SensorStep::done_if(aht2x::decode(b, r), IntervalMs);
    }

private:
    static inline unsigned phase_ = 0;
    static inline std::array<std::uint8_t, 2> calibration_{};
};

}  // namespace rtos::devices
