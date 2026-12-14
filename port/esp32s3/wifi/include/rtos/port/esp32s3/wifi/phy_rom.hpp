// SPDX-License-Identifier: MIT
//
// The PHY function table of the ESP32-S3's ROM (docs/esp32s3-wifi-hw/phy.md, "ROM function
// table"). ROM code and libphy call PHY functions through this table: libphy's global `g_phyFuns`
// points at the ROM's table (`g_phyFuns_instance`, 0x3FCEF3D8 in the ROM ELF), and libphy puts its
// newer versions of some functions into it (the `ram_*` entries). Own code calls through the
// table as well, so that it reaches the same function as the code it replaces.
//
// Offsets and names: the table dumped after the PHY start (QEMU, esp32s3_wifi_radio,
// 2026-12-14), each entry symbolized with the ROM ELF (esp-rom-elfs 20241011) and the image;
// the names drop the rom_/ram_ prefix. The entries 660..1092 have no symbol and are left out.
#pragma once

#include <cstddef>
#include <cstdint>

extern "C" void* g_phyFuns;  // libphy (phy_init.o): the table's address, set by phy_get_romfunc_addr

namespace rtos::port::esp32s3::wifi::phy_rom {

enum class Fn : std::uint16_t {
    disable_agc = 0,                      // rom_disable_agc
    enable_agc = 4,                       // rom_enable_agc
    disable_wifi_agc = 8,                 // ram_disable_wifi_agc
    enable_wifi_agc = 12,                 // ram_enable_wifi_agc
    phy_disable_cca = 16,                 // rom_phy_disable_cca
    phy_enable_cca = 20,                  // rom_phy_enable_cca
    pow_usr = 24,                         // rom_pow_usr
    set_loopback_gain = 28,               // rom_set_loopback_gain
    set_cal_rxdc = 32,                    // rom_set_cal_rxdc
    loopback_mode_en = 36,                // rom_loopback_mode_en
    get_data_sat = 40,                    // rom_get_data_sat
    write_gain_mem = 44,                  // rom_write_gain_mem
    bt_index_to_bb = 48,                  // rom_bt_index_to_bb
    bt_bb_to_index = 52,                  // rom_bt_bb_to_index
    get_bbgain_db = 56,                   // rom_get_bbgain_db
    set_tx_dig_gain = 60,                 // rom_set_tx_dig_gain
    rx_gain_force = 64,                   // rom_rx_gain_force
    set_txclk_en = 68,                    // rom_set_txclk_en
    set_rxclk_en = 72,                    // rom_set_rxclk_en
    spur_reg_write_one_tone = 76,         // rom_spur_reg_write_one_tone
    spur_cal = 80,                        // rom_spur_cal
    spur_coef_cfg_new = 84,               // spur_coef_cfg_new
    bb_wdg_test_en = 88,                  // rom_bb_wdg_test_en
    mhz2ieee = 92,                        // rom_mhz2ieee
    bb_bss_cbw40_dig = 96,                // rom_bb_bss_cbw40_dig
    cbw2040_cfg = 100,                    // rom_cbw2040_cfg
    mac_tx_chan_offset = 104,             // rom_mac_tx_chan_offset
    bb_bss_cbw40 = 108,                   // rom_bb_bss_cbw40
    noise_floor_auto_set = 112,           // rom_noise_floor_auto_set
    phy_get_noisefloor = 116,             // rom_phy_get_noisefloor
    check_noise_floor = 120,              // rom_check_noise_floor
    read_hw_noisefloor = 124,             // rom_read_hw_noisefloor
    set_noise_floor = 128,                // ram_set_noise_floor
    set_cca = 132,                        // rom_set_cca
    bb_wdt_rst_enable = 136,              // rom_bb_wdt_rst_enable
    bb_wdt_int_enable = 140,              // rom_bb_wdt_int_enable
    bb_wdt_timeout_clear = 144,           // rom_bb_wdt_timeout_clear
    bb_wdt_get_status = 148,              // rom_bb_wdt_get_status
    phy_byte_to_word = 152,               // rom_phy_byte_to_word
    tx_paon_set = 156,                    // rom_tx_paon_set
    i2cmst_reg_init = 160,                // rom_i2cmst_reg_init
    iq_corr_enable = 164,                 // rom_iq_corr_enable
    fe_reg_init = 168,                    // rom_fe_reg_init
    agc_reg_init = 172,                   // rom_agc_reg_init
    bb_reg_init = 176,                    // rom_bb_reg_init
    mac_enable_bb = 180,                  // rom_mac_enable_bb
    bb_wdg_cfg = 184,                     // rom_bb_wdg_cfg
    force_txon = 188,                     // rom_force_txon
    fe_txrx_reset = 192,                  // rom_fe_txrx_reset
    set_rx_comp = 196,                    // rom_set_rx_comp
    set_pbus_reg = 200,                   // ram_set_pbus_reg
    write_chan_freq = 204,                // rom_write_chan_freq
    phy_get_rx_freq = 208,                // rom_phy_get_rx_freq
    phy_xpd_rf = 212,                     // rom_phy_xpd_rf
    set_xpd_sar = 216,                    // rom_set_xpd_sar
    txbbgain_to_index = 220,              // rom_txbbgain_to_index
    index_to_txbbgain = 224,              // rom_index_to_txbbgain
    pwdet_sar2_init = 228,                // rom_pwdet_sar2_init
    en_pwdet = 232,                       // rom_en_pwdet
    abs_temp = 236,                       // rom_abs_temp
    iq_est_enable = 240,                  // ram_iq_est_enable
    iq_est_disable = 244,                 // rom_iq_est_disable
    dc_iq_est = 248,                      // rom_dc_iq_est
    set_chan_cal_interp = 252,            // ram_set_chan_cal_interp
    set_txcap_reg = 256,                  // ram_set_txcap_reg
    linear_to_db = 260,                   // rom_linear_to_db
    wifi_11g_rate_chg = 264,              // rom_wifi_11g_rate_chg
    get_target_power_offset = 268,        // rom_get_target_power_offset
    write_txrate_power_offset = 272,      // rom_write_txrate_power_offset
    get_rate_fcc_index = 276,             // rom_get_rate_fcc_index
    get_rate_target_power = 280,          // rom_get_rate_target_power
    target_power_add_backoff = 284,       // rom_target_power_add_backoff
    pkdet_vol_start = 288,                // rom_pkdet_vol_start
    read_sar_dout = 292,                  // rom_read_sar_dout
    read_sar2_code = 296,                 // ram_read_sar2_code
    get_sar2_vol = 300,                   // rom_get_sar2_vol
    get_pll_vol = 304,                    // rom_get_pll_vol
    phy_set_bbfreq_init = 308,            // rom_phy_set_bbfreq_init
    get_pwctrl_correct = 312,             // rom_get_pwctrl_correct
    tx_pwctrl_bg_init = 316,              // rom_tx_pwctrl_bg_init
    get_phy_target_power = 320,           // rom_get_phy_target_power
    temp_to_power = 324,                  // ram_temp_to_power
    phy_track_pll_cap = 328,              // rom_phy_track_pll_cap
    phy_pwdet_always_en = 332,            // rom_phy_pwdet_always_en
    phy_pwdet_onetime_en = 336,           // rom_phy_pwdet_onetime_en
    get_i2c_read_mask = 340,              // rom_get_i2c_read_mask
    get_i2c_mst0_mask = 344,              // rom_get_i2c_mst0_mask
    get_i2c_hostid = 348,                 // ram_get_i2c_hostid
    enter_critical_phy = 352,             // rom_enter_critical_phy
    exit_critical_phy = 356,              // rom_exit_critical_phy
    chip_i2c_readReg_org = 360,           // rom_chip_i2c_readReg_org
    chip_i2c_readReg = 364,               // ram_chip_i2c_readReg
    i2c_paral_set_mst0 = 368,             // rom_i2c_paral_set_mst0
    i2c_paral_set_read = 372,             // rom_i2c_paral_set_read
    i2c_paral_read = 376,                 // rom_i2c_paral_read
    i2c_paral_write = 380,                // rom_i2c_paral_write
    i2c_paral_write_num = 384,            // rom_i2c_paral_write_num
    i2c_paral_write_mask = 388,           // rom_i2c_paral_write_mask
    i2c_readReg = 392,                    // rom_i2c_readReg
    chip_i2c_writeReg = 396,              // ram_chip_i2c_writeReg
    i2c_writeReg = 400,                   // rom_i2c_writeReg
    i2c_readReg_Mask = 404,               // rom_i2c_readReg_Mask
    i2c_writeReg_Mask = 408,              // rom_i2c_writeReg_Mask
    pbus_force_mode = 412,                // rom_pbus_force_mode
    pbus_rd_addr = 416,                   // rom_pbus_rd_addr
    pbus_rd_shift = 420,                  // rom_pbus_rd_shift
    pbus_force_test = 424,                // rom_pbus_force_test
    pbus_rd = 428,                        // rom_pbus_rd
    pbus_debugmode = 432,                 // rom_pbus_debugmode
    pbus_workmode = 436,                  // rom_pbus_workmode
    pbus_set_rxgain = 440,                // rom_pbus_set_rxgain
    pbus_xpd_rx_off = 444,                // rom_pbus_xpd_rx_off
    pbus_xpd_rx_on = 448,                 // rom_pbus_xpd_rx_on
    pbus_xpd_tx_off = 452,                // rom_pbus_xpd_tx_off
    pbus_xpd_tx_on = 456,                 // rom_pbus_xpd_tx_on
    pbus_set_dco = 460,                   // rom_pbus_set_dco
    bb_bss_cbw40_ana = 464,               // rom_bb_bss_cbw40_ana
    chan_to_freq = 468,                   // rom_chan_to_freq
    open_i2c_xpd = 472,                   // rom_open_i2c_xpd
    dac_rate_set = 476,                   // rom_dac_rate_set
    tsens_read_init = 480,                // rom_tsens_read_init
    tsens_code_read = 484,                // ram_tsens_code_read
    tsens_index_to_dac = 488,             // rom_tsens_index_to_dac
    tsens_index_to_offset = 492,          // rom_tsens_index_to_offset
    tsens_dac_cal = 496,                  // rom_tsens_dac_cal
    code_to_temp = 500,                   // rom_code_to_temp
    write_pll_cap_mem = 504,              // rom_write_pll_cap_mem
    pll_correct_dcap = 508,               // rom_pll_correct_dcap
    phy_en_hw_set_freq = 512,             // ram_phy_en_hw_set_freq
    phy_dis_hw_set_freq = 516,            // ram_phy_dis_hw_set_freq
    pll_vol_cal = 520,                    // ram_pll_vol_cal
    write_pll_cap = 524,                  // ram_write_pll_cap
    set_tx_gain_mem = 528,                // rom_set_tx_gain_mem
    bt_tx_dig_gain = 532,                 // rom_bt_tx_dig_gain
    bt_get_tx_gain = 536,                 // ram_bt_get_tx_gain
    get_chan_target_power = 540,          // rom_get_chan_target_power
    get_tx_gain_value = 544,              // rom_get_tx_gain_value
    wifi_tx_dig_gain = 548,               // ram_wifi_tx_dig_gain
    wifi_get_tx_gain = 552,               // ram_wifi_get_tx_gain
    fe_i2c_reg_renew = 556,               // ram_fe_i2c_reg_renew
    wifi_agc_sat_gain = 560,              // rom_wifi_agc_sat_gain
    i2c_master_reset = 564,               // ram_i2c_master_reset
    bt_filter_reg = 568,                  // rom_bt_filter_reg
    i2c_sar2_init_code = 572,             // rom_i2c_sar2_init_code
    phy_bbpll_cal = 576,                  // rom_phy_bbpll_cal
    phy_param_addr = 580,                 // rom_phy_param_addr
    phy_reg_init = 584,                   // rom_phy_reg_init
    set_chan_reg = 588,                   // rom_set_chan_reg
    phy_wakeup_init = 592,                // rom_phy_wakeup_init
    phy_i2c_init1 = 596,                  // ram_phy_i2c_init1
    tsens_temp_read = 600,                // ram_tsens_temp_read
    bt_track_pll_cap = 604,               // rom_bt_track_pll_cap
    wifi_track_pll_cap = 608,             // rom_wifi_track_pll_cap
    wifi_set_tx_gain = 612,               // ram_wifi_set_tx_gain
    txpwr_cal_track = 616,                // ram_txpwr_cal_track
    tx_pwctrl_background = 620,           // rom_tx_pwctrl_background
    bt_set_tx_gain = 624,                 // ram_bt_set_tx_gain
    noise_check_loop = 628,               // rom_noise_check_loop
    phy_close_rf = 632,                   // rom_phy_close_rf
    phy_xpd_tsens = 636,                  // rom_phy_xpd_tsens
    phy_freq_mem_backup = 640,            // rom_phy_freq_mem_backup
    phy_ant_init = 644,                   // rom_phy_ant_init
    bt_track_tx_power = 648,              // ram_bt_track_tx_power
    wifi_track_tx_power = 652,            // ram_wifi_track_tx_power
    phy_dig_reg_backup = 656,             // rom_phy_dig_reg_backup
};

/// The table entry `f` as a function pointer of type `F`.
template <typename F>
F* fn(Fn f) noexcept {
    auto* table = static_cast<void* const*>(g_phyFuns);
    return reinterpret_cast<F*>(table[static_cast<std::size_t>(f) / sizeof(void*)]);
}

// The analog I2C (regi2c) accessors, as libphy calls them.
inline void i2c_write(unsigned block, unsigned host, unsigned reg, unsigned data) noexcept {
    fn<void(unsigned, unsigned, unsigned, unsigned)>(Fn::i2c_writeReg)(block, host, reg, data);
}
inline void i2c_write_mask(unsigned block, unsigned host, unsigned reg, unsigned msb, unsigned lsb,
                           unsigned data) noexcept {
    fn<void(unsigned, unsigned, unsigned, unsigned, unsigned, unsigned)>(Fn::i2c_writeReg_Mask)(block, host, reg, msb,
                                                                                               lsb, data);
}
inline unsigned i2c_read_mask(unsigned block, unsigned host, unsigned reg, unsigned msb, unsigned lsb) noexcept {
    return fn<unsigned(unsigned, unsigned, unsigned, unsigned, unsigned)>(Fn::i2c_readReg_Mask)(block, host, reg, msb,
                                                                                               lsb);
}

}  // namespace rtos::port::esp32s3::wifi::phy_rom
