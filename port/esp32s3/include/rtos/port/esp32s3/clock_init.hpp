// SPDX-License-Identifier: EUPL-1.2
//
// ESP32-S3 clock tree at run time: applies a ClockTree (clock.hpp) the way ESP-IDF v6.0 does
// (esp_hw_support/port/esp32s3: rtc_clk_init.c rtc_clk_init, rtc_init.c LDO set-up, rtc_clk.c
// rtc_clk_cpu_freq_set_config / rtc_clk_bbpll_configure / rtc_clk_cpu_freq_to_pll_mhz):
//
//   1. CPU to XTAL (divider 1 first), core voltage for "not 240 MHz", all LDO slaves on
//   2. analog configuration bus: every block off, the BBPLL's on
//   3. BBPLL powered (RTC_CNTL_OPTIONS0), frequency selected, configured and calibrated
//   4. (240 MHz) core voltage up, 40 us
//   5. LDO slaves for the speed, then CPU period and source switched to the PLL
//
// The analog registers are written through the ROM's rom_i2c_writeReg(_Mask) (the linker script
// provides their addresses). The waits run on CCOUNT while the CPU is on the 40 MHz crystal.
// Call it once, before the scheduler starts, with interrupts off.
#pragma once

#include <cstdint>

#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/xtensa/core.hpp"

extern "C" {
// ESP32-S3 ROM (esp32s3.rom.ld): the analog configuration bus, and the ROM's own tick rate
// (ets_delay_us and the ROM's UART code use it).
void rom_i2c_writeReg(std::uint8_t block, std::uint8_t host_id, std::uint8_t reg, std::uint8_t data);
void rom_i2c_writeReg_Mask(std::uint8_t block, std::uint8_t host_id, std::uint8_t reg, std::uint8_t msb,
                           std::uint8_t lsb, std::uint8_t data);
void ets_update_cpu_frequency(std::uint32_t ticks_per_us);
}

namespace rtos::port::esp32s3::clock {

namespace detail {

inline void write(regi2c::Field f, std::uint8_t value) noexcept {
    if (f.msb == 7 && f.lsb == 0) {
        rom_i2c_writeReg(f.block, f.host_id, f.reg, value);
    } else {
        rom_i2c_writeReg_Mask(f.block, f.host_id, f.reg, f.msb, f.lsb, value);
    }
}

/// Busy wait while the CPU runs from the crystal (40 cycles per microsecond).
inline void delay_us_on_xtal(std::uint32_t us) noexcept {
    const std::uint32_t start = xtensa::read_ccount();
    while (xtensa::read_ccount() - start < us * xtal_mhz) {
    }
}

inline void set_field(std::uintptr_t address, std::uint32_t mask, std::uint32_t value) noexcept {
    auto& r = *reinterpret_cast<volatile std::uint32_t*>(address);
    r = (r & ~mask) | (value & mask);
}

inline std::uint32_t read(std::uintptr_t address) noexcept {
    return *reinterpret_cast<volatile std::uint32_t*>(address);
}

inline void set_core_voltage(std::uint32_t dig, std::uint32_t rtc) noexcept {
    write(regi2c::dig_reg_ext_rtc_dreg, static_cast<std::uint8_t>(rtc));
    write(regi2c::dig_reg_ext_dig_dreg, static_cast<std::uint8_t>(dig));
}

inline void set_ldo_slaves(std::uint32_t slave_pd) noexcept {
    set_field(rtc_reg::date, rtc_reg::slave_pd_mask, slave_pd << rtc_reg::slave_pd_shift);
}

inline void cpu_to_xtal(std::uint32_t pre_div_cnt) noexcept {
    using namespace system_reg;
    set_field(sysclk_conf, pre_div_cnt_mask, 0);  // divider 1 first (rtc_clk_cpu_freq_to_xtal)
    set_field(sysclk_conf, pre_div_cnt_mask, pre_div_cnt);
    set_field(sysclk_conf, soc_clk_sel_mask, soc_clk_xtal << soc_clk_sel_shift);
}

}  // namespace detail

/// The core voltage settings this chip's calibration fuses ask for.
[[nodiscard]] inline CoreVoltage chip_core_voltage() noexcept {
    return core_voltage(decode_pvt_fuses(detail::read(efuse_reg::rd_mac_spi_sys_3), detail::read(efuse_reg::rd_mac_spi_sys_4),
                                         detail::read(efuse_reg::rd_mac_spi_sys_5),
                                         detail::read(efuse_reg::rd_sys_part1_data4)));
}

template <ClockTree T>
void configure() noexcept {
    constexpr ClockRegisters regs = checked_clock_registers<T>();
    const CoreVoltage voltage = chip_core_voltage();

    // 1. from whatever the ROM left (PLL or XTAL) to the crystal; the voltage may come down
    detail::cpu_to_xtal(0);
    ets_update_cpu_frequency(xtal_mhz);
    detail::set_core_voltage(voltage.dig_non_240, voltage.rtc_non_240);
    detail::delay_us_on_xtal(40);
    detail::set_ldo_slaves(rtc_reg::default_ldo_slave);

    if constexpr (T.source == Source::Xtal) {
        detail::cpu_to_xtal(regs.pre_div_cnt);
        ets_update_cpu_frequency(T.cpu_mhz);
        return;
    } else {
        // 2. analog bus: reset (every block off), BBPLL on
        detail::set_field(regi2c::ana_config, regi2c::ana_config_all, regi2c::ana_config_all);
        detail::set_field(regi2c::ana_config, regi2c::ana_i2c_bbpll, 0);

        // 3. BBPLL: power, frequency, analog configuration, calibration
        detail::set_field(rtc_reg::options0, rtc_reg::bb_i2c_force_pd | rtc_reg::bbpll_i2c_force_pd | rtc_reg::bbpll_force_pd, 0);
        detail::set_field(system_reg::cpu_per_conf, system_reg::pll_freq_sel, regs.pll_480 ? system_reg::pll_freq_sel : 0);
        detail::set_field(regi2c::i2c_mst_ana_conf0, regi2c::bbpll_stop_force_high | regi2c::bbpll_stop_force_low,
                          regi2c::bbpll_stop_force_low);
        constexpr BbpllConfig pll = bbpll_config(T.pll_mhz);
        detail::write(regi2c::bbpll_mode_hf, pll.mode_hf);
        detail::write(regi2c::bbpll_oc_ref_div, pll.ref_div);
        detail::write(regi2c::bbpll_oc_div_7_0, pll.div_7_0);
        detail::write(regi2c::bbpll_oc_dr1, pll.dr1);
        detail::write(regi2c::bbpll_oc_dr3, pll.dr3);
        detail::write(regi2c::bbpll_oc_dcur, pll.dcur);
        detail::write(regi2c::bbpll_oc_vco_dbias, pll.vco_dbias);
        while ((detail::read(regi2c::i2c_mst_ana_conf0) & regi2c::bbpll_cal_done) == 0) {
        }
        detail::delay_us_on_xtal(10);
        detail::set_field(regi2c::i2c_mst_ana_conf0, regi2c::bbpll_stop_force_high | regi2c::bbpll_stop_force_low,
                          regi2c::bbpll_stop_force_high);

        // 4. 240 MHz needs the higher core voltage before the switch
        if constexpr (T.cpu_mhz == 240) {
            detail::set_core_voltage(voltage.dig_240, voltage.rtc_240);
            detail::delay_us_on_xtal(40);
        }
        // 5. LDO slaves, then the switch
        detail::set_ldo_slaves(regs.ldo_slave_pd);
        detail::set_field(system_reg::cpu_per_conf, system_reg::cpuperiod_sel_mask, regs.cpuperiod_sel);
        detail::set_field(system_reg::sysclk_conf, system_reg::pre_div_cnt_mask, 0);
        detail::set_field(system_reg::sysclk_conf, system_reg::soc_clk_sel_mask,
                          system_reg::soc_clk_pll << system_reg::soc_clk_sel_shift);
        ets_update_cpu_frequency(T.cpu_mhz);
    }
}

}  // namespace rtos::port::esp32s3::clock
