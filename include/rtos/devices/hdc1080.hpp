// SPDX-License-Identifier: MIT
//
// TI HDC1080: relative humidity and temperature over I2C, address 0x40. A PolledSensor
// (i2c_sensor.hpp); resolutions and heater are template arguments:
//
//   using Climate = rtos::devices::Hdc1080<I2c1>;    // 14 bit each, heater off
//   rtos::devices::SensorRunner<Climate> climate;
//
// - init(): configuration register 0x02 (16 bit, big-endian; the settings sit in the high byte:
//   HRES [9:8], TRES [10], MODE [12] = 1: temperature and humidity in one sequence, HEAT [13]).
// - trigger(): the register pointer 0x00 alone starts the sequence; 14-bit conversions take
//   6.35 + 6.5 ms (datasheet SNAS672, 7.5 Electrical characteristics), 20 ms are waited.
// - readout(): 4 bytes without a pointer write: temperature, humidity, each big-endian;
//   T = raw / 2^16 * 165 - 40 °C, RH = raw / 2^16 * 100 %.
//
// Ported from espidf-components/hdc1080 (MIT), with two of its bugs fixed: it read the 16-bit
// values little-endian, and with MODE = 0 its register reads (which write the pointer again)
// started new conversions instead of fetching the result.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace hdc1080 {
inline constexpr std::uint8_t address = 0x40;
inline constexpr std::uint8_t reg_temperature = 0x00, reg_humidity = 0x01, reg_config = 0x02;
enum class HumidityResolution : std::uint8_t { bits14 = 0b00, bits11 = 0b01, bits8 = 0b10 };
enum class TemperatureResolution : std::uint8_t { bits14 = 0, bits11 = 1 };

struct Config {
    TemperatureResolution temperature = TemperatureResolution::bits14;
    HumidityResolution humidity = HumidityResolution::bits14;
    bool heater = false;
    std::uint32_t interval_ms = 1'000;
};

/// The high byte of the configuration register.
[[nodiscard]] constexpr std::uint8_t config_high(const Config& c) noexcept {
    return static_cast<std::uint8_t>(static_cast<unsigned>(c.humidity) | static_cast<unsigned>(c.temperature) << 2 |
                                     1u << 4 /* MODE: both */ | (c.heater ? 1u << 5 : 0u));
}

struct Reading {
    std::int32_t temperature_centi_c = 0;
    std::uint32_t humidity_centi_pct = 0;
};

[[nodiscard]] constexpr Reading convert(std::uint16_t t, std::uint16_t h) noexcept {
    return {static_cast<std::int32_t>((std::uint32_t{t} * 16'500) >> 16) - 4'000,
            static_cast<std::uint32_t>((std::uint32_t{h} * 10'000) >> 16)};
}
}  // namespace hdc1080

template <I2cBus Bus, hdc1080::Config C = {}>
class Hdc1080 {
    using Dev = I2cDevice<Bus, hdc1080::address>;

public:
    using Reading = hdc1080::Reading;
    using bus = Bus;
    static constexpr std::uint8_t address = hdc1080::address;

    [[nodiscard]] static bool probe() noexcept { return Dev::present(); }

    static SensorStep init() noexcept {
        return SensorStep::done_if(Dev::command(hdc1080::reg_config, hdc1080::config_high(C), 0x00), 15);
    }

    static SensorStep trigger() noexcept { return SensorStep::done_if(Dev::command(hdc1080::reg_temperature), 20); }

    static SensorStep readout(Reading& r) noexcept {
        std::array<std::byte, 4> rx{};
        if (!Dev::read(rx)) {
            return SensorStep::failed();  // a NACK: the conversion is not done (or the chip is gone)
        }
        const auto be = [&](std::size_t i) {
            return static_cast<std::uint16_t>(std::to_integer<unsigned>(rx[i]) << 8 | std::to_integer<unsigned>(rx[i + 1]));
        };
        r = hdc1080::convert(be(0), be(2));
        return SensorStep::done(C.interval_ms);
    }
};

}  // namespace rtos::devices
