// SPDX-License-Identifier: MIT
//
// ScioSense (ams) CCS811 gas sensor: equivalent CO2 and total VOC over I2C, address 0x5A (ADDR
// low) or 0x5B. A PolledSensor (i2c_sensor.hpp). nWAKE must be low (tied to GND) - the driver
// does not drive it.
//
//   using Air = rtos::devices::Ccs811<I2c1>;            // a result every second
//   rtos::devices::SensorRunner<Air> air;                // air.reading()->eco2_ppm
//   Air::set_environment(2350, 4500);                    // 23.50 °C, 45.00 %RH (compensation)
//
// - init() in phases: software reset (0xFF: 11 E5 72 8A), 100 ms; HW_ID (0x20) = 0x81, HW_VERSION
//   (0x21) = 0x1X, STATUS = 0x10 (boot mode, valid application), FW_APP_VERSION (0x24), 20 ms;
//   APP_START (0xF4, no data), 10 ms; STATUS = 0x90 (application mode); MEAS_MODE (0x01) = mode << 4.
// - readout(): ALG_RESULT_DATA (0x02, 8 bytes: eCO2, TVOC, STATUS, ERROR_ID, RAW). No new data
//   yet: again 100 ms. ERROR set in STATUS: failed (the runner resets the chip after its retry time).
//   Application firmware before 2.0.0 reports a wrong STATUS inside ALG_RESULT_DATA: STATUS is read
//   on its own first (the predecessor's workaround).
// - The first 20 minutes the values are not reliable (burn-in, datasheet); the baseline
//   (BASELINE 0x11) can be saved and restored: baseline() / set_baseline().
//
// Ported from espidf-components/ccs811 (MIT; its sequence and checks follow Maarten Pennings'
// CCS811 library, MIT). Not ported: firmware flashing (flash()), the nWAKE pin handling.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace ccs811 {
inline constexpr std::uint8_t address_low = 0x5A, address_high = 0x5B;
inline constexpr std::uint8_t reg_status = 0x00, reg_meas_mode = 0x01, reg_alg_result = 0x02, reg_env_data = 0x05,
                              reg_baseline = 0x11, reg_hw_id = 0x20, reg_hw_version = 0x21, reg_fw_app_version = 0x24,
                              reg_error_id = 0xE0, reg_app_start = 0xF4, reg_sw_reset = 0xFF;
inline constexpr std::uint8_t hw_id = 0x81;
inline constexpr std::uint8_t status_error = 0x01, status_data_ready = 0x08, status_app_valid = 0x10,
                              status_fw_mode = 0x80;
/// Drive mode: how often the chip measures.
enum class Mode : std::uint8_t { idle = 0, every_1s = 1, every_10s = 2, every_60s = 3 };
[[nodiscard]] constexpr std::uint32_t period_ms(Mode m) noexcept {
    switch (m) {
        case Mode::every_1s: return 1'000;
        case Mode::every_10s: return 10'000;
        case Mode::every_60s: return 60'000;
        case Mode::idle: break;
    }
    return 1'000;
}

struct Reading {
    std::uint16_t eco2_ppm = 0;
    std::uint16_t tvoc_ppb = 0;
    std::uint16_t raw = 0;  ///< current [15:10] and ADC value [9:0] of the sensor element
};

/// ENV_DATA: humidity and temperature + 25 °C, both in 1/512 (datasheet, ENV_DATA).
[[nodiscard]] constexpr std::array<std::uint8_t, 4> env_data(std::int32_t temperature_centi_c,
                                                             std::uint32_t humidity_centi_pct) noexcept {
    const std::int32_t t = (temperature_centi_c + 2'500) * 512 / 100;
    const std::uint32_t tt = t < 0 ? 0u : (t > 0xFFFF ? 0xFFFFu : static_cast<std::uint32_t>(t));
    const std::uint32_t h = humidity_centi_pct * 512 / 100 > 0xFFFF ? 0xFFFFu : humidity_centi_pct * 512 / 100;
    return {static_cast<std::uint8_t>(h >> 8), static_cast<std::uint8_t>(h), static_cast<std::uint8_t>(tt >> 8),
            static_cast<std::uint8_t>(tt)};
}
}  // namespace ccs811

template <I2cBus Bus, std::uint8_t Address = ccs811::address_low, ccs811::Mode M = ccs811::Mode::every_1s>
class Ccs811 {
    using Dev = I2cDevice<Bus, Address>;
    using Regs = I2cRegisters<Bus, Address>;
    static_assert(M != ccs811::Mode::idle, "CCS811: a measuring mode");

public:
    using Reading = ccs811::Reading;
    using bus = Bus;
    static constexpr std::uint8_t address = Address;

    [[nodiscard]] static bool probe() noexcept {
        phase_ = 0;
        return Dev::present();
    }

    static SensorStep init() noexcept {
        switch (phase_++) {
            case 0:
                return Dev::command(ccs811::reg_sw_reset, 0x11, 0xE5, 0x72, 0x8A) ? SensorStep::again(100) : SensorStep::failed();
            case 1: {
                if (Regs::read8(ccs811::reg_hw_id) != ccs811::hw_id) {
                    return SensorStep::failed();
                }
                const auto version = Regs::read8(ccs811::reg_hw_version);
                if (!version || (*version & 0xF0) != 0x10 || Regs::read8(ccs811::reg_status) != ccs811::status_app_valid) {
                    return SensorStep::failed();
                }
                const auto app = Regs::read16(ccs811::reg_fw_app_version);
                if (!app) {
                    return SensorStep::failed();
                }
                app_version_ = *app;
                return SensorStep::again(20);
            }
            case 2:
                return Dev::command(ccs811::reg_app_start) ? SensorStep::again(10) : SensorStep::failed();
            default:
                if (Regs::read8(ccs811::reg_status) != (ccs811::status_fw_mode | ccs811::status_app_valid)) {
                    return SensorStep::failed();
                }
                return SensorStep::done_if(Regs::write8(ccs811::reg_meas_mode, static_cast<std::uint8_t>(M) << 4));
        }
    }

    /// The chip measures by itself: wait one period.
    static SensorStep trigger() noexcept { return SensorStep::done(ccs811::period_ms(M)); }

    static SensorStep readout(Reading& r) noexcept {
        std::array<std::byte, 8> rx{};
        if (app_version_ < 0x2000) {
            const auto status = Regs::read8(ccs811::reg_status);
            if (!status) {
                return SensorStep::failed();
            }
            if ((*status & ccs811::status_error) != 0) {
                return SensorStep::failed();
            }
            if ((*status & ccs811::status_data_ready) == 0) {
                return SensorStep::again(100);
            }
            if (!Regs::read(ccs811::reg_alg_result, rx)) {
                return SensorStep::failed();
            }
            rx[4] = std::byte{*status};
        } else if (!Regs::read(ccs811::reg_alg_result, rx)) {
            return SensorStep::failed();
        }
        const auto u8 = [&](std::size_t i) { return std::to_integer<std::uint8_t>(rx[i]); };
        const auto u16 = [&](std::size_t i) { return static_cast<std::uint16_t>(u8(i) << 8 | u8(i + 1)); };
        if ((u8(4) & ccs811::status_error) != 0) {
            last_error_ = Regs::read8(ccs811::reg_error_id).value_or(0xFF);  // reading ERROR_ID clears it
            return SensorStep::failed();
        }
        if ((u8(4) & ccs811::status_data_ready) == 0) {
            return SensorStep::again(100);
        }
        r = {u16(0), u16(2), u16(6)};
        return SensorStep::done();
    }

    /// Temperature and humidity for the compensation (ENV_DATA).
    static bool set_environment(std::int32_t temperature_centi_c, std::uint32_t humidity_centi_pct) noexcept {
        const auto e = ccs811::env_data(temperature_centi_c, humidity_centi_pct);
        return Dev::command(ccs811::reg_env_data, e[0], e[1], e[2], e[3]);
    }
    /// BASELINE: save it after 20 minutes of operation (AN000370), restore it after a power-up.
    [[nodiscard]] static std::optional<std::uint16_t> baseline() noexcept { return Regs::read16(ccs811::reg_baseline); }
    static bool set_baseline(std::uint16_t b) noexcept { return Regs::write16(ccs811::reg_baseline, b); }
    /// ERROR_ID of the last failed readout (0xFF: it could not be read).
    [[nodiscard]] static std::uint8_t last_error() noexcept { return last_error_; }
    [[nodiscard]] static std::uint16_t app_version() noexcept { return app_version_; }

private:
    static inline unsigned phase_ = 0;
    static inline std::uint16_t app_version_ = 0;
    static inline std::uint8_t last_error_ = 0;
};

}  // namespace rtos::devices
