# PHY start-up (ESP32-S3)

Source: trace of `esp32s3_wifi_scan` in QEMU (2026-12-14), ESP-IDF v6.0 libraries, `libphy`
version 711 (97bcf0a2), ROM rev 0.

## Sequence (function level)

`register_chipv7_phy` → `rf_init` (analog I2C master 0x6000E130, then `rom_fe_reg_init`: FE
0x110, 0x07C, 0x078, 0x040, 0x08C, 0x10C, 0x100, 0x000, 0x094) → `rom_tx_pwctrl_bg_init` /
`rom_en_pwdet` / `rom_pwdet_sar2_init` (power detector on SAR2, ANA 0x050, 0x05C, 0x060) →
`rom_pbus_force_mode`/`rom_pbus_force_test` (FE 0x104, 0x10C, 0x110: the "pbus" test access to the
analog front end) → SAR2 voltage reads (`rom_get_sar2_vol`, `rom_pkdet_vol_start`,
`rom_read_sar_dout`) → RF PLL (`wr_rf_freq_mem`: 1785 accesses to the analog I2C master,
`set_chan_freq_hw_init`) → `set_pbus_mem` (254 writes to FE) → TX DC calibration (`txdc_cal_init`,
`txdc_cal_v70`, one comparison per step) → IQ/DC estimation (`rom_dc_iq_est`,
`ram_iq_est_enable`) → TX gain tables (`rom_set_tx_gain_mem`/`rom_write_gain_mem`: FE 0x0C8/0x0CC
pairs), TX digital gain (FE 0x024..0x030) → channel set (`chip_v7_set_chan`: `force_txrx_off` FE
0x110, `ram_enable_wifi_agc` AGC 0x080, 0x01C, 0x034).

Counts in the whole trace: 14 500 accesses to 113 distinct FE/FE2/AGC/NRX/BB registers, 20 100
to the analog I2C master (most of them `rom_i2c_*`/`ram_chip_i2c_*` transfers to the analog
blocks).

## Status bits the code waits for

| Register | Wait | Started by | Code |
|---|---|---|---|
| ANA 0x6000E050 | bits 24..26 = 7 (SAR2 idle), before and after a conversion | ANA 0x05C bits 19, 23 | `rom_pkdet_vol_start` |
| ANA 0x6000E04C | bit 24 (comparison done); result in bits 30, 31 | bit 1 (value 0x113CF3 after 0x113CF1) | `txdc_cal_v70` |
| FE 0x60006174 | bit 16 (estimation done) | AGC 0x6001C08C field 12..18 read while waiting | `ram_iq_est_enable` |

QEMU (patch 0037) sets these bits; the comparator and estimator results read 0, so the
calibration results are meaningless there, and `pll_cal exceeds 2ms` is printed (the RF PLL lock
is not modelled). Everything after the calibration runs as on the chip.

## Channel change (2026-12-14)

From the QEMU trace of `esp_wifi_set_channel` (libnet80211's `chm_set_current_channel` →
`chm_phy_change_channel`) and its symbols:

1. `pm_wake_up`, then libpp's `hal_mac_deinit`: MAC 0xCA0 |= 0x00FF1000 (bits 23..16 and 12: the
   TX blocks stop), 20 us, wait until MAC 0xCA0 bits 14..13 are clear, 5 us.
2. libphy's `phy_change_channel(MHz, 1, 0, second channel)`: the first argument is the centre
   frequency in MHz (2412 for channel 1), not the channel number. With a channel number the PLL
   stays where it was (board: every beacon heard came from channel 1, whatever the own scan set).
   `set_chanfreq` → `chip_v7_set_chan`: AGC off (`ram_disable_wifi_agc`: AGC 0x01C, 0x034, 0x080),
   `force_txrx_off` (FE 0x110), the RF PLL through the analog I2C master's frequency engine
   (`set_chan_freq_sw_start`: 0x0C4 bits 7..0 = (MHz - 2400) x 2, then polling 0x168/0x170),
   `rom_mac_tx_chan_offset` (MAC 0x400), `rom_bb_bss_cbw40_ana` (FE 0x100), the spur filter
   (`spur_coef_cfg_new`: BB 0x014/0x018, NRX 0x048), `rom_set_rx_comp` (AGC 0x02C, 0x0A0, 0x0D0),
   the TX gain tables (`rom_write_gain_mem`, FE 0x024..0x030), TX/RX on again, AGC on. About 300
   register accesses.
3. `hal_mac_init`: MAC 0xCA0 bits 23..16 and 12 cleared; `pm_wake_done`.

`Datapath::set_channel` does steps 1 and 3 itself and calls libphy for step 2 (libnet80211 and
libpp are no longer on the path; libphy until phase 4).
