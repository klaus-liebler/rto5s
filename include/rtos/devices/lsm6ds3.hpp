// SPDX-License-Identifier: MIT
//
// ST LSM6DS3 / LSM6DS3TR-C: 3-axis accelerometer and gyroscope over I2C, address 0x6A (SA0 low)
// or 0x6B. A PolledSensor (i2c_sensor.hpp) with the predecessor's fixed configuration:
//
//   using Imu = rtos::devices::Lsm6ds3<I2c1>;
//   rtos::devices::SensorRunner<Imu> imu;            // imu.reading()->accel_mg[2]
//
// - probe(): WHO_AM_I (0x0F) = 0x6A (the LSM6DS3TR-C the predecessor ran on).
// - init(): CTRL1_XL (0x10) = 0x4A (104 Hz, ±4 g, anti-aliasing 100 Hz), CTRL2_G (0x11) = 0x40
//   (104 Hz, ±250 °/s), CTRL7_G (0x16) = 0 (high performance), CTRL8_XL (0x17) = 0x09 (low-pass
//   ODR/4).
// - readout(): 12 bytes from OUTX_L_G (0x22): gyroscope x, y, z, then accelerometer x, y, z, each
//   little-endian. Sensitivities as the predecessor: 131 LSB/(°/s) and 8192 LSB/g.
//   (The LSM6DS3 datasheet gives 8.75 m°/s/LSB at ±250 °/s and 0.122 mg/LSB at ±4 g, i.e.
//   114.3 LSB/(°/s) and 8197 LSB/g - to be checked on the hardware; the gyroscope value differs.)
//
// Ported from espidf-components/lsm6ds3 (MIT). Not ported: kalman.hh / kalman2lsm6ds3.hh (the
// Kalman filter of TKJ Electronics, GPL-2.0: not compatible with rto5s's MIT licence).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace lsm6ds3 {
inline constexpr std::uint8_t address_low = 0x6A, address_high = 0x6B;
inline constexpr std::uint8_t reg_who_am_i = 0x0F, reg_ctrl1_xl = 0x10, reg_ctrl2_g = 0x11, reg_ctrl7_g = 0x16,
                              reg_ctrl8_xl = 0x17, reg_status = 0x1E, reg_outx_l_g = 0x22;
inline constexpr std::uint8_t who_am_i = 0x6A;

struct Reading {
    std::array<std::int16_t, 3> accel_raw{}, gyro_raw{};
    std::array<std::int32_t, 3> accel_mg{};
    std::array<std::int32_t, 3> gyro_mdps{};
};

[[nodiscard]] constexpr Reading convert(const std::array<std::uint8_t, 12>& b) noexcept {
    const auto s16 = [&](std::size_t i) { return static_cast<std::int16_t>(b[i] | b[i + 1] << 8); };
    Reading r{};
    for (std::size_t i = 0; i < 3; ++i) {
        r.gyro_raw[i] = s16(2 * i);
        r.accel_raw[i] = s16(6 + 2 * i);
        r.gyro_mdps[i] = r.gyro_raw[i] * 1'000 / 131;
        r.accel_mg[i] = r.accel_raw[i] * 1'000 / 8'192;
    }
    return r;
}
}  // namespace lsm6ds3

template <I2cBus Bus, std::uint8_t Address = lsm6ds3::address_low, std::uint32_t IntervalMs = 10>
class Lsm6ds3 {
    using Regs = I2cRegisters<Bus, Address>;

public:
    using Reading = lsm6ds3::Reading;
    using bus = Bus;
    static constexpr std::uint8_t address = Address;

    [[nodiscard]] static bool probe() noexcept { return Regs::read8(lsm6ds3::reg_who_am_i) == lsm6ds3::who_am_i; }
    static SensorStep init() noexcept {
        return SensorStep::done_if(Regs::write8(lsm6ds3::reg_ctrl1_xl, 0x4A) && Regs::write8(lsm6ds3::reg_ctrl2_g, 0x40) &&
                                   Regs::write8(lsm6ds3::reg_ctrl7_g, 0x00) && Regs::write8(lsm6ds3::reg_ctrl8_xl, 0x09),
                                   20);
    }
    static SensorStep trigger() noexcept { return SensorStep::done(); }
    static SensorStep readout(Reading& r) noexcept {
        std::array<std::byte, 12> rx{};
        if (!Regs::read(lsm6ds3::reg_outx_l_g, rx)) {
            return SensorStep::failed();
        }
        std::array<std::uint8_t, 12> b{};
        for (std::size_t i = 0; i < b.size(); ++i) {
            b[i] = std::to_integer<std::uint8_t>(rx[i]);
        }
        r = lsm6ds3::convert(b);
        return SensorStep::done(IntervalMs);
    }
};

}  // namespace rtos::devices
