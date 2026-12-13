// SPDX-License-Identifier: EUPL-1.2
//
// ESP32-S3 clock tree: XTAL (40 MHz) -> BBPLL (480 or 320 MHz) -> CPU_CLK (80/160/240 MHz) and
// APB_CLK (80 MHz from the PLL, otherwise = CPU_CLK). The configuration is a template argument
// (ClockTree); every register field and analog setting is computed and checked at compile time.
// Only the core voltage for 240 MHz is a run-time value: it is calibrated per chip (eFuse block 1,
// "PVT"), and pvt_dbias() turns those fuses into the LDO settings.
//
// Sources (hardware facts are never from memory):
//   register fields   ESP-IDF v6.0 components/soc/esp32s3/register/soc/{system,rtc_cntl,efuse}_reg.h
//   analog (regi2c)   components/soc/esp32s3/include/soc/regi2c_{bbpll,dig_reg,defs}.h
//   sequence, values  components/esp_hw_support/port/esp32s3/rtc_clk.c, rtc_init.c, rtc.h and
//                     components/esp_hal_clock/esp32s3/include/hal/clk_tree_ll.h (Apache-2.0)
//   XTAL              Kconfig.xtal: the ESP32-S3 supports only a 40 MHz crystal
#pragma once

#include <cstdint>

namespace rtos::port::esp32s3::clock {

enum class Source : std::uint8_t { Xtal, Pll };

inline constexpr std::uint32_t xtal_mhz = 40;

struct ClockTree {
    Source source = Source::Pll;
    std::uint32_t pll_mhz = 480;  ///< BBPLL: 480 or 320 (PLL source only)
    std::uint32_t cpu_mhz = 240;  ///< PLL: 80, 160 or 240 (240 needs the 480 MHz PLL); XTAL: 40 / n

    [[nodiscard]] constexpr bool valid() const noexcept {
        if (source == Source::Xtal) {
            return cpu_mhz != 0 && xtal_mhz % cpu_mhz == 0 && xtal_mhz / cpu_mhz <= 1024;  // PRE_DIV_CNT: 10 bits
        }
        return (pll_mhz == 480 || pll_mhz == 320) &&
               (cpu_mhz == 80 || cpu_mhz == 160 || (cpu_mhz == 240 && pll_mhz == 480));
    }
    [[nodiscard]] constexpr std::uint32_t cpu_hz() const noexcept { return cpu_mhz * 1'000'000; }
    /// APB_CLK: 80 MHz whenever the CPU runs from the PLL, else the CPU clock.
    [[nodiscard]] constexpr std::uint32_t apb_hz() const noexcept {
        return source == Source::Pll ? 80'000'000 : cpu_hz();
    }
};

// ---- SYSTEM registers (system_reg.h) ----------------------------------------------------------------
namespace system_reg {
inline constexpr std::uintptr_t cpu_per_conf = 0x600C'0010;  // CPUPERIOD_SEL [1:0], PLL_FREQ_SEL [2]
inline constexpr std::uintptr_t sysclk_conf = 0x600C'0060;   // PRE_DIV_CNT [9:0], SOC_CLK_SEL [11:10]
inline constexpr std::uint32_t cpuperiod_sel_mask = 0x3u, pll_freq_sel = 1u << 2;
inline constexpr std::uint32_t pre_div_cnt_mask = 0x3FFu, soc_clk_sel_shift = 10, soc_clk_sel_mask = 0x3u << 10;
inline constexpr std::uint32_t soc_clk_xtal = 0, soc_clk_pll = 1;
}  // namespace system_reg

// ---- RTC_CNTL (rtc_cntl_reg.h) ----------------------------------------------------------------------
namespace rtc_reg {
inline constexpr std::uintptr_t options0 = 0x6000'8000;
inline constexpr std::uint32_t bb_i2c_force_pd = 1u << 6, bbpll_i2c_force_pd = 1u << 8, bbpll_force_pd = 1u << 10;
inline constexpr std::uintptr_t date = 0x6000'81FC;  // LDO slaves: SLAVE_PD [18:13]
inline constexpr std::uint32_t slave_pd_shift = 13, slave_pd_mask = 0x3Fu << 13;
inline constexpr std::uint32_t default_ldo_slave = 0x7;  // rtc.h DEFAULT_LDO_SLAVE
}  // namespace rtc_reg

// ---- analog configuration bus (regi2c_defs.h) --------------------------------------------------------
namespace regi2c {
inline constexpr std::uintptr_t i2c_mst_ana_conf0 = 0x6000'E040;
inline constexpr std::uint32_t bbpll_stop_force_high = 1u << 2, bbpll_stop_force_low = 1u << 3, bbpll_cal_done = 1u << 24;
inline constexpr std::uintptr_t ana_config = 0x6000'E044;
inline constexpr std::uint32_t ana_config_all = 0x3FFu << 8;  // every analog block's bus disabled (reset)
inline constexpr std::uint32_t ana_i2c_bbpll = 1u << 17;      // cleared: the BBPLL's bus enabled

/// A register (or a field msb..lsb of it) on the analog bus: the ROM's rom_i2c_writeReg(_Mask).
struct Field {
    std::uint8_t block, host_id, reg, msb, lsb;
};
// regi2c_bbpll.h (block I2C_BBPLL 0x66, host 1)
inline constexpr Field bbpll_mode_hf{0x66, 1, 4, 7, 0};  // whole register (REGI2C_WRITE)
inline constexpr Field bbpll_oc_ref_div{0x66, 1, 2, 7, 0};
inline constexpr Field bbpll_oc_div_7_0{0x66, 1, 3, 7, 0};
inline constexpr Field bbpll_oc_dr1{0x66, 1, 5, 2, 0};
inline constexpr Field bbpll_oc_dr3{0x66, 1, 5, 6, 4};
inline constexpr Field bbpll_oc_dcur{0x66, 1, 6, 7, 0};
inline constexpr Field bbpll_oc_vco_dbias{0x66, 1, 9, 1, 0};
inline constexpr unsigned bbpll_oc_dchgp_lsb = 4, bbpll_oc_dhref_sel_lsb = 4, bbpll_oc_dlref_sel_lsb = 6;
// regi2c_dig_reg.h (block I2C_DIG_REG 0x6D, host 1): the core LDOs
inline constexpr Field dig_reg_ext_rtc_dreg{0x6D, 1, 4, 4, 0};
inline constexpr Field dig_reg_ext_dig_dreg{0x6D, 1, 6, 4, 0};
}  // namespace regi2c

/// The BBPLL's analog settings for a frequency (clk_tree_ll.h clk_ll_bbpll_set_config, XTAL 40 MHz).
struct BbpllConfig {
    std::uint8_t mode_hf, ref_div, div_7_0, dr1, dr3, dcur, vco_dbias;
};

[[nodiscard]] constexpr BbpllConfig bbpll_config(std::uint32_t pll_mhz) noexcept {
    using namespace regi2c;
    const bool f480 = pll_mhz == 480;
    constexpr std::uint8_t div_ref = 0, dr1 = 0, dr3 = 0, dchgp = 5, dcur = 3, dbias = 3;
    return {static_cast<std::uint8_t>(f480 ? 0x6B : 0x69),
            static_cast<std::uint8_t>(dchgp << bbpll_oc_dchgp_lsb | div_ref),
            static_cast<std::uint8_t>(f480 ? 8 : 4),
            dr1,
            dr3,
            static_cast<std::uint8_t>(1u << bbpll_oc_dlref_sel_lsb | 3u << bbpll_oc_dhref_sel_lsb | dcur),
            dbias};
}

/// The SYSTEM register fields of a configuration.
struct ClockRegisters {
    std::uint32_t soc_clk_sel;    ///< SYSCLK_CONF.SOC_CLK_SEL
    std::uint32_t pre_div_cnt;    ///< SYSCLK_CONF.PRE_DIV_CNT (XTAL path: divider - 1)
    std::uint32_t cpuperiod_sel;  ///< CPU_PER_CONF.CPUPERIOD_SEL (PLL path: 0 = 80, 1 = 160, 2 = 240 MHz)
    bool pll_480;                 ///< CPU_PER_CONF.PLL_FREQ_SEL
    std::uint32_t ldo_slave_pd;   ///< RTC_CNTL_DATE.SLAVE_PD: DEFAULT_LDO_SLAVE >> (cpu MHz / 80)
};

[[nodiscard]] constexpr ClockRegisters clock_registers(const ClockTree& t) noexcept {
    if (t.source == Source::Xtal) {
        return {system_reg::soc_clk_xtal, xtal_mhz / t.cpu_mhz - 1, 0, true, rtc_reg::default_ldo_slave};
    }
    return {system_reg::soc_clk_pll, 0, t.cpu_mhz / 80 - 1, t.pll_mhz == 480, rtc_reg::default_ldo_slave >> (t.cpu_mhz / 80)};
}

template <ClockTree T>
consteval ClockRegisters checked_clock_registers() {
    static_assert(T.valid(), "invalid ESP32-S3 clock tree: PLL 480/320 MHz -> CPU 80/160/240 (240 only from 480), "
                             "or XTAL 40 MHz / n");
    return clock_registers(T);
}

// ---- core voltage (rtc_init.c rtc_set_stored_dbias, get_*_dbias_by_efuse) ----------------------------

/// The eFuse block-1 calibration fields, raw (efuse_reg.h: RD_MAC_SPI_SYS_3..5, RD_SYS_PART1_DATA4).
struct PvtFuses {
    std::uint32_t blk_version_major = 0;  ///< RD_SYS_PART1_DATA4 [1:0]
    std::uint32_t blk_version_minor = 0;  ///< RD_MAC_SPI_SYS_3 [26:24]
    std::uint32_t k_rtc_ldo = 0;          ///< 7 bits, sign-magnitude (bit 6 = sign)
    std::uint32_t k_dig_ldo = 0;          ///< 7 bits, sign-magnitude
    std::uint32_t v_rtc_dbias20 = 0;      ///< 8 bits, sign-magnitude (bit 7 = sign)
    std::uint32_t v_dig_dbias20 = 0;      ///< 8 bits, sign-magnitude
    std::uint32_t dig_dbias_hvt = 0;      ///< 5 bits; 0 = not calibrated
};

/// The eFuse read registers holding them (efuse_reg.h, base 0x6000_7000).
namespace efuse_reg {
inline constexpr std::uintptr_t rd_mac_spi_sys_3 = 0x6000'7050;
inline constexpr std::uintptr_t rd_mac_spi_sys_4 = 0x6000'7054;
inline constexpr std::uintptr_t rd_mac_spi_sys_5 = 0x6000'7058;
inline constexpr std::uintptr_t rd_sys_part1_data4 = 0x6000'706C;
}  // namespace efuse_reg

/// The fields from the raw register values (efuse_ll.h; V_RTC_DBIAS20 is split over SYS_4 [31:27]
/// and SYS_5 [2:0]).
[[nodiscard]] constexpr PvtFuses decode_pvt_fuses(std::uint32_t sys3, std::uint32_t sys4, std::uint32_t sys5,
                                                  std::uint32_t part1_data4) noexcept {
    return {.blk_version_major = part1_data4 & 0x3u,
            .blk_version_minor = (sys3 >> 24) & 0x7u,
            .k_rtc_ldo = (sys4 >> 13) & 0x7Fu,
            .k_dig_ldo = (sys4 >> 20) & 0x7Fu,
            .v_rtc_dbias20 = ((sys5 & 0x7u) << 5) + (sys4 >> 27),
            .v_dig_dbias20 = (sys5 >> 3) & 0xFFu,
            .dig_dbias_hvt = (sys5 >> 11) & 0x1Fu};
}

/// LDO settings (I2C_DIG_REG EXT_RTC_DREG / EXT_DIG_DREG) for 240 MHz and for the other speeds.
struct CoreVoltage {
    std::uint32_t dig_240, rtc_240, dig_non_240, rtc_non_240;
    friend constexpr bool operator==(const CoreVoltage&, const CoreVoltage&) = default;
};

/// Without (valid) calibration fuses: rtc_init.c's defaults.
inline constexpr CoreVoltage default_core_voltage{28, 28, 27, 27};

namespace pvt_detail {
inline constexpr std::int32_t k_rtc_mid_mul10000 = 198, k_dig_mid_mul10000 = 211;      // rtc.h
inline constexpr std::int32_t v_rtc_mid_mul10000 = 10181, v_dig_mid_mul10000 = 10841;  // rtc.h

[[nodiscard]] constexpr std::int32_t sign_magnitude(std::uint32_t raw, unsigned sign_bit) noexcept {
    const std::uint32_t magnitude = raw & ((1u << sign_bit) - 1u);
    return (raw & (1u << sign_bit)) != 0 ? -static_cast<std::int32_t>(magnitude) : static_cast<std::int32_t>(raw);
}

/// Digital LDO voltage (x 10000) at setting `dbias`.
[[nodiscard]] constexpr std::int32_t v_dig_mul10000(const PvtFuses& f, std::int32_t dbias) noexcept {
    const std::int32_t v20 = v_dig_mid_mul10000 + sign_magnitude(f.v_dig_dbias20, 7) * 10000 / 500;
    return v20 + (k_dig_mid_mul10000 + sign_magnitude(f.k_dig_ldo, 6)) * (dbias - 20);
}

[[nodiscard]] constexpr std::int32_t v_rtc_mul10000(const PvtFuses& f, std::int32_t dbias) noexcept {
    const std::int32_t v20 = v_rtc_mid_mul10000 + sign_magnitude(f.v_rtc_dbias20, 7) * 10000 / 500;
    return v20 + (k_rtc_mid_mul10000 + sign_magnitude(f.k_rtc_ldo, 6)) * (dbias - 20);
}

/// The highest digital setting still allowed: the first one reaching 1.3 V (searched 15..30, else 31).
[[nodiscard]] constexpr std::uint32_t dig_1v3(const PvtFuses& f) noexcept {
    std::int32_t d = 15;
    while (d < 31 && v_dig_mul10000(f, d) < 13000) {
        ++d;
    }
    return static_cast<std::uint32_t>(d);
}

/// The RTC setting that keeps the RTC LDO no more than 25 mV below the digital one at `dig`.
[[nodiscard]] constexpr std::uint32_t rtc_for(const PvtFuses& f, std::uint32_t dig) noexcept {
    const std::int32_t target = v_dig_mul10000(f, static_cast<std::int32_t>(dig)) - 250;
    std::int32_t r = 15;
    while (r < 31 && v_rtc_mul10000(f, r) < target) {
        ++r;
    }
    return static_cast<std::uint32_t>(r);
}
}  // namespace pvt_detail

/// The core voltage settings of a chip from its calibration fuses (PVT scheme 1: block version 1.1, >= 1.2
/// or major > 1, with DIG_DBIAS_HVT burnt), otherwise the defaults.
[[nodiscard]] constexpr CoreVoltage core_voltage(const PvtFuses& f) noexcept {
    using namespace pvt_detail;
    const bool pvt = (f.blk_version_major <= 1 && f.blk_version_minor == 1) || f.blk_version_major > 1 ||
                     (f.blk_version_major == 1 && f.blk_version_minor >= 2);
    if (!pvt || f.dig_dbias_hvt == 0) {
        return default_core_voltage;
    }
    const std::uint32_t limit = dig_1v3(f);
    const std::uint32_t dig_240 = limit < f.dig_dbias_hvt + 3 ? limit : f.dig_dbias_hvt + 3;
    const std::uint32_t dig_non = limit < f.dig_dbias_hvt + 2 ? limit : f.dig_dbias_hvt + 2;
    return {dig_240, rtc_for(f, dig_240), dig_non, rtc_for(f, dig_non)};
}

}  // namespace rtos::port::esp32s3::clock
