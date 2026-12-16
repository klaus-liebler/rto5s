// SPDX-License-Identifier: MIT
//
// The PHY's power detector and the pbus modes of the TX calibrations in rto5s's own code
// (docs/esp32s3-wifi-open.md, phase 4; facts in docs/esp32s3-wifi-hw/phy.md, "Power detector").
// They replace libphy's functions of the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
void pwdet_tone_start() noexcept;
void stop_tx_tone(int path) noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

/// The SAR ADC's eight result words (rom_read_sar_dout: 13 bits each); word 1 is the power
/// detector's.
std::uint16_t read_sar() noexcept {
    std::array<std::uint16_t, 8> dout;
    rom::fn<void(std::uint16_t*)>(Fn::read_sar_dout)(dout.data());
    return dout[1];
}
}  // namespace

extern "C" {

/// The power detector's mean over `n` tone measurements.
std::uint16_t get_tone_sar_dout(std::uint8_t n) noexcept {
    std::uint32_t sum = 0;
    for (std::uint8_t i = 0; i < n; ++i) {
        pwdet_tone_start();
        sum += read_sar();
    }
    return static_cast<std::uint16_t>(sum / n);
}

/// The detector reading `dout` + 50 and the reference (phy_param 0x0DC) above the detector's zero
/// (phy_param 0x0DA), each 0 if below. Returns the reference's.
std::int16_t get_sar_sig_ref(std::uint16_t dout, std::int16_t* signal, std::int16_t* reference) noexcept {
    const auto value = static_cast<std::uint16_t>(dout + 50);
    const auto zero = pp::get<std::uint16_t>(pp::sar_zero);
    const auto ref = pp::get<std::uint16_t>(pp::sar_reference);
    *signal = value < zero ? std::int16_t{0} : static_cast<std::int16_t>(value - zero);
    *reference = ref < zero ? std::int16_t{0} : static_cast<std::int16_t>(ref - zero);
    return *reference;
}

int get_fm_sar_dout(std::int16_t* signal, std::int16_t* reference) noexcept {
    get_sar_sig_ref(get_tone_sar_dout(2), signal, reference);
    return 0;
}

/// The tone's linear power: twice signal * 1024 / reference, summed.
std::int16_t txtone_linear_pwr() noexcept {
    std::int16_t power = 0;
    for (int i = 0; i < 2; ++i) {
        std::int16_t signal;
        std::int16_t reference;
        get_sar_sig_ref(get_tone_sar_dout(2), &signal, &reference);
        if (reference == 0) {
            reference = 1;
        }
        power = static_cast<std::int16_t>(power + (signal << 10) / reference);
    }
    return power;
}

/// The tone's power in dB (ROM linear_to_db) relative to the reference, plus `offset`.
std::int16_t get_power_db(std::uint16_t offset) noexcept {
    std::int16_t signal;
    std::int16_t reference;
    get_fm_sar_dout(&signal, &reference);
    const auto db = rom::fn<int(int, int)>(Fn::linear_to_db);
    const int s = db(signal, 3);
    const int r = db(reference, 3);
    return static_cast<std::int16_t>(offset + s - r);
}

/// One SAR2 measurement of the peak detector.
std::uint16_t ram_read_sar2_code() noexcept {
    rom::fn<void()>(Fn::pkdet_vol_start)();
    return read_sar();
}

/// The pbus back in work mode after a TX calibration: tone off, TX clock off, RX on.
void txcal_work_mode() noexcept {
    stop_tx_tone(1);
    rom::fn<void(unsigned)>(Fn::set_txclk_en)(0);
    rom::fn<void(unsigned)>(Fn::pbus_xpd_rx_on)(0);
    rom::fn<void()>(Fn::pbus_workmode)();
}

/// The pbus in debug mode for a TX calibration: TX clock on, TX on at the reference gain step
/// (phy_param 0x20C), its DC correction (phy_param 0x124 + 8 * the gain's index), power detector on.
void txcal_debuge_mode() noexcept {
    const auto step = pp::get<std::uint8_t>(pp::tx_gain_reference);
    const auto code = pp::get<std::uint8_t>(pp::tx_gain_code + step);
    const auto word = pp::get<std::uint16_t>(pp::tx_gain_word + 2 * step);
    rom::fn<void(unsigned)>(Fn::set_txclk_en)(1);
    rom::fn<void()>(Fn::pbus_debugmode)();
    rom::fn<void(unsigned, unsigned)>(Fn::pbus_xpd_tx_on)(code, word);
    const auto index = static_cast<std::uint16_t>(rom::fn<unsigned(unsigned)>(Fn::txbbgain_to_index)(word));
    rom::fn<void(std::uint8_t*)>(Fn::pbus_set_dco)(phy_param + pp::txdc_table + 8 * index);
    rom::fn<void()>(Fn::en_pwdet)();
}

/// FE 0x0E0..0x0F4 (the pbus registers) into phy_param 0x2AC..0x2C0.
void save_pbus_reg() noexcept {
    for (std::size_t i = 0; i < 6; ++i) {
        pp::put<std::uint32_t>(pp::pbus_saved + 4 * i, *reinterpret_cast<volatile std::uint32_t*>(0x6000'60E0 + 4 * i));
    }
}

}  // extern "C"
