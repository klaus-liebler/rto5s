// SPDX-License-Identifier: MIT
//
// InvenSense (TDK) MPU-6050: 3-axis accelerometer and gyroscope over I2C, address 0x68 (AD0 low)
// or 0x69. A PolledSensor (i2c_sensor.hpp); full-scale ranges are template arguments:
//
//   using Imu = rtos::devices::Mpu6050<I2c1, {.accel = mpu6050::AccelRange::g4}>;
//   rtos::devices::SensorRunner<Imu> imu;            // imu.reading()->accel_mg[2]
//
// - probe(): WHO_AM_I (0x75) = 0x68 (also with AD0 high).
// - init(): PWR_MGMT_1 (0x6B) = 0x01 (awake, clock from the X gyro), GYRO_CONFIG (0x1B) and
//   ACCEL_CONFIG (0x1C) = range << 3.
// - readout(): one burst of 14 bytes from ACCEL_XOUT_H (0x3B): accelerometer x, y, z,
//   temperature, gyroscope x, y, z, each big-endian. Sensitivity: 16384 >> range LSB/g,
//   131 / 2^range LSB/(°/s); temperature = raw / 340 + 36.53 °C.
//
// Ported from espidf-components/mpu6050 (MIT; registers and scaling as Espressif's mpu6050
// component). Not ported: its complementary filter (roll/pitch) and the interrupt configuration.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace mpu6050 {
inline constexpr std::uint8_t address_low = 0x68, address_high = 0x69;
inline constexpr std::uint8_t reg_gyro_config = 0x1B, reg_accel_config = 0x1C, reg_accel_xout_h = 0x3B,
                              reg_pwr_mgmt_1 = 0x6B, reg_who_am_i = 0x75;
inline constexpr std::uint8_t who_am_i = 0x68;
enum class AccelRange : std::uint8_t { g2, g4, g8, g16 };
enum class GyroRange : std::uint8_t { dps250, dps500, dps1000, dps2000 };
struct Config {
    std::uint8_t address = address_low;
    AccelRange accel = AccelRange::g2;
    GyroRange gyro = GyroRange::dps250;
    std::uint32_t interval_ms = 10;
};

struct Reading {
    std::array<std::int16_t, 3> accel_raw{}, gyro_raw{};
    std::array<std::int32_t, 3> accel_mg{};     ///< milli-g
    std::array<std::int32_t, 3> gyro_mdps{};    ///< milli-degree per second
    std::int32_t temperature_centi_c = 0;
};

[[nodiscard]] constexpr Reading convert(const std::array<std::uint8_t, 14>& b, const Config& c) noexcept {
    const auto s16 = [&](std::size_t i) { return static_cast<std::int16_t>(b[i] << 8 | b[i + 1]); };
    Reading r{};
    const std::int32_t accel_lsb_per_g = 16'384 >> static_cast<unsigned>(c.accel);
    for (std::size_t i = 0; i < 3; ++i) {
        r.accel_raw[i] = s16(2 * i);
        r.gyro_raw[i] = s16(8 + 2 * i);
        r.accel_mg[i] = r.accel_raw[i] * 1'000 / accel_lsb_per_g;
        // 131 LSB/(°/s) at ±250 °/s, halved per range step: mdps = raw * 1000 * 2^range / 131
        r.gyro_mdps[i] = static_cast<std::int32_t>(std::int64_t{r.gyro_raw[i]} * (1'000 << static_cast<unsigned>(c.gyro)) / 131);
    }
    r.temperature_centi_c = s16(6) * 100 / 340 + 3'653;
    return r;
}
}  // namespace mpu6050

template <I2cBus Bus, mpu6050::Config C = {}>
class Mpu6050 {
    using Regs = I2cRegisters<Bus, C.address>;

public:
    using Reading = mpu6050::Reading;
    using bus = Bus;
    static constexpr std::uint8_t address = C.address;

    [[nodiscard]] static bool probe() noexcept { return Regs::read8(mpu6050::reg_who_am_i) == mpu6050::who_am_i; }
    static SensorStep init() noexcept {
        return SensorStep::done_if(Regs::write8(mpu6050::reg_pwr_mgmt_1, 0x01) &&
                                   Regs::write8(mpu6050::reg_gyro_config, static_cast<std::uint8_t>(static_cast<unsigned>(C.gyro) << 3)) &&
                                   Regs::write8(mpu6050::reg_accel_config, static_cast<std::uint8_t>(static_cast<unsigned>(C.accel) << 3)));
    }
    static SensorStep trigger() noexcept { return SensorStep::done(); }
    static SensorStep readout(Reading& r) noexcept {
        std::array<std::byte, 14> rx{};
        if (!Regs::read(mpu6050::reg_accel_xout_h, rx)) {
            return SensorStep::failed();
        }
        std::array<std::uint8_t, 14> b{};
        for (std::size_t i = 0; i < b.size(); ++i) {
            b[i] = std::to_integer<std::uint8_t>(rx[i]);
        }
        r = mpu6050::convert(b, C);
        return SensorStep::done(C.interval_ms);
    }
};

}  // namespace rtos::devices
