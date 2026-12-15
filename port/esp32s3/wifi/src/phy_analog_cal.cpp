// SPDX-License-Identifier: MIT
//
// The RC calibration in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts in
// docs/esp32s3-wifi-hw/phy.md, "RC calibration"). It replaces libphy's functions of the same name
// (port/esp32s3/wifi/phy/replaced.txt).
#include <algorithm>
#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" void ets_delay_us(std::uint32_t us);

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;

inline constexpr std::size_t rc_dout = 0x166;     // u8: the RC measurement (get_rc_dout)
inline constexpr std::size_t rc_select = 0x2A5;   // u8: 0 = the 190/410 divisors for all four
inline constexpr std::uint32_t rc_done = 0x80'0000;  // phy_param flags: RC calibration done

/// The block 103 values from the measurement: x = measurement + 56, value = 82 x / divisor - 8,
/// limited to 2..63. libphy divides two of them as doubles (260.0 and 197.6): for x in 56..311,
/// 82 x / 260.0 and 820 x / 1976 are never within the rounding error of an integer, so integer
/// division gives the same (static_assert below).
constexpr std::uint8_t code(int scaled, int divisor) {
    return static_cast<std::uint8_t>(std::clamp(scaled / divisor - 8, 2, 63));
}
constexpr int scaled(std::uint8_t measurement) { return 82 * (measurement + 56); }
constexpr int code_197_6(int s) { return s * 10 / 1976; }

consteval bool doubles_match() {
    for (int m = 0; m < 256; ++m) {
        const int s = scaled(static_cast<std::uint8_t>(m));
        if (static_cast<int>(static_cast<double>(s) / 260.0 - 8.0) != s / 260 - 8 ||
            static_cast<int>(static_cast<double>(s) / 197.6 - 8.0) != code_197_6(s) - 8) {
            return false;
        }
    }
    return true;
}
static_assert(doubles_match());
static_assert(code(scaled(0), 190) == 16 && code(scaled(255), 155) == 63 && code(scaled(0), 410) == 3);
}  // namespace

extern "C" {

/// The RC measurement (block 106 register 5 bits 0..5) at the setting `mode` (1: 7, 2: 6, else
/// 11 into block 106 register 4 bits 4..7), with block 106 register 2 bits 5..6 = 2, register 6
/// bits 0..4 = 2, block 97 register 8 bit 2 and block 106 register 4 bit 0 on during it, and a
/// start pulse on register 4 bit 3 100 us before the reading.
std::uint8_t get_rc_dout(std::uint8_t mode) noexcept {
    rom::i2c_write_mask(106, 0, 2, 6, 5, 2);
    rom::i2c_write_mask(106, 0, 6, 4, 0, 2);
    rom::i2c_write_mask(106, 0, 4, 7, 4, mode == 1 ? 7 : mode == 2 ? 6 : 11);
    rom::i2c_write_mask(97, 0, 8, 2, 2, 1);
    rom::i2c_write_mask(106, 0, 4, 0, 0, 1);
    rom::i2c_write_mask(106, 0, 4, 3, 3, 0);
    rom::i2c_write_mask(106, 0, 4, 3, 3, 1);
    ets_delay_us(100);
    const auto dout = static_cast<std::uint8_t>(rom::i2c_read_mask(106, 0, 5, 5, 0));
    rom::i2c_write_mask(97, 0, 8, 2, 2, 0);
    rom::i2c_write_mask(106, 0, 4, 0, 0, 0);
    return dout;
}

/// Once (phy_param flags bit 23): the RC measurement at the crystal's setting (phy_param 0x0F3)
/// into 0x166 and the eight block 103 init values from it (0x167..0x16E, phy_i2c_init2): divisors
/// 190, 190 or 155, 410, 410 or 355 (phy_param 0x2A5), then 260, 312, 197.6, 312.
void rc_cal() noexcept {
    if ((pp::get<std::uint32_t>(pp::flags) & rc_done) != 0) {
        return;
    }
    const bool select = phy_param[rc_select] != 0;
    const auto measurement = get_rc_dout(phy_param[pp::xtal_code]);
    phy_param[rc_dout] = measurement;
    const int s = scaled(measurement);
    const std::array<std::uint8_t, 8> values = {
        code(s, 190), code(s, select ? 155 : 190), code(s, 410), code(s, select ? 355 : 410),
        code(s, 260), code(s, 312), static_cast<std::uint8_t>(std::clamp(code_197_6(s) - 8, 2, 63)), code(s, 312)};
    for (std::size_t i = 0; i < values.size(); ++i) {
        phy_param[pp::bbtop_init + i] = values[i];
    }
    pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | rc_done);
}

}  // extern "C"
