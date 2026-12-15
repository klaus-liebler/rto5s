// SPDX-License-Identifier: MIT
//
// The PHY's temperature sensor functions in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4;
// facts in docs/esp32s3-wifi-hw/phy.md, "Temperature sensor"). They replace libphy's functions of
// the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_format.hpp"
#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
// this file's functions, in the order they call each other
void phy_set_tsens_power(std::uint8_t on) noexcept;
std::uint8_t tsens_dac_to_index(std::uint8_t dac) noexcept;
std::uint8_t ram_tsens_code_read() noexcept;
std::uint8_t tsens_dac_cal_new(std::int16_t temperature, std::uint8_t index) noexcept;
std::int16_t ram_tsens_temp_read_new() noexcept;
std::int16_t phy_get_tsens_value() noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }

/// SENS SAR_TSENS_CTRL (ESP-IDF temperature_sensor_ll.h): bits 22..23 power, bit 24 dump out,
/// bits 0..7 the reading.
inline constexpr std::uintptr_t tsens_ctrl = 0x6000'8850;

using rtos::port::esp32s3::wifi::phy_format::tsens_dac;
using rtos::port::esp32s3::wifi::phy_format::tsens_index;
using rtos::port::esp32s3::wifi::phy_format::tsens_range;
}  // namespace

extern "C" {

/// Sensor power (SAR_TSENS_CTRL bits 22..23) on or off.
void phy_set_tsens_power(std::uint8_t on) noexcept {
    reg(tsens_ctrl) = (reg(tsens_ctrl) & 0xFF3F'FFFFu) | (on != 0 ? 0x00C0'0000u : 0u);
}

/// The sensor's clocks on (SENS 0x034 bit 22, 0x904 bits 31 and 29), powered, dump off.
void tsens_read_init_new(unsigned /*on*/, unsigned /*range*/) noexcept {
    reg(0x6000'8034) = reg(0x6000'8034) | 0x0040'0000u;
    reg(0x6000'8904) = reg(0x6000'8904) | 0x8000'0000u;
    reg(0x6000'8904) = reg(0x6000'8904) | 0x2000'0000u;
    phy_set_tsens_power(1);
    reg(tsens_ctrl) = reg(tsens_ctrl) & 0xFEFF'FFFFu;
}

/// The range index of DAC value `dac` (5 for none; phy_format.hpp).
std::uint8_t tsens_dac_to_index(std::uint8_t dac) noexcept { return tsens_index(dac); }

/// One reading: dump out set and cleared, then the reading (bits 0..7) as libphy reads it, after
/// the clear.
std::uint8_t ram_tsens_code_read() noexcept {
    reg(tsens_ctrl) = reg(tsens_ctrl) | 0x0100'0000u;
    reg(tsens_ctrl) = reg(tsens_ctrl) & 0xFEFF'FFFFu;
    return static_cast<std::uint8_t>(reg(tsens_ctrl) & 0xFF);
}

/// The DAC for `temperature` measured in range `index` (phy_format.hpp), written to the sensor
/// if the range changes.
std::uint8_t tsens_dac_cal_new(std::int16_t temperature, std::uint8_t index) noexcept {
    const auto d = tsens_dac(temperature, index);
    if (!d.keep) {
        rom::i2c_write_mask(105, 0, 6, 3, 0, d.dac);
    }
    return d.dac;
}

/// A temperature reading: the range from the sensor's DAC into phy_param 0x0AA, the code through
/// the ROM table's `tsens_code_read`, ROM `code_to_temp` with the range's offset, then the range
/// adjusted to the temperature.
std::int16_t ram_tsens_temp_read_new() noexcept {
    const auto dac = static_cast<std::uint8_t>(rom::fn<unsigned(unsigned, unsigned, unsigned)>(Fn::i2c_readReg)(105, 0, 6) & 0xF);
    pp::put<std::uint8_t>(pp::tsens_range, tsens_dac_to_index(dac));
    const unsigned code = rom::fn<unsigned()>(Fn::tsens_code_read)();
    const auto index = pp::get<std::uint8_t>(pp::tsens_range);
    const auto temperature =
        static_cast<std::int16_t>(rom::fn<int(unsigned, int)>(Fn::code_to_temp)(code, tsens_range(index).offset));
    tsens_dac_cal_new(temperature, index);
    return temperature;
}

std::int16_t phy_get_tsens_value() noexcept { return ram_tsens_temp_read_new(); }

/// A temperature reading into phy_param 0x092.
std::int16_t ram_tsens_temp_read() noexcept {
    const std::int16_t t = phy_get_tsens_value();
    pp::put<std::int16_t>(pp::temperature, t);
    return t;
}

/// The temperature at the start (docs: "Temperature sensor"): a reading (ROM table
/// `tsens_temp_read`); the reference temperature phy_param 0x20A from the init data's 0x206 if
/// phy_param 0x204 is 17, else from the reading when `no_track`; reference and reading into
/// phy_param 0x2C4/0x2C6 and 0x096/0x094.
void get_temp_init(unsigned /*first_time*/, unsigned no_track) noexcept {
    rom::fn<int()>(Fn::tsens_temp_read)();
    if (pp::get<std::uint8_t>(pp::init_mode) == 17) {
        pp::put<std::uint16_t>(pp::temperature_reference, pp::get<std::uint16_t>(pp::temperature_init));
    } else if ((no_track & 0xFF) != 0) {
        pp::put<std::uint16_t>(pp::temperature_reference, pp::get<std::uint16_t>(pp::temperature));
    }
    const auto reference = pp::get<std::uint16_t>(pp::temperature_reference);
    const auto now = pp::get<std::uint16_t>(pp::temperature);
    pp::put<std::uint16_t>(pp::temperature_reference_copy, reference);
    pp::put<std::uint16_t>(pp::temperature_copy, now);
    pp::put<std::uint16_t>(pp::temperature_reference_track, reference);
    pp::put<std::uint16_t>(pp::temperature_track, now);
}

/// The TX power correction for the temperature `now` against `reference` (phy_format.hpp).
std::int8_t ram_temp_to_power(std::int16_t now, std::int16_t reference) noexcept {
    return rtos::port::esp32s3::wifi::phy_format::temp_to_power(now, reference);
}

}  // extern "C"
