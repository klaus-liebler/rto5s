// SPDX-License-Identifier: MIT
//
// RF PLL and channel-frequency helpers in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4;
// facts in docs/esp32s3-wifi-hw/phy.md). They replace libphy's functions of the same name
// (port/esp32s3/wifi/phy/replaced.txt).
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_format.hpp"

extern "C" void ets_delay_us(std::uint32_t us);

namespace {
/// The analog I2C master (regi2c), ESP-IDF regi2c_defs.h: DR_REG base 0x6000E000.
inline constexpr std::uintptr_t i2c_mst = 0x6000'E000;
volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace

extern "C" {

/// The RF PLL's divider words for `mhz` (+ `offset_khz`) with the crystal `xtal_code`.
void rfpll_set_freq(std::uint32_t mhz, std::uint8_t xtal_code, std::int16_t offset_khz, std::uint8_t* out) noexcept {
    const auto d = rtos::port::esp32s3::wifi::phy_format::rfpll_divider(mhz, xtal_code, offset_khz);
    out[0] = d[0];
    out[1] = d[1];
    out[2] = d[2];
}

/// Writes the three words of the frequency table entry `index` into the hardware's frequency
/// memory: per word, the address (index * 3 + word) into bits 0..7 of 0x0C4, the word into 0x148,
/// then a pulse on 0x0C4 bit 9 (write strobe).
void wr_rf_freq_mem(std::uint8_t index, const std::uint32_t* words) noexcept {
    const std::uint8_t base = static_cast<std::uint8_t>(index * 3);
    for (std::uint8_t i = 0; i < 3; ++i) {
        const std::uint32_t ctrl = reg(i2c_mst + 0x0C4);
        const std::uint32_t w = words[i];
        reg(i2c_mst + 0x0C4) = (ctrl & 0xFFFF'FF00u) | static_cast<std::uint8_t>(base + i);
        reg(i2c_mst + 0x148) = w;
        reg(i2c_mst + 0x0C4) = reg(i2c_mst + 0x0C4) | (1u << 9);
        reg(i2c_mst + 0x0C4) = reg(i2c_mst + 0x0C4) & ~(1u << 9);
    }
}

/// Waits while the hardware frequency sequencer is busy (0x168 bit 31); if it was, another 50 us.
void wait_hw_freq_busy() noexcept {
    bool waited = false;
    while ((reg(i2c_mst + 0x168) & 0x8000'0000u) != 0) {
        waited = true;
    }
    if (waited) {
        ets_delay_us(50);
    }
}

/// No PLL voltage calibration on the S3: libphy's version returns 0 without touching anything.
std::uint32_t ram_pll_vol_cal() noexcept { return 0; }

}  // extern "C"
