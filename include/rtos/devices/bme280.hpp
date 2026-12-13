// SPDX-License-Identifier: MIT
//
// Bosch BME280: temperature, relative humidity and pressure over I2C (address 0x76 with SDO low,
// 0x77 with SDO high). Forced mode as the datasheet recommends for weather monitoring (BST-BME280-DS002
// section 3.5.1: 1x oversampling, filter off, one measurement on request): start() triggers one
// measurement, busy() reports it running (about 10 ms), read() fetches and compensates it.
//
// The compensation is the integer arithmetic of Bosch's BME280_SensorAPI (bme280.c, BSD-3-Clause,
// Copyright (c) 2020 Bosch Sensortec GmbH): compensate_temperature, the 64-bit compensate_pressure
// and compensate_humidity, with their limits; calibration parsing as parse_temp_press_calib_data and
// parse_humidity_calib_data. Registers and constants: bme280_defs.h of the same API. The host tests
// compare against results of Bosch's code compiled from source (tests/bme280_test.cpp).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "rtos/devices/i2c.hpp"

namespace rtos::devices {

namespace bme280 {
inline constexpr std::uint8_t address_primary = 0x76;    // SDO to GND
inline constexpr std::uint8_t address_secondary = 0x77;  // SDO to VDDIO
inline constexpr std::uint8_t chip_id = 0x60;

inline constexpr std::uint8_t reg_chip_id = 0xD0, reg_reset = 0xE0, reg_calib_tp = 0x88, reg_calib_h = 0xE1,
                              reg_ctrl_hum = 0xF2, reg_status = 0xF3, reg_ctrl_meas = 0xF4, reg_config = 0xF5,
                              reg_data = 0xF7;
inline constexpr std::size_t calib_tp_len = 26, calib_h_len = 7, data_len = 8;
inline constexpr std::uint8_t soft_reset = 0xB6;
inline constexpr std::uint8_t status_measuring = 1u << 3, status_im_update = 1u << 0;
inline constexpr std::uint8_t osr_x1 = 1;     // osrs_t/osrs_p/osrs_h
inline constexpr std::uint8_t mode_forced = 1;  // ctrl_meas mode[1:0]

struct Calibration {
    std::uint16_t t1;
    std::int16_t t2, t3;
    std::uint16_t p1;
    std::int16_t p2, p3, p4, p5, p6, p7, p8, p9;
    std::uint8_t h1;
    std::int16_t h2;
    std::uint8_t h3;
    std::int16_t h4, h5;
    std::int8_t h6;
};

/// One raw measurement (20-bit pressure and temperature, 16-bit humidity).
struct Raw {
    std::uint32_t pressure, temperature, humidity;
};

struct Reading {
    std::int32_t temperature_centi_c;  ///< 0.01 °C, -40.00 .. 85.00
    std::uint32_t pressure_centi_pa;   ///< 0.01 Pa, 300.00 .. 1100.00 hPa
    std::uint32_t humidity_q10;        ///< 1/1024 %RH, 0 .. 100 %
};

[[nodiscard]] constexpr std::uint16_t le16(std::span<const std::uint8_t> b, std::size_t i) noexcept {
    return static_cast<std::uint16_t>(b[i] | b[i + 1] << 8);
}

/// parse_temp_press_calib_data (0x88..0xA1) and parse_humidity_calib_data (0xE1..0xE7).
[[nodiscard]] constexpr Calibration parse_calibration(std::span<const std::uint8_t, calib_tp_len> tp,
                                                      std::span<const std::uint8_t, calib_h_len> h) noexcept {
    Calibration c{};
    c.t1 = le16(tp, 0);
    c.t2 = static_cast<std::int16_t>(le16(tp, 2));
    c.t3 = static_cast<std::int16_t>(le16(tp, 4));
    c.p1 = le16(tp, 6);
    c.p2 = static_cast<std::int16_t>(le16(tp, 8));
    c.p3 = static_cast<std::int16_t>(le16(tp, 10));
    c.p4 = static_cast<std::int16_t>(le16(tp, 12));
    c.p5 = static_cast<std::int16_t>(le16(tp, 14));
    c.p6 = static_cast<std::int16_t>(le16(tp, 16));
    c.p7 = static_cast<std::int16_t>(le16(tp, 18));
    c.p8 = static_cast<std::int16_t>(le16(tp, 20));
    c.p9 = static_cast<std::int16_t>(le16(tp, 22));
    c.h1 = tp[25];
    c.h2 = static_cast<std::int16_t>(le16(h, 0));
    c.h3 = h[2];
    c.h4 = static_cast<std::int16_t>(static_cast<std::int16_t>(static_cast<std::int8_t>(h[3]) * 16) | (h[4] & 0x0F));
    c.h5 = static_cast<std::int16_t>(static_cast<std::int16_t>(static_cast<std::int8_t>(h[5]) * 16) | (h[4] >> 4));
    c.h6 = static_cast<std::int8_t>(h[6]);
    return c;
}

/// parse_sensor_data (0xF7..0xFE: press msb/lsb/xlsb, temp msb/lsb/xlsb, hum msb/lsb).
[[nodiscard]] constexpr Raw parse_raw(std::span<const std::uint8_t, data_len> d) noexcept {
    return {.pressure = static_cast<std::uint32_t>(d[0]) << 12 | static_cast<std::uint32_t>(d[1]) << 4 | d[2] >> 4,
            .temperature = static_cast<std::uint32_t>(d[3]) << 12 | static_cast<std::uint32_t>(d[4]) << 4 | d[5] >> 4,
            .humidity = static_cast<std::uint32_t>(d[6]) << 8 | d[7]};
}

/// compensate_temperature: 0.01 °C; t_fine for the other two.
[[nodiscard]] constexpr std::int32_t compensate_temperature(const Raw& raw, const Calibration& c,
                                                            std::int32_t& t_fine) noexcept {
    std::int32_t var1 = static_cast<std::int32_t>(raw.temperature / 8) - static_cast<std::int32_t>(c.t1) * 2;
    var1 = (var1 * static_cast<std::int32_t>(c.t2)) / 2048;
    std::int32_t var2 = static_cast<std::int32_t>(raw.temperature / 16) - static_cast<std::int32_t>(c.t1);
    var2 = (((var2 * var2) / 4096) * static_cast<std::int32_t>(c.t3)) / 16384;
    t_fine = var1 + var2;
    std::int32_t t = (t_fine * 5 + 128) / 256;
    return t < -4000 ? -4000 : t > 8500 ? 8500 : t;
}

/// compensate_pressure, 64-bit: 0.01 Pa.
[[nodiscard]] constexpr std::uint32_t compensate_pressure(const Raw& raw, const Calibration& c, std::int32_t t_fine) noexcept {
    constexpr std::uint32_t min = 3'000'000, max = 11'000'000;
    std::int64_t var1 = static_cast<std::int64_t>(t_fine) - 128000;
    std::int64_t var2 = var1 * var1 * static_cast<std::int64_t>(c.p6);
    var2 = var2 + ((var1 * static_cast<std::int64_t>(c.p5)) * 131072);
    var2 = var2 + (static_cast<std::int64_t>(c.p4) * 34359738368);
    var1 = ((var1 * var1 * static_cast<std::int64_t>(c.p3)) / 256) + (var1 * static_cast<std::int64_t>(c.p2) * 4096);
    const std::int64_t var3 = std::int64_t{1} * 140737488355328;
    var1 = (var3 + var1) * static_cast<std::int64_t>(c.p1) / 8589934592;
    if (var1 == 0) {
        return min;  // avoids a division by zero (no calibration)
    }
    std::int64_t var4 = 1048576 - static_cast<std::int64_t>(raw.pressure);
    var4 = (((var4 * std::int64_t{2147483648}) - var2) * 3125) / var1;
    var1 = (static_cast<std::int64_t>(c.p9) * (var4 / 8192) * (var4 / 8192)) / 33554432;
    var2 = (static_cast<std::int64_t>(c.p8) * var4) / 524288;
    var4 = ((var4 + var1 + var2) / 256) + (static_cast<std::int64_t>(c.p7) * 16);
    const auto p = static_cast<std::uint32_t>(((var4 / 2) * 100) / 128);
    return p < min ? min : p > max ? max : p;
}

/// compensate_humidity: 1/1024 %RH.
[[nodiscard]] constexpr std::uint32_t compensate_humidity(const Raw& raw, const Calibration& c, std::int32_t t_fine) noexcept {
    std::int32_t var1 = t_fine - 76800;
    std::int32_t var2 = static_cast<std::int32_t>(raw.humidity * 16384);
    std::int32_t var3 = static_cast<std::int32_t>(c.h4) * 1048576;
    std::int32_t var4 = static_cast<std::int32_t>(c.h5) * var1;
    std::int32_t var5 = (((var2 - var3) - var4) + 16384) / 32768;
    var2 = (var1 * static_cast<std::int32_t>(c.h6)) / 1024;
    var3 = (var1 * static_cast<std::int32_t>(c.h3)) / 2048;
    var4 = ((var2 * (var3 + 32768)) / 1024) + 2097152;
    var2 = ((var4 * static_cast<std::int32_t>(c.h2)) + 8192) / 16384;
    var3 = var5 * var2;
    var4 = ((var3 / 32768) * (var3 / 32768)) / 128;
    var5 = var3 - ((var4 * static_cast<std::int32_t>(c.h1)) / 16);
    var5 = var5 < 0 ? 0 : var5;
    var5 = var5 > 419430400 ? 419430400 : var5;
    const auto h = static_cast<std::uint32_t>(var5 / 4096);
    return h > 102400 ? 102400 : h;
}

[[nodiscard]] constexpr Reading compensate(const Raw& raw, const Calibration& c) noexcept {
    std::int32_t t_fine = 0;
    const std::int32_t t = compensate_temperature(raw, c, t_fine);
    return {.temperature_centi_c = t,
            .pressure_centi_pa = compensate_pressure(raw, c, t_fine),
            .humidity_q10 = compensate_humidity(raw, c, t_fine)};
}
}  // namespace bme280

/// One BME280 on `Bus`. Not thread-safe: one thread uses it.
template <I2cBus Bus>
class Bme280 {
public:
    /// Finds the sensor (0x76, then 0x77), resets it, reads its calibration, sets 1x
    /// oversampling and the filter off. False: no BME280 answered or the bus failed.
    bool init() noexcept {
        for (const std::uint8_t a : {bme280::address_primary, bme280::address_secondary}) {
            address_ = a;
            std::array<std::uint8_t, 1> id{};
            if (read(bme280::reg_chip_id, id) && id[0] == bme280::chip_id) {
                return configure();
            }
        }
        address_ = 0;
        return false;
    }

    [[nodiscard]] std::uint8_t address() const noexcept { return address_; }
    [[nodiscard]] const bme280::Calibration& calibration() const noexcept { return calibration_; }

    /// Triggers one forced-mode measurement.
    bool start() noexcept {
        return write(bme280::reg_ctrl_meas, bme280::osr_x1 << 5 | bme280::osr_x1 << 2 | bme280::mode_forced);
    }

    /// The measurement started by start() is still running (or the bus failed: nullopt).
    [[nodiscard]] std::optional<bool> busy() noexcept {
        std::array<std::uint8_t, 1> st{};
        if (!read(bme280::reg_status, st)) {
            return std::nullopt;
        }
        return (st[0] & bme280::status_measuring) != 0;
    }

    /// The last measurement, compensated.
    [[nodiscard]] std::optional<bme280::Reading> read() noexcept {
        std::array<std::uint8_t, bme280::data_len> d{};
        if (!read(bme280::reg_data, d)) {
            return std::nullopt;
        }
        return bme280::compensate(bme280::parse_raw(d), calibration_);
    }

private:
    bool configure() noexcept {
        if (!write(bme280::reg_reset, bme280::soft_reset)) {
            return false;
        }
        // after the reset the sensor copies its NVM (status.im_update); bounded: a few ms
        for (int i = 0; i < 1000; ++i) {
            std::array<std::uint8_t, 1> st{};
            if (read(bme280::reg_status, st) && (st[0] & bme280::status_im_update) == 0) {
                break;
            }
        }
        std::array<std::uint8_t, bme280::calib_tp_len> tp{};
        std::array<std::uint8_t, bme280::calib_h_len> h{};
        if (!read(bme280::reg_calib_tp, tp) || !read(bme280::reg_calib_h, h)) {
            return false;
        }
        calibration_ = bme280::parse_calibration(tp, h);
        // ctrl_hum takes effect with the next write of ctrl_meas (datasheet 5.4.3)
        return write(bme280::reg_ctrl_hum, bme280::osr_x1) && write(bme280::reg_config, 0) &&
               write(bme280::reg_ctrl_meas, bme280::osr_x1 << 5 | bme280::osr_x1 << 2);  // sleep mode
    }

    bool write(std::uint8_t reg, std::uint8_t value) noexcept {
        const std::array<std::byte, 2> tx{std::byte{reg}, std::byte{value}};
        return ok(Bus::write_read(address_, tx, {}));
    }
    template <std::size_t N>
    bool read(std::uint8_t reg, std::array<std::uint8_t, N>& out) noexcept {
        const std::array<std::byte, 1> tx{std::byte{reg}};
        return ok(Bus::write_read(address_, tx, std::as_writable_bytes(std::span(out))));
    }
    template <class R>
    static constexpr bool ok(R r) noexcept {
        return r == R::Ok;
    }

    std::uint8_t address_ = 0;
    bme280::Calibration calibration_{};
};

}  // namespace rtos::devices
