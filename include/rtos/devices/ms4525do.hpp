// SPDX-License-Identifier: MIT
//
// TE Connectivity MS4525DO: digital (differential) pressure sensor over I2C, 14-bit pressure and
// 11-bit temperature; address by part number (0x28 "I", 0x36 "J", 0x46 "K", 0x48..0x51 digits 0..9).
// A PolledSensor (i2c_sensor.hpp); the pressure range and output type are template arguments:
//
//   using Pitot = rtos::devices::Ms4525do<I2c1, {.p_min_pa = -6895, .p_max_pa = 6895}>;   // ±1 psi, type A
//   rtos::devices::SensorRunner<Pitot> pitot;                                               // pitot.reading()->pressure_mpa
//
// - readout(): 4 bytes: status [7:6] (0 normal, 2 stale, 3 fault), pressure [13:0], temperature
//   [15:5]. The sensor measures by itself; stale data: again 1 ms; fault: failed.
// - Pressure (output type A: 10 % .. 90 % of 2^14 counts, type B: 5 % .. 95 %):
//     p = (counts - c_min) * (p_max - p_min) / (c_max - c_min) + p_min
//   Temperature: T = counts * 200 / 2047 - 50 °C.
//
// Ported from espidf-components/ms4525 (MIT): addresses, status bits, count limits of types A and
// B. Its temperature conversion (counts / 10 as °F) was wrong; the one here is the datasheet's
// (MS4525DO, "Temperature transfer function") - to be checked on the hardware.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace ms4525do {
enum class OutputType : std::uint8_t { a, b };
struct Config {
    std::int32_t p_min_pa = -6'895;  ///< ±1 psi
    std::int32_t p_max_pa = 6'895;
    OutputType type = OutputType::a;
    std::uint8_t address = 0x28;
    std::uint32_t interval_ms = 10;
};
inline constexpr std::uint8_t status_normal = 0, status_stale = 2, status_fault = 3;

struct Reading {
    std::int32_t pressure_mpa = 0;         ///< millipascal
    std::int32_t temperature_centi_c = 0;
};

[[nodiscard]] constexpr Reading convert(std::uint16_t p_counts, std::uint16_t t_counts, const Config& c) noexcept {
    const std::int32_t c_min = c.type == OutputType::a ? 1'638 : 819;
    const std::int32_t c_max = c.type == OutputType::a ? 14'746 : 15'563;
    const std::int64_t p = (std::int64_t{p_counts} - c_min) * (std::int64_t{c.p_max_pa} - c.p_min_pa) * 1'000 / (c_max - c_min) +
                           std::int64_t{c.p_min_pa} * 1'000;
    return {static_cast<std::int32_t>(p), static_cast<std::int32_t>(std::int32_t{t_counts} * 20'000 / 2'047) - 5'000};
}
}  // namespace ms4525do

template <I2cBus Bus, ms4525do::Config C = {}>
class Ms4525do {
    using Dev = I2cDevice<Bus, C.address>;
    static_assert(C.p_max_pa > C.p_min_pa);

public:
    using Reading = ms4525do::Reading;
    using bus = Bus;
    static constexpr std::uint8_t address = C.address;

    [[nodiscard]] static bool probe() noexcept { return Dev::present(); }
    static SensorStep init() noexcept { return SensorStep::done(); }
    static SensorStep trigger() noexcept { return SensorStep::done(); }
    static SensorStep readout(Reading& r) noexcept {
        std::array<std::byte, 4> rx{};
        if (!Dev::read(rx)) {
            return SensorStep::failed();
        }
        const auto b = [&](std::size_t i) { return std::to_integer<unsigned>(rx[i]); };
        const unsigned status = b(0) >> 6;
        if (status == ms4525do::status_fault) {
            return SensorStep::failed();
        }
        if (status == ms4525do::status_stale) {
            return SensorStep::again(1);
        }
        r = ms4525do::convert(static_cast<std::uint16_t>((b(0) & 0x3F) << 8 | b(1)),
                              static_cast<std::uint16_t>(b(2) << 3 | b(3) >> 5), C);
        return SensorStep::done(C.interval_ms);
    }
};

}  // namespace rtos::devices
