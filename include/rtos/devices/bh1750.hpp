// SPDX-License-Identifier: MIT
//
// ROHM BH1750FVI ambient light sensor: illuminance over I2C, address 0x23 (ADDR low) or 0x5C
// (ADDR high). A PolledSensor (i2c_sensor.hpp); the mode is a template argument:
//
//   using Light = rtos::devices::Bh1750<I2c1>;                     // continuous, 1 lx resolution
//   rtos::devices::SensorRunner<Light> light;                      // light.reading()->millilux
//
// - Continuous modes: init() writes the mode once, the chip measures by itself; trigger() only
//   waits for the next result. One-time modes: trigger() writes the mode (the chip powers down
//   after each measurement).
// - readout(): two bytes, big-endian; lux = count / 1.2 (H-resolution mode 2: / 2.4).
// - Measurement time: H-resolution modes 180 ms at most, L-resolution 24 ms (datasheet,
//   "Measurement sequence"; typical 120 ms / 16 ms).
//
// Ported from espidf-components/bh1750 (MIT): opcodes and the conversion from there.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace bh1750 {
inline constexpr std::uint8_t address_low = 0x23, address_high = 0x5C;
enum class Mode : std::uint8_t {
    continuous_high = 0x10,
    continuous_high2 = 0x11,
    continuous_low = 0x13,
    once_high = 0x20,
    once_high2 = 0x21,
    once_low = 0x23,
};

[[nodiscard]] constexpr bool one_time(Mode m) noexcept { return (static_cast<std::uint8_t>(m) & 0x20) != 0; }
[[nodiscard]] constexpr std::uint32_t measurement_ms(Mode m) noexcept {
    return (static_cast<std::uint8_t>(m) & 0x03) == 0x03 ? 24 : 180;
}
/// Count -> millilux: count / 1.2 lx, in H-resolution mode 2 count / 2.4 lx.
[[nodiscard]] constexpr std::uint32_t millilux(std::uint16_t count, Mode m) noexcept {
    const std::uint32_t div = (static_cast<std::uint8_t>(m) & 0x03) == 0x01 ? 24 : 12;
    return static_cast<std::uint32_t>(std::uint64_t{count} * 10'000 / div);
}

struct Reading {
    std::uint32_t millilux = 0;
};
}  // namespace bh1750

template <I2cBus Bus, std::uint8_t Address = bh1750::address_low, bh1750::Mode M = bh1750::Mode::continuous_high,
          std::uint32_t IntervalMs = 0>
class Bh1750 {
    using Dev = I2cDevice<Bus, Address>;
    static constexpr std::uint32_t meas = bh1750::measurement_ms(M);

public:
    using Reading = bh1750::Reading;
    using bus = Bus;
    static constexpr std::uint8_t address = Address;

    [[nodiscard]] static bool probe() noexcept { return Dev::present(); }

    static SensorStep init() noexcept {
        if constexpr (bh1750::one_time(M)) {
            return SensorStep::done();
        } else {
            return SensorStep::done_if(Dev::command(static_cast<std::uint8_t>(M)), meas);
        }
    }

    static SensorStep trigger() noexcept {
        if constexpr (bh1750::one_time(M)) {
            return SensorStep::done_if(Dev::command(static_cast<std::uint8_t>(M)), meas);
        } else {
            return SensorStep::done(0);
        }
    }

    static SensorStep readout(Reading& r) noexcept {
        std::array<std::byte, 2> rx{};
        if (!Dev::read(rx)) {
            return SensorStep::failed();
        }
        const auto count = static_cast<std::uint16_t>(std::to_integer<unsigned>(rx[0]) << 8 | std::to_integer<unsigned>(rx[1]));
        r.millilux = bh1750::millilux(count, M);
        // continuous: the next result comes one measurement time later
        return SensorStep::done(bh1750::one_time(M) ? IntervalMs : (IntervalMs > meas ? IntervalMs : meas));
    }
};

}  // namespace rtos::devices
