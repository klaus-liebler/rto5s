// SPDX-License-Identifier: MIT
//
// The channel change of the ESP32-S3's PHY in rto5s's own code (docs/esp32s3-wifi-open.md,
// phase 4; facts in docs/esp32s3-wifi-hw/phy.md, "Channel change"). It replaces libphy's
// functions of the same name (port/esp32s3/wifi/phy/replaced.txt); the RF PLL capacitor
// calibration, the RX gain memory, the frequency sequencer and the TX gain stay libphy's and
// the ROM's for now.
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
void ets_delay_us(std::uint32_t us);
int phy_printf(const char* format, ...);
void force_txrx_off(std::uint8_t on) noexcept;
void rfpll_set_freq(std::uint32_t mhz, std::uint8_t xtal_code, std::int16_t offset_khz, std::uint8_t* out) noexcept;
std::uint32_t rfpll_cap_init_cal() noexcept;
void set_chan_freq_sw_start(unsigned index, int offset_khz, unsigned xtal_code);
void wr_rx_gain_mem(unsigned first, unsigned count, const std::uint8_t* entries, void* table_b, void* table_c,
                    void* table_a, unsigned last, unsigned flags);
void chan14_mic_cfg(unsigned on);
void phy_11p_set(unsigned on, unsigned mode);
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

/// The RF PLL's analog registers: I2C blocks 0x62 (control) and 0x63 (sigma-delta modulator).
inline constexpr unsigned pll = 0x62;
inline constexpr unsigned sdm = 0x63;
}  // namespace

extern "C" {

/// Loads the divider bytes into the PLL's sigma-delta modulator: register 0 = 7, registers 3, 4, 5
/// = the bytes, register 0 = 23.
void write_rfpll_sdm(const std::uint8_t* divider) noexcept {
    rom::i2c_write(sdm, 1, 0, 7);
    rom::i2c_write(sdm, 1, 3, divider[0]);
    rom::i2c_write(sdm, 1, 4, divider[1]);
    rom::i2c_write(sdm, 1, 5, divider[2]);
    rom::i2c_write(sdm, 1, 0, 23);
}

/// Restarts the PLL calibration: register 0 bit 6 on, bit 5 pulsed low, bit 6 off.
void restart_cal() noexcept {
    rom::i2c_write_mask(pll, 1, 0, 6, 6, 1);
    rom::i2c_write_mask(pll, 1, 0, 5, 5, 0);
    rom::i2c_write_mask(pll, 1, 0, 5, 5, 1);
    rom::i2c_write_mask(pll, 1, 0, 6, 6, 0);
}

/// Waits for the PLL calibration's end (register 7 bit 1), polling every 20 us, at most 100 times
/// (2 ms); reports a timeout.
void wait_rfpll_cal_end() noexcept {
    for (unsigned i = 0; i < 100; ++i) {
        ets_delay_us(20);
        if (rom::i2c_read_mask(pll, 1, 7, 1, 1) != 0) {
            return;
        }
        if (i == 99) {
            phy_printf("phy: RF PLL calibration did not end within 2 ms\n");
        }
    }
}

/// Tunes the RF PLL to `mhz` + `offset_khz`: register 11 bit 6 off, divider, calibration, 5 us,
/// capacitor calibration. `scratch` receives the three divider bytes.
void set_rfpll_freq(std::uint8_t xtal_code, std::uint16_t mhz, std::int16_t offset_khz, std::uint8_t* scratch) noexcept {
    rom::i2c_write_mask(pll, 1, 11, 6, 6, 0);
    rfpll_set_freq(mhz, xtal_code, offset_khz, scratch);
    write_rfpll_sdm(scratch);
    restart_cal();
    wait_rfpll_cal_end();
    ets_delay_us(5);
    rfpll_cap_init_cal();
}

void set_rf_freq_offset(std::uint8_t xtal_code, std::uint16_t mhz, std::int16_t offset_khz) noexcept {
    std::uint8_t divider[16];
    set_rfpll_freq(xtal_code, mhz, offset_khz, divider);
}

/// Tunes to `mhz` + `offset_khz` with the crystal of phy_param.
void phy_set_freq(std::uint16_t mhz, std::int16_t offset_khz) noexcept {
    std::uint8_t divider[16];
    set_rfpll_freq(pp::get<std::uint8_t>(pp::xtal_code), mhz, offset_khz, divider);
}

/// The PLL for `channel`: through the hardware frequency sequencer once its memory is filled
/// (phy_param flags bit 5), else computed. Returns the frequency in MHz.
int set_channel_rfpll_freq(std::int8_t channel, std::uint8_t xtal_code, std::int16_t offset_khz) noexcept {
    const int mhz = rom::fn<int(int)>(Fn::chan_to_freq)(channel);
    if ((pp::get<std::uint32_t>(pp::flags) & (1u << 5)) != 0) {
        set_chan_freq_sw_start(static_cast<std::uint8_t>(mhz - 2400), offset_khz, xtal_code);
    } else {
        set_rf_freq_offset(xtal_code, static_cast<std::uint16_t>(mhz), offset_khz);
    }
    return mhz;
}

/// Per-channel settings: the RX gain memory, the ROM's channel registers, the TX gain.
void chip_v7_set_chan_misc(std::uint8_t channel) noexcept {
    std::uint8_t entry[4] = {pp::get<std::uint8_t>(pp::rx_gain_entry)};
    wr_rx_gain_mem(0, 1, entry, phy_param + pp::rx_gain_table_b, phy_param + pp::rx_gain_table_c,
                   phy_param + pp::rx_gain_table_a, static_cast<std::uint8_t>(pp::get<std::uint8_t>(pp::rx_gain_last) + 1),
                   0);
    rom::fn<void(unsigned)>(Fn::set_chan_reg)(1);
    rom::fn<void(unsigned, unsigned)>(Fn::wifi_set_tx_gain)(channel, 0);
}

/// Changes to `channel` with the secondary channel `secondary` (0, or +1/-1 for 40 MHz), inside
/// the PHY's critical section: AGC 0x130 bit 12 set if the channel changes; state into phy_param;
/// AGC off, TX/RX forced off; PLL, 40 MHz mode, per-channel settings, channel 14's mask and
/// 802.11p if enabled; TX/RX released, AGC on.
void chip_v7_set_chan(std::int8_t channel, std::int8_t secondary) noexcept {
    const unsigned key = rom::fn<unsigned()>(Fn::enter_critical_phy)();
    const auto offset = pp::get<std::int16_t>(pp::freq_offset_khz);
    if (pp::get<std::int8_t>(pp::channel) != channel) {
        auto& agc_130 = *reinterpret_cast<volatile std::uint32_t*>(0x6001'C130);
        agc_130 = agc_130 | (1u << 12);
    }
    pp::put<std::int8_t>(pp::secondary, secondary);
    pp::put<std::int8_t>(pp::channel, channel);
    pp::put<std::uint8_t>(pp::ht40, secondary != 0 ? 1 : 0);
    pp::put<std::uint8_t>(pp::channel_set, 1);
    rom::fn<void()>(Fn::disable_wifi_agc)();
    force_txrx_off(1);
    set_channel_rfpll_freq(channel, pp::get<std::uint8_t>(pp::xtal_code), offset);
    rom::fn<void(int)>(Fn::bb_bss_cbw40)(secondary);
    chip_v7_set_chan_misc(static_cast<std::uint8_t>(channel));
    if (pp::get<std::uint8_t>(pp::chan14_mic) != 0) {
        chan14_mic_cfg(channel == 14 ? 1 : 0);
    }
    if (pp::get<std::uint8_t>(pp::p11_enable) != 0) {
        phy_11p_set(pp::get<std::uint8_t>(pp::p11_enable), pp::get<std::uint8_t>(pp::p11_mode));
    }
    force_txrx_off(0);
    rom::fn<void()>(Fn::enable_wifi_agc)();
    rom::fn<void(unsigned)>(Fn::exit_critical_phy)(key);
}

/// Changes to the channel of `mhz` with the secondary channel `secondary`.
int set_chanfreq(std::uint16_t mhz, std::int8_t secondary) noexcept {
    const auto channel = static_cast<std::int8_t>(rom::fn<unsigned(unsigned)>(Fn::mhz2ieee)(mhz));
    chip_v7_set_chan(channel, secondary);
    return 0;
}

}  // extern "C"
