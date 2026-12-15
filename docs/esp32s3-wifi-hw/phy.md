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

## libphy in the image (phase 4 inventory, 2026-12-14)

What `esp32s3_wifi_radio` (the radio without the MAC libraries) links of libphy, from its link
map, and which of the functions access radio registers themselves in the QEMU trace:

| Object | Code (bytes) | Data/literals | Functions linked | With own register accesses |
|---|---:|---:|---:|---:|
| `phy_rx_cal` | 5423 | 2756 | 16 | 15 |
| `phy_reg` | 3955 | 1712 | 8 | 5 |
| `phy_tx_cal` | 3795 | 2187 | 18 | 17 |
| `phy_init` | 3344 | 2512 | 15 | 3 |
| `phy_hw_freq` | 3058 | 1764 | 9 | 6 |
| `phy_i2c` | 1981 | 696 | 5 | 0 |
| `phy_rx_gain` | 1973 | 884 | 5 | 4 |
| `phy_rfpll` | 1914 | 1436 | 19 | 3 |
| `phy_tx_gain` | 1787 | 1262 | 11 | 2 |
| `phy_track` | 980 | 876 | 9 | 3 |
| `phy_pbus` | 848 | 684 | 4 | 4 |
| `phy_analog_cal` | 621 | 224 | 2 | 0 |
| `phy_tsens` | 579 | 650 | 10 | 0 |
| `phy_feature` | 578 | 284 | 4 | 1 |
| `phy_basic` | 407 | 372 | 3 | 0 |
| `phy_pwdet` | 386 | 440 | 8 | 3 |
| `phy_debug` | 358 | 296 | 4 | 2 |
| `phy_api` | 194 | 396 | 6 | 1 |
| total | 32181 | 19431 | 156 | |

Structure (symbol table and relocations of the objects):

- Most of the PHY is in the chip's ROM (`rom_*`). libphy keeps its state in one structure,
  `phy_param` (data, `phy_init.o`), and calls ROM functions through a table, `g_phyFuns` (bss,
  `phy_init.o`; 18 objects use it), which `phy_get_romfunc_addr` fills from the ROM's own table
  (`phy_get_romfuncs`) and in which libphy puts its newer versions of ROM functions (42
  functions named `ram_*`). Replacing a function that ROM code reaches through `g_phyFuns`
  means replacing the table entry as well.
- What libphy needs from outside: `phy_enter_critical`/`phy_exit_critical`, `phy_printf`,
  `ets_delay_us`, `memcpy`/`memset`/`sprintf`, the soft-float helpers, and ROM symbols
  (`phy_get_romfuncs`, `rom_phy_param_addr`, `rom_rx_gain_force`); `coex_pti_print` (Bluetooth,
  a stub). The OS table of the MAC libraries is not needed any more.

Replaced function by function (2026-12-14/15): while libphy was still linked, the build weakened
the functions listed in `port/esp32s3/wifi/phy/replaced.txt` in its copy of libphy (`objcopy
--weaken-symbols`), so that the own definitions (`port/esp32s3/wifi/src/phy_*.cpp`) won. Since
2026-12-15 every function and datum of libphy that the firmware uses is own code and the firmware
does not link libphy at all (a missing function is a link error now, not a silent fallback to
libphy's weak copy, which had hidden six lost functions for one step); only the references link
it: `esp32s3_wifi_radio_libphy` and `esp32s3_wifi_net_libphy` (Espressif's libphy unchanged) and
the differential test's renamed objects. The check for each one: `tools/wifi_trace_diff.py` on QEMU traces of
`esp32s3_wifi_radio` before and after (the radio model answers deterministically: the same
sequence of register reads and writes), then the board. The ctest `esp32s3_wifi_phy_trace_qemu`
does this automatically: it runs `esp32s3_wifi_radio_libphy` (unchanged libphy) and
`esp32s3_wifi_radio` (own functions) with `ESP32S3_RADIO_FILL=29`, which makes QEMU start the
PHY's register blocks FE2, AGC, NRX and BB with an address pattern instead of zeros: with zeros a
wrong read-modify-write mask would not change a single value (checked: clearing bit 9 instead of
10 in `phy_disable_low_rate` fails the test only with the pattern). Filling FE as well stops
libphy's start-up (it waits for a bit there), so FE stays zero. The trace comparison ignores the values read from
WDEV 0x000, a free-running microsecond counter (libphy's `phy_2448m_spur_pwr` reads it): own code
runs a different number of instructions, and QEMU's clock follows instructions.

## Own PHY functions (phase 4)

Each entry: what the function does, as the own code (`port/esp32s3/wifi/src/phy_*.cpp`) does
it. Blocks: FE 0x60006000, AGC 0x6001C000, regi2c (analog I2C master) 0x6000E000. "Trace" means
the QEMU trace of `esp32s3_wifi_radio` exercises it; the other paths were reviewed only.

| Function | Behaviour | Trace |
|---|---|---|
| `phy_disable_low_rate` | AGC 0x860 bits 10, 11 and AGC 0x87C bit 11 off (`phy_enable_low_rate` sets them) | yes |
| `phy_set_tx_seed(s)` | AGC 0x400 bits 0..6 = s | yes |
| `phy_force_rx_gain_trig` | AGC 0x02C bits 24..31 = 0x46, bit 23 pulsed for 1 us | yes |
| `ram_set_noise_floor`, `phy_set_pwdet_power` | nothing (empty in libphy for the S3) | - |
| `ram_pll_vol_cal` | returns 0, nothing else | - |
| `phy_set_mac_data(p, v)` | the four bytes of v into p, least significant first | - |
| `esp_phy_efuse_get_chip_ver_pkg` | eFuse 0x60007050 bits 21..23 (`EFUSE_PKG_VERSION`, ESP-IDF `efuse_reg.h`) | - |
| `rfpll_set_freq(mhz, xtal, off_khz, out)` | RF PLL divider 4 f / (3 f_xtal) - 32, f in kHz: integer byte and two fraction bytes, each step truncated; xtal code 1 = 26 MHz, 2 = 32 MHz, else 40 MHz (`phy_format.hpp`, host test `Esp32s3WifiPhy.RfPllDivider`) | via the frequency memory |
| `wr_rf_freq_mem(i, w)` | for word k of 3: regi2c 0x0C4 bits 0..7 = 3 i + k, 0x148 = w[k], 0x0C4 bit 9 pulsed | yes |
| `wait_hw_freq_busy` | waits while regi2c 0x168 bit 31 is set; if it was, 50 us more | yes |
| `txiq_set_reg(v, phase)` | FE 0x07C: phase bits 0..4 (limit +-15), gain bits 5..10 (limit +-31); returns the value | yes |
| `rxiq_set_reg(v, phase)` | FE 0x07C: phase v/2 in bits 16..20 (limit +-15, returns twice it), gain bits 21..26 (limit +-31) | yes |
| `rfrx_sat_rst(on)` | AGC 0x068 = 0x404; AGC 0x05C bits 31, 30, 28, 24, 19 set or cleared, bits 0..18 = 0x800 or 0x400 | yes |
| `force_txrx_off(on)` | FE 0x110 bits 8..11 = 8 then 0xA (on) or 2 then 0, 1 us after each | yes |
| `stop_tx_tone(path)` | FE 0x040 / 0x044 / 0x04C bit 18 off for path 1 / 2 / 3 (all three otherwise), then FE 0x000 bit 26 on, FE 0x1E4 bit 10 off | path 1 |
| `pwdet_tone_start` | FE 0x040 bit 18 on, 1 us; regi2c 0x050 bit 1 cleared and set, 2 us; wait for its bits 24..26; bit 18 off | yes |

## ROM function table

libphy's `g_phyFuns` (4 bytes, bss) holds the address of the ROM's PHY function table
(`g_phyFuns_instance`, 0x3FCEF3D8 in the ROM ELF), which `phy_get_romfunc_addr` gets from
`phy_get_romfuncs` and into which it writes its 30 newer `ram_*` versions. ROM and libphy call
PHY functions through it. The table was dumped after the PHY start (QEMU, 2026-12-14) and every
entry symbolized with the ROM ELF and the image: 165 named entries, offsets 0..656, in
`port/esp32s3/wifi/include/rtos/port/esp32s3/wifi/phy_rom.hpp` (`phy_rom::Fn`). Own code calls
through the table too, so that it reaches the same function (ROM or replacement) as the code it
replaces.

## phy_param

The PHY's state (`phy_param`, 740 bytes; libphy's was data of `phy_init.o`, rto5s's is in
`phy_storage.cpp` with the same start values); the ROM reaches the same instance
(`rom_phy_param_addr`), so the layout is fixed. Fields the own code uses
(`phy_param.hpp`), from the functions that read and write them:

| Offset | Type | Meaning |
|---|---|---|
| 0x0AA | u8 | temperature sensor range |
| 0x0E0 | int16 | RF frequency correction in kHz (passed to every PLL tuning) |
| 0x0E5 | u8 | the PHY was started once: no new parameters and calibration on later starts |
| 0x0E6 | u8 | channel 14 spectral mask on (`chan14_mic_cfg` on channel changes) |
| 0x0EF, 0x0F0 | u8 | 802.11p on, its variant (`phy_11p_set` on channel changes) |
| 0x0F1 | u8 | the entry written into the RX gain memory on channel changes |
| 0x0F3 | u8 | crystal code: 1 = 26 MHz, 2 = 32 MHz, else 40 MHz |
| 0x11E | u8 | apply the channel offset (`chip_v7_set_chan_offset`) at the first start |
| 0x120 | u32 | flags; bit 5 = the frequency memory is filled (`phy_wakeup_init` sets it); bit 16 = pbus memory set; bit 19 = TX DC calibration initialised; 0 after a calibration, bits 5, 9, 16 cleared when the stored data is used |
| 0x1F2 | int8 | current channel |
| 0x1F3 | u8 | 40 MHz (secondary channel set) |
| 0x1F4 | int8 | secondary channel: 0, +1 or -1 |
| 0x124 | table | TX DC calibration results |
| 0x164, 0x1F8 | int16 | power references, -384 after `bb_init` |
| 0x1F6 | u8 | last index of the RX gain tables |
| 0x20D | u8 | eFuse package version (`get_chip_version`) |
| 0x210, 0x26C, 0x290 | tables | RX gain tables written with the channel |
| 0x2A7 | u8 | Wi-Fi off after `bb_init` (`phy_wifi_enable_set(0)`) |
| 0x2A8 | u8 | set to 1 by every channel change |
| 0x2D9 | u8 | TX scrambler seed 76 instead of 37 |

## Channel change

`set_chanfreq(mhz, secondary)`: channel = `mhz2ieee(mhz)` (ROM), then `chip_v7_set_chan`, which
inside the PHY's critical section (`enter_critical_phy`/`exit_critical_phy`):

1. sets AGC 0x130 bit 12 if the channel differs from phy_param's, stores channel, secondary
   channel, the 40 MHz flag and 0x2A8 = 1;
2. `disable_wifi_agc`, `force_txrx_off(1)`;
3. tunes the PLL (`set_channel_rfpll_freq`): frequency = `chan_to_freq` (ROM); once the
   frequency memory is filled (flags bit 5) through the hardware sequencer
   (`set_chan_freq_sw_start(mhz - 2400, offset, xtal)`), else directly (`set_rfpll_freq`):
   I2C block 0x62 register 11 bit 6 off; the divider (`rfpll_set_freq`) into block 0x63
   (register 0 = 7, registers 3..5 = the bytes, register 0 = 23); calibration restart (block
   0x62 register 0: bit 6 on, bit 5 low then high, bit 6 off); wait for block 0x62 register 7
   bit 1 (20 us steps, at most 2 ms); 5 us; `rfpll_cap_init_cal`;
4. `bb_bss_cbw40(secondary)`; per channel (`chip_v7_set_chan_misc`): RX gain memory
   (`wr_rx_gain_mem`), `set_chan_reg(1)`, `wifi_set_tx_gain(channel, 0)`;
5. channel 14 mask and 802.11p if phy_param enables them;
6. `force_txrx_off(0)`, `enable_wifi_agc`.

All of it is own code except the ROM functions, `rfpll_cap_init_cal`, `wr_rx_gain_mem`,
`set_chan_freq_sw_start`, `chan14_mic_cfg` and `phy_11p_set` (the last two do not run on the
bench: phy_param leaves them off).

## PHY start

`register_chipv7_phy(init_data, cal_data, cal_mode)` (own code in `phy_init.cpp`):

1. package version into phy_param (`get_chip_version`: eFuse); per-channel TX power limits into
   bytes 2..15 of a default init data block (`pwr_limit_force`, in 0.25 dBm: channels 1..14
   82 82 80 76 76 72 76 72 72 70 74 70 70 68, for package version 1 two less: 80 80 76 74 74
   70 74 70 70 68 72 68 68 66); the default block is used only without `init_data`;
2. the ROM table (`phy_get_romfunc_addr`), `phy_dis_hw_set_freq`, `i2c_master_reset`;
3. the first time (phy_param 0x0E5 = 0): parameters from the init data
   (`register_chipv7_phy_init_param`); the stored calibration data checked
   (`phy_rfcal_data_check`); mode "none" with valid data restores it (`rf_cal_data_recovery`,
   flags bits 5, 9, 16 cleared), invalid data turns "none" into "full"; else flags = 0;
4. `rf_init`, `bb_init` (calibrations), `get_temp_init(!flags.5, !flags.20)`;
5. the first time with a calibration: the result stored (`rf_cal_data_backup`,
   `phy_rfcal_data_check`); the channel offset if phy_param 0x11E asks for it;
6. `phy_bbpll_cal(0)`, AGC 0xD0C = 23, a read of I2C block 0x63 register 0, phy_param 0x0E5 = 1,
   `phy_en_hw_set_freq`. Returns whether the stored calibration data had to be replaced.

`rf_init`: package version; `bias_reg_set(1)`; `open_i2c_xpd` (ROM); `i2c_bbpll_set`; regi2c
0x130 bit 17 cleared and set; `i2cmst_reg_init`, `fe_reg_init` (ROM); `tsens_read_init_new(1,
phy_param 0x0AA)`; `tx_pwctrl_bg_init`, `fe_i2c_reg_renew`; FE 0x110 bits 8 and 9 off;
`pbus_debugmode`; `pbus_set_dco` with four 16-bit values 256 (from libphy's rodata, little
endian 00 01); `pbus_xpd_tx_off`, `pbus_xpd_rx_off`, `pbus_workmode`; `phy_get_i2c_data`,
`phy_i2c_init1`, `rc_cal`, `phy_i2c_init2`; `set_chan_freq_hw_init(2, 4)`.

`bb_init`: `phy_set_pwdet_power(1)`; once (flags bit 16) `set_pbus_mem`; `tx_gain_set`; once
(flags bit 19) `txdc_cal_init(phy_param + 0x124, 15, 32, 0)`; `pwdet_code_cal`, `tx_cap_init`,
`freq_i2c_data_write`, `txpwr_offset(0)`, `tx_pwctrl_init(0)`, `txiq_cal_init`,
`write_txrate_power_offset`, `bt_tx_gain_init`, `tsens_temp_read`, `phy_rx_table_init`;
`rfrx_sat_rst(0)`, `phy_check_rx_sat`, `set_rx_gain_table(0x985, 0)`, `rfrx_sat_rst(1)`;
`phy_reg_init` (ROM), `rx_11b_opt(1)`; scrambler seed 76 if phy_param 0x2D9 else 37;
`enable_agc`; `phy_2448m_spur_pwr(0)`; phy_param 0x164 and 0x1F8 = -384; `chip_v7_set_chan(11, 0)`;
`phy_set_pwdet_power(0)`; `phy_wifi_enable_set(0)` if phy_param 0x2A7.

`phy_wakeup_init`: libphy's wake-up settings (`ram_phy_wakeup_init`); while the frequency
memory is not filled (flags bit 5): `get_rf_freq_init`, `write_chan_freq(channel)`, bit 5 set.
`phy_close_rf`: `ram_phy_close_rf`.

The trace check also compares phy_param: `esp32s3_wifi_radio` prints a hash of each 32 bytes
after the start and after the scan ("PHYPARAM" lines), and both runs must agree. The bench
exercises the full calibration (first start) and the second start; mode "none" is reviewed
only.

## Gain tables

Computed at compile time from libphy's constants (`phy_format.hpp`, host tests
`Esp32s3WifiPhy.TxGainSteps` and `Esp32s3WifiPhy.RxGainTables`); at run time only copied.

`tx_gain_set`: 18 TX gain steps into phy_param: a code byte each (0x00E + i), a 16-bit word
(0x020 + 2 i) and the step's power in 0.25 dB (0x044 + 2 i) relative to a reference step
(index at 0x20C: 6 for package version 1, else 8). Two sets from libphy's rodata, by package
version (phy_param 0x20D).

`set_rx_gain_table(mhz, stage)`: phy_param 0x0F1 = the code of table 0's stage `9 - stage`
(from the end). Once (flags bit 9): two RX gain tables (`gen_rx_gain_table`: 16-bit entries
for the gains from the first stage's start upward in 1 dB steps; entry = stage code << 8 |
VGA coarse code (gain / 6, codes 0 1 5 13 29) * 8 + gain % 6; when the gain reaches a stage's
start + span, the next stage with a span begins at its own start; the table ends after the
first entry above the maximum, 22 for table 1, 25 for table 0, giving 81 and 88 entries);
phy_param 0x1F5 and 0x1F6 = the last entry, at most 76 and 82; both tables calibrated at `mhz`
(`set_rx_gain_param`, libphy) and written into the gain memory (`wr_rx_gain_mem`, libphy);
flags bit 9 set. Always: AGC 0x02C bits 8..14 = last entry of table 0, AGC 0x13C bits 18..24 =
the same at most 76, AGC 0x0D0 bits 17..24 = 0x53, 0x60011848 bits 16..23 = 0x53, AGC 0x0A4
bits 15..21 = last entry of table 1, FE 0x07C bits 11, 12, 27, 28 set; if phy_param 0x2DA,
phy_param 0x0D4 and 0x2DC = the last entries minus 5 in each byte.

## Power detector

The TX calibrations and the power control measure the transmitted tone with the power detector,
read through the SAR ADC (`phy_pwdet.cpp`).

- `get_tone_sar_dout(n)`: n times `pwdet_tone_start` and ROM `read_sar_dout` (the eight result
  words at 0x6000E080..0x6000E09C, 13 bits each); returns the mean of word 1.
- `get_sar_sig_ref(dout, &signal, &reference)`: signal = dout + 50, reference = phy_param 0x0DC,
  each minus the detector's zero (phy_param 0x0DA), 0 if below.
- `get_fm_sar_dout`: the same with the mean of 2 measurements.
- `txtone_linear_pwr`: twice signal * 1024 / reference (reference 0 counts as 1), summed.
- `get_power_db(offset)`: offset + ROM `linear_to_db(signal, 3)` - `linear_to_db(reference, 3)`.
- `ram_read_sar2_code`: ROM `pkdet_vol_start`, then word 1 of the SAR results.
- `txcal_debuge_mode`: TX clock on, pbus debug mode, TX on at the reference gain step (code and
  word from phy_param 0x00E/0x020 at index 0x20C), its DC correction (phy_param 0x124 + 8 *
  ROM `txbbgain_to_index(word)`) through ROM `pbus_set_dco`, ROM `en_pwdet`.
- `txcal_work_mode`: `stop_tx_tone(1)`, TX clock off, ROM `pbus_xpd_rx_on(0)`, pbus work mode.
- `save_pbus_reg`: FE 0x0E0..0x0F4 into phy_param 0x2AC..0x2C0.

The QEMU model returns a fixed pseudo-random sequence from the SAR result words when
`ESP32S3_RADIO_FILL` has bit 5 (the trace check uses 61), so the comparison of phy_param also
checks the arithmetic on the measurements.

## TX calibrations

`phy_tx_cal.cpp`. The comparator and the test registers are reached through the ROM's pbus
functions (`pbus_force_test(block, path, value)`, block 2 = I DC, 3 = Q DC, 1 = baseband gain,
4 = test level).

TX DC (`txdc_cal_v70(out)`): both DC corrections of path 2 to 0x100; per path 1 and 2 a successive
approximation of I and Q (9 bits, start 0x100, step 124, then step / 2 + 1, from 2 to 1; 12 steps):
set Q and I, wait 2 µs, start the comparator at 0x6000E04C (bits 0..23 = 0x113CF1, then 0x113CF3,
bits 24..31 kept), wait for bit 24, bit 31 set lowers I by the step (at least 0), else raises it (at
most 0x1FF); bit 30 likewise for Q (each sign from its own read). The mean of steps 8..11 ((sum +
2) / 4) is set and stored (I, Q per path); finally 0x113CF0. `txdc_cal_init(out, code, word,
force)`: pbus debug mode, TX on at `code`/`word`, `force` sets bit 1 of test register 1 path 1;
for the baseband gains `index_to_txbbgain(0..4)` one `txdc_cal_v70` each (four values per gain);
RX on, pbus work mode.

TX IQ (`txiq_cal_init`, once, flags bit 14): `rfcal_txiq` with the TX DC table (phy_param 0x124)
at the attenuation phy_param 0x0D8 (at least 0) into phy_param 0x14C, and in loopback (mode 2,
its own TX DC calibration) 20 less (at least 0) into 0x162.

- `rfcal_txiq(bb_gain, dc, result, level, attenuation, mode)`: FE 0x07C bit 11 set, bit 12
  cleared; `txcal_debuge_mode`; baseband gain; mode 1: bit 1 of test register 1 path 1, test
  register 4 path 2 = 24, apply `dc`; mode 2: ROM `loopback_mode_en(1)`, `txdc_cal_v70(dc)`;
  otherwise apply `dc` (ROM `pbus_set_dco`). FE 0x040 saved; `get_power_atten(level,
  attenuation, 56, 224)`; `txiq_cover`; `txcal_work_mode`; phase limited to +-15, gain to +-31,
  result = phase << 6 | gain (5 and 6 bits); FE 0x040 restored, loopback off (mode 2), FE 0x07C
  bit 12 set.
- `get_power_atten(level, start, target, offset)`: up to six times `start_tx_tone_step(1, level,
  attenuation)`, 2 µs, power = `get_power_db(offset)` / 4; if attenuation and power both rose
  since the previous step, the attenuation goes back to the previous one minus 20; done when the
  power is within +-3 of `target`; next attenuation = attenuation + (power - target), 3/4 of it
  (towards zero) when the power is too low; limited to 0..120.
- `txiq_get_mis_pwr(path, attenuation, level, first, second)`: FE 0x040 bits 0..27 = level / 4
  | 0x2C0000 | path << 26 | (-attenuation & 0xFF) << 10, FE 0x050 bits 0..1 = level % 4; 2 µs;
  `txtone_linear_pwr` into `first`; FE 0x040 bits 24..27 = path << 3 | !path; 2 µs; the second.
- `txiq_cover(attenuation, level, out)`: seven rounds: set the corrections (ROM-side clamping
  in `txiq_set_reg`), measure path 1 at attenuation - 12 (at least 0): e0 = ((m2 - m1) << 11) /
  min(m1, m2) (0 counts as 1), rounded / 32; path 0 at the attenuation: e1 = ((m1 - m2) << 12) /
  (m1 + m2), rounded / 32. Rounds 0..2: phase -= e0, gain -= e1. From round 3 the errors are
  summed and both below 2 (ROM `abs_temp`) end the search; after round 6 phase and gain go
  down by the rounded mean of the sums. The final values are set and returned.

The QEMU model returns pseudo-random comparator signs (bits 30, 31 of 0x6000E04C) with
`ESP32S3_RADIO_FILL` bit 5, so the successive approximation is checked by the trace comparison.

## RX calibrations

`phy_rx_cal.cpp`. The estimations run in the ROM (`dc_iq_est`, `iq_est_disable`); libphy's own
`ram_iq_est_enable` (ROM table slot 240) starts them: FE 0x140/0x144 with the sample count, an RX
gain trigger, then until FE 0x174 bit 16 it counts in phy_param 0x2E0 how often the AGC's gain
(AGC 0x08C bits 12..18) was at most 69 (saturation). Results: FE 0x148..0x164 (DC I/Q, IQ
correlations, power at 0x164). ROM `dc_iq_est(mode, n, est)`: DC I = (FE 0x15C >> 6) / (n + 1),
DC Q from 0x160 likewise, power = (`linear_to_db`(max(0, 8 (0x164 / (n + 1)) - I² - Q²)) + 8) >> 4.

With `ESP32S3_RADIO_FILL` bit 5 the QEMU model answers these registers with pseudo-random values
shaped like the hardware's sums over n samples (FE 0x144 bits 2..16): DC up to +-63 per sample,
a power sum above the DC's square (the estimate is positive), IQ correlations with a small
mismatch. Plain random 13-bit values gave a negative power and a mean of 0, so every calibration
loop stopped at its first step and mutations of the correction arithmetic went unnoticed.

RX DC:

- `pbus_rx_dco_cal(gain, dco, delay)`: path 1 from twice the values in `dco` (10 bits), at most 12
  steps with the coarse gain that pbus test register 1 (bits 6..7) selects (bits 6 and up, at most 5); path 2 from 0x200, at
  most 4 steps. Each step sets (x + 1) / 2 (pbus test registers 2/3), waits `delay` µs, estimates,
  and corrects each value outside the threshold: by the estimate times the coarse gain (path 1),
  or times 280 (path 2), shifted right; a correction that grows the error by more than half resets
  it. Results (9 bits) into `dco`.
- `pbus_rx_dco_cal_1step(coarse, mode, gain, dco, est, done)`: at most 8 (mode 1) or 16 steps:
  two measurements (pbus test register 1 at 0 and at 32), the difference is the error; `done` when
  both errors are within the limit and the power is at most 45.
- `rxdc_est_min(gain, out)`: up to eight estimations, the one with the least power wins (only
  while phy_param 0x2E0 is 0, or phy_param 0x2DA is 1); done after two at <= 47 or one at <= 35;
  nothing below 100: power 56, DC 0.
- `set_rx_gain_cal_dc(cal, first, end, codes, dc_a, dc_b, dc_c, ...)`: mode 0 the LNA stages
  (`codes`), mode 1 the VGA steps of stage 2, mode 2 the channels 2, 4, ..., 14 at the last stage
  (two entries per channel; `rx_chan_dc_sort` gives the uncalibrated channels the values of the
  nearest calibrated one). The analog switch I2C block 103 register 0 bits 2..3 is saved and set
  to 0 around it (with `cal`).

RX IQ (`set_rx_gain_cal_iq`, once, flags bit 10, into phy_param 0x150/0x152): with the TX IQ
correction of phy_param 0x14C, for both RX paths the loopback gain is adjusted (up to four steps,
the RX DC calibrated at each) until the estimated power (FE 0x164 >> 7) is between 0x4000 and
0x20000; then `get_rfcal_rxiq_data`: up to four calibrations (`rfcal_rxiq`: TX tone in loopback,
FE 0x07C bit 27 set, bit 28 cleared; `rxiq_cover_mg_mp`: two rounds of setting phase and gain and
correcting by `rxiq_get_mis`); two in a row that differ by less than 2 in both give their mean,
else the mean of the four. Result phase << 6 | gain (6 bits each, limited to +-31).
`rxiq_get_mis(shift)`: from FE 0x148..0x154 (each >> shift - 2), a = r148 + r154, b = r14C - r150,
c = r148 - r154, d = r150 + r14C: phase = (a c - b d) 512 / (a² + b²), gain = (b c + a d) 512 /
(a² + b²), each (x + 1) / 2.

Gain memory: `wr_rx_gain_mem` writes each entry (ROM `write_gain_mem`, address `table ? 83 : 0` +
entry) with its stage's DC correction (table 0 from entry 69: the channel's), in table 0 also the
VGA DC (by the number of VGA steps, up to 3) and the RX IQ correction (0x150 or 0x152, by whether
a VGA step is set). `phy_rx_table_init`: the 82 entries at a neutral value
(0x00010080/0x40200000), last entries 76 and 82, ROM `phy_reg_init`, AGC on. `phy_check_rx_sat`:
with the DC corrections at 0x100 and an RX gain trigger, phy_param 0x2DA = 1 if the AGC's gain was
at most 69 in any of 100 reads.

Temperature sensor (seen while checking these): libphy reads the sensor's DAC (I2C_SAR_ADC 0x69
register 6, bits 0..3) and looks it up in its five-entry range table (`tsens_dac_to_index`: 5 ->
0, 7 -> 1, 15 -> 2, 11 -> 3, 10 -> 4, else 5). Any other DAC value indexes past the table, so the
result depends on what the linker put behind it. The board reads 0x2F (DAC 15) before any software
writes it; the QEMU model starts with that value (patch 0037). The own code will bound the index.

## TX power control

`phy_pwctrl.cpp`. The QEMU model's power detector follows the TX tone and the TX capacitors
(patch 0037), so that the searches below converge in the trace check. Each calibration runs once (a flag in phy_param 0x120) in pbus debug mode
(`txcal_debuge_mode` ... `txcal_work_mode`), with the TX tone (`start_tx_tone_step(1, level,
attenuation)`).

- `pwdet_ref_code(level)`: the power detector's zero and reference: the reference register
  (0x6000E05C bits 0..15) at 0, the SAR reading (`get_tone_sar_dout(4)`) into phy_param 0x0DA; at
  0x5555 into 0x0DC; the register is left at 0xAAAA. `pwdet_code_cal` (flag bit 24) runs it at 80.
- `tx_cap_init` (flag bit 18): at the channels 1, 6 and 11 the three TX capacitor stages (I2C block
  107: register 1 bits 0..3, register 2 bits 0..3 and 4..7) start at 10, 13 and 4; at channel 1
  `get_power_atten(128, 80, 40, 224)` gives the attenuation; `rfcal_txcap` per channel into
  phy_param 0x158 (three per channel).
- `rfcal_txcap(level, attenuation, debug, out)`: each stage from 15 (stage 2: 7) down: the value
  with the highest SAR reading (`get_tone_sar_dout(1)`) wins; the search stops when a lower value
  reads more than 20 below the best.
- `tx_pwctrl_init` (flag bit 20): channel 1 with its TX capacitors (ROM `set_txcap_reg`),
  `pwdet_ref_code(80)`, start attenuation 80 (phy_param 0x0D8); unless phy_param 0x204 bits 0..3
  are 1, `tx_pwctrl_init_cal(0)` into phy_param 0x16F (offsets), 0x175 (base) and 0x172; then the
  channel is 11.
- `tx_pwctrl_init_cal(mode, offsets, base, steps)`: mode 0 (Wi-Fi) the tone at 128 to 40 dB with
  each channel's TX capacitors, else (Bluetooth) at 32 to 6 dB with channel 6's; per channel 1, 6,
  11 one `rfcal_pwrctrl` for 56 dB from the previous result (phy_param 0x0D8 = reference + the
  result). If the first offset is outside 8..28 (else 12..40), all three move by its distance from
  15 (19), limited to +-40 (ROM `get_data_sat`), and the base is 56 + that; else 56.
- `rfcal_pwrctrl(level, targets, count, reference, out, offset, attenuation, debug)`: for each
  target from the last, the attenuation (0..100) at which the tone gives the target power: the
  mean of two `get_power_db(offset)`, (a + b + 4) >> 3, at least 0. At most ten steps from the
  attenuation plus the accumulated differences of the targets; the error (limited to +-24) adds to
  the correction, beyond +-2 only 3/4 of it. Done when the error is 0 after the first step, goes
  from +1 to -1, was 0 before, or the attenuation is at 0 with too little power or at 100 with too
  much. `out` = attenuation - reference, at least -24.

## Temperature sensor

`phy_tsens.cpp`. SENS SAR_TSENS_CTRL (0x60008850, ESP-IDF `temperature_sensor_ll.h`): bits 22..23
power, bit 24 dump out, bits 0..7 the reading; the range is the DAC in I2C_SAR_ADC (block 0x69)
register 6 bits 0..3. libphy's range table is ESP-IDF's `temperature_sensor_attributes`:

| Index | Offset | DAC | Range (°C) |
|---|---|---|---|
| 0 | -2 | 5 | 50..125 |
| 1 | -1 | 7 | 20..100 |
| 2 | 0 | 15 | -10..80 |
| 3 | 1 | 11 | -30..50 |
| 4 | 2 | 10 | -40..20 |

- `tsens_read_init_new`: SENS 0x034 bit 22, SENS 0x904 bits 31 and 29, power on, dump out off.
- `ram_tsens_temp_read_new`: the DAC's index into phy_param 0x0AA, the code (`ram_tsens_code_read`
  through the ROM table: dump out set and cleared, then bits 0..7, read after the clear), ROM
  `code_to_temp(code, offset)`, then `tsens_dac_cal_new(temperature, index)`: the range's DAC if it
  covers the temperature, else (written) 5 above 99, 7 above 79, 15 from -9, 11 from -29, 10 below.
  libphy answers index 5 for a DAC outside the table and reads past it; the own code uses the
  reset range (index 2) instead. The table, the range choice and `ram_temp_to_power` are
  `constexpr` in `phy_format.hpp` (host test `Esp32s3WifiPhy.TemperatureSensorRanges`): QEMU runs at
  room temperature and never changes the range.
- `ram_tsens_temp_read`: a reading into phy_param 0x092.
- `get_temp_init(first, no_track)`: a reading; the reference temperature (phy_param 0x20A) from
  0x206 if phy_param 0x204 is 17, else from the reading when `no_track`; reference and reading into
  0x2C4/0x2C6 and 0x096/0x094.
- `ram_temp_to_power(now, reference)`: above the reference the difference / 5, else / 4 (both
  towards zero), one less below -12.

## TX gain

`phy_tx_gain.cpp`. The TX gain memory holds one entry per Wi-Fi rate (14) and per Bluetooth power
level (16, from 16 above the Wi-Fi entries); the digital gains go to their registers separately.

- Baseband gain words: index 1..4 = 128 (0 dB), 256, 32, 160 (ROM `rom_index_to_txbbgain`, 128
  above 4; ROM `rom_txbbgain_to_index`, 0 for any other word). libphy carries copies of these and
  of `rom_set_tx_gain_mem`, but the ROM linker script defines the three names, so the ROM's are
  linked, with libphy and with rto5s: they are ROM functions, not replaced ones.
- `ram_get_chan_target_power(channel, limit, out, rate_power, fcc, ...)`: the 14 rates' target
  powers (phy_param 0x0F4, 0.25 dB), with `fcc` 1 (phy_param 0x104) each at most its rate group's
  regulatory limit (rates 0..1, 2..5, 6..9, 10..13: three rows of 14 channels in libphy's
  `chip7_phy_init_ctrl`, the fourth from phy_param 0x105 for the channels 3..11, its first entry
  below and its last above; all at most 100), each at most `limit` (phy_param 0x098).
- `get_tx_gain_value(index, cal, target, ...)`: from the previous rate's step, at most `count`
  moves along the falling power table to the step whose power is at most the target while the one
  before is above it; if target - power + cal is above `limit` (Wi-Fi 0, Bluetooth -8) one step
  back (more power). The step's gain code, baseband word and the rest (target - power) go out.
- `ram_wifi_set_tx_gain(channel)` (nothing if phy_param 0x099 is set): the target powers; then
  `ram_wifi_get_tx_gain`: each rate's target - the power control base (phy_param 0x175, or 0x2C9
  if 0x2C8 is 1) + (phy_param 0x1FB - the backoff 0x09A) through `get_tx_gain_value` (18 steps,
  phy_param 0x00E/0x020/0x044) with the channel's interpolated power control offset (ROM
  `set_chan_cal_interp` of phy_param 0x16F or 0x2CA); digital gain = rest - offset, a positive one
  moves into the baseband gain (`dig_gain_check`: up to four index steps of 8, to at most index
  4). Results: phy_param 0x1BA (digital), 0x1C8 (baseband), 0x1E4 (gain). Then the gain memory
  (`rom_set_tx_gain_mem(0, 14, ...)`) and `ram_wifi_tx_dig_gain`: the digital gains plus
  phy_param 0x000..0x00D, 3 more for the rates 0, 1 and 10..13.
- `ram_bt_set_tx_gain`: 16 levels from -96 in steps of 12 (limited to -96..80, ROM
  `get_data_sat`), each + (phy_param 0x1FC - 0x09A) - phy_param 0x17C through `get_tx_gain_value`
  (14 steps, phy_param 0x068/0x020/0x076) with -phy_param 0x17A; digital gain = rest - phy_param
  0x17A, at least -64. Results: phy_param 0x19A (gain), 0x1AA (digital); gain memory 16 above
  Wi-Fi's with the baseband word 0x17E, TX DC 0x182 and TX IQ 0x180; ROM `bt_tx_dig_gain`.
- ROM `rom_set_tx_gain_mem(bt, count, gain, bb, dc, iq)`: entry base = FE 0x000 bits 18..25 (+16 for
  Bluetooth); per entry the baseband word (Bluetooth: always `bb[0]`), its index's four TX DC
  words d0..d3 (`dc[4 * index]`), and ROM `write_gain_mem(high, low, entry)` with high = iq[0] <<
  21 | d0 << 12 | d1 << 3 | d2 >> 6, low = d3 << 17 | d2 << 26 | gain << 10 | (bb >> 6 & 0xFF) |
  (bb & 0x3F) << 3.
- `target_power_backoff(b)`: phy_param 0x09A = b, then both set-ups (Wi-Fi at the current
  channel).
- `bt_chan_pwr_interp(table, channel)`: linear between the three entries at the channels 12 and
  37, rounded (/25).

The computing functions are compared with libphy's on 2000 random inputs each in QEMU
(`esp32s3_wifi_phy_diff`: libphy's `phy_tx_gain.o` linked a second time with its functions renamed
to `ref_<name>`, `port/esp32s3/wifi/phy/diff_ref.txt`): the trace check's start-up never takes the
branches of other init data, the regulatory limits or positive digital gains.

libphy places `ram_wifi_tx_dig_gain` and `ram_bt_set_tx_gain` in IRAM; rto5s runs nothing while
the flash cache is off (the flash write masks the interrupts), so the own ones stay in flash.

## RF PLL capacitor

From libphy's `phy_rfpll.o` (Apache-2.0; the RF PLL is I2C block 98, host 1, its sigma-delta
divider block 99):

- The capacitor (9 bits) is written to register 1 (bits 0..7) and register 2 bit 4
  (`ram_write_pll_cap`); the PLL's calibration reports its own in register 5 and register 7 bit
  2 (`read_pll_cap`). Register 12 bits 2..3 are a lock comparator: 0 in range, 1 capacitor too
  low, 2 too high (libphy's searches move up for 1 and down for 2).
- `rfpll_cap_init_cal` (after every PLL calibration, `set_rfpll_freq`): register 11 bit 6 on,
  then the window around the calibrated value r: down from r (r, r-1, ..., r-9) and up from r+1
  (to r+10), 20 µs per value; the in-range values from the first one to the next out-of-range
  one are averaged (integer division) and written, else r. Returns r << 16 | mean.
- `rfpll_cap_correct(debug, stored)`: with `stored` and phy_param 0x2A8 set, the capacitor of
  phy_param 0x2AA. Otherwise from the calibrated value c and its comparator state s0 in steps of 2
  (up unless s0 = 2; at most 10, limited to 0..511, 20 µs each) until an edge: s0 = 1 and now 0
  (then +2), s0 = 0 and now 2 (-6), s0 = 2 and now 0 (-4); the capacitor moves on by that and, if
  the PLL is in range there, the change against c goes into all frequency memory entries
  (`pll_cap_mem_update`) and is returned (else 0). Without an edge, c again. `debug` prints
  change, c, capacitor, steps, s0, s.
- `chip_v7_set_chan_offset(khz)`: in the PHY's critical section phy_param 0x0E0 = khz rounded to
  4 kHz (+ 8 x int8 phy_param 0x11F if 0x11E), `phy_freq_correct(1, that)`, the current channel
  again with it (AGC off around it). `chip_v7_set_chan_ana(ch)`: the channel without offset,
  phy_param 0x1F2 = ch.
- `correct_rfpll_offset(x, mode, last)`: the offset in divider units (x * 9 / 4, mode 1: x * 27
  / 8); if it changed against `*last`, the difference is added to word 0 bits 0..23 of all 85
  frequency memory entries (entry 3i+1; 0x0C4 bits 0..7, read 0x0C0, write 0x148, strobe 0x0C4
  bit 9).
- `get_pll_ref_code` is empty in libphy (returns its argument).

## Hardware frequency change

From libphy's `phy_hw_freq.o` (Apache-2.0). The analog I2C master (0x6000E000) has a sequencer
that tunes the RF PLL from a frequency memory with a fixed set of I2C transfers:

- Frequency memory: 85 entries of three words (channels 2400..2484 MHz, entry 3i + word; 0x0C4
  bits 0..7 select, 0x148 write data, strobe 0x0C4 bit 9, 0x0C0 read data). Word 0 = (0x80 | the
  PLL band of register 6 bits 0..3 | capacitor bit 8 << 4) << 8 | capacitor bits 0..7; word 1 =
  the three divider bytes. `get_rf_freq_init` fills it once (phy_param flags bit 5): capacitor
  200, the band at 2437 MHz into register 2, then the capacitor at 2400 and 2464 MHz and per
  channel 2400 MHz's + i x the difference / 64 (integer division, limited to 0..511);
  phy_param 0x0E2 = 0. `write_freq_mem_all(data)` writes stored data instead (85 x 8 bytes, ROM
  `rom_phy_byte_to_word`), once, flags bit 4. `get_rf_freq_cap` returns word 0's two bytes for one
  frequency. `pll_cap_mem_update(d)` adds d to every entry's capacitor (word 0 & 0xEF00 kept,
  bits 16..23 cleared).
- Transfers (`freq_get_i2c_data`, ten): host, block, register and two data sources per transfer;
  a source with bit 4 set takes byte (low nibble) of the channel's memory entry, else a constant
  byte (`value`). The ten: block 99 register 0 (source 15), block 98 registers 1 and 2 (16, 17),
  block 99 register 0 (constant: its current value without bit 4), block 99 registers 3, 5, 4
  (22, 20, 21), block 99 register 0 (current value with bit 4), block 98 register 11 (its current
  value), block 103 register 3 (host 0: 0xF0 and 0xF4). Before, register 11 bit 6 on and the TX
  capacitors of channel 6 (`ram_set_txcap_reg`). Only the first transfer is marked first (0x164).
- `freq_i2c_write_set`: count into 0x0C4 bits 10..14, hosts 4 bits each (0x100..0x108), block |
  register << 8 per transfer (16 bits, 0x0D8..0x0F4, 0x10C, 0x110), sources 4 bits each (second
  source 0x0D0, 0x0D4, 0x124 bits 0..15; first 0x11C, 0x120, 0x124 bits 16..31; their bit 4 in
  0x128 and 0x12C), constant bytes at their source index in 0x0C8, 0x0CC, 0x114, 0x118.
- `set_chan_freq_hw_init(a, b)`: phy_param 0x0DE = `get_bias_ref_code()`, memory, transfers, MAC
  0x09C bits 16..31 = 0x0C80, 0x0C4 bits 16..19 = a, 20..23 = b, bits 24 and 30 on, 29 off.
- `set_chan_freq_sw_start(index, offset, mode)`: 0x0C4 bit 8 off, the offset
  (`correct_rfpll_offset`), 0x150 bits 20..27 = index, 0x0C4 bits 0..7 = index x 2; up to three
  times: wait while 0x168 bit 31, pulse bit 8, 1 µs, wait, done when 0x170 bits 17..23 = index;
  phy_param 0x2AA = `read_pll_cap()`.
- `ram_phy_en_hw_set_freq` / `ram_phy_dis_hw_set_freq`: 0x0C4 bit 25 off / on (then 2 µs);
  `wait_freq_set_busy`: while 0x168 bit 31. libphy has these three in IRAM; rto5s's are in flash
  (nothing runs with the flash cache off).

The start-up and the scan do not reach the offset correction, the capacitor correction or the
stored frequency memory: `esp32s3_wifi_radio` calls them after the scan
(`exercise_phy_paths`), so that the trace check compares them, with the QEMU model's RF PLL
(calibrated capacitor from the divider, comparator against the capacitor written) and frequency
memory.

## Analog I2C

From libphy's `phy_i2c.o` (Apache-2.0). The analog blocks hang on the I2C master at 0x6000E000
(blocks 98 RF PLL, 99 its sigma-delta divider, 100, 102 BBPLL, 103, 105 SAR, 106 bias, 107 TX
capacitors); the ROM does the transfers, libphy only picks hosts and values:

- Hosts: block 98 + i is on host 1 for i in {0, 1, 2, 5, 9} (mask 0x227: blocks 98, 99, 100, 103,
  107), else host 0. `ram_get_i2c_hostid` also turns all master clock gates on (0x6000E048 bits
  9..16).
- `ram_chip_i2c_writeReg(block, host, r, data)`: one transfer word block | r << 8 | data << 16 |
  0x05000000 into 0x6000E000 + 4 x host, then wait while bit 25 (busy) is set; `ram_chip_i2c_readReg`
  goes through ROM `rom_chip_i2c_readReg_org` with the block's read mask and host. Both run in the
  PHY's critical section (libphy's `phy_i2c_enter/exit_critical` are empty weak hooks).
- `phy_get_i2c_data` fills phy_param 0x0BD..0x0D0 with the init values (block 107 registers 1..8,
  10, 11, then RF PLL registers 3, 8, 10, 9, 4, 0, SDM register 1, block 100 registers 8 and 4,
  block 103 register 2); register 3 and 4 of block 107 depend on the chip package (7/148 for
  package 1, else 8/164). `ram_phy_i2c_init1` writes all twenty in one parallel transfer (ROM
  `rom_i2c_paral_write_num`) with only block 107's master gate on, then all gates; if block 105
  register 4 bits 0..3 read 0, ROM `rom_i2c_sar2_init_code(1400)`.
- `ram_set_txcap_reg(caps, channel)`: the TX capacitors of channel 1 (channels 1..3), 6 (4..8) or 11,
  from `caps[column * 3 + stage]` or, with phy_param 0x2CD, from 0x2CE `[stage * 3 + column]`:
  stage 0 into block 107 register 1 bits 0..3, stages 1 and 2 into register 2 (bits 0..3, 4..7),
  and into the init values at 0x0BD/0x0BE.
- `phy_i2c_init2` (block 103 after a wake-up): fixed pairs (36/40 = 72, 37/41 = 8, 44/48/45/49 =
  136, 52/53 = 17, 54/55 = 0), the values of phy_param 0x167..0x16E into register pairs (4/5,
  12/13, 6/7, 14/15, 20/21, 28, 22/23, 30/31; register 29 = 0x16D less 10, at least 5), register 56
  = 255, register 2 bits 2..3 = 1; the RF PLL's registers 0 = 168, 11 = 72, 2 = 136.
  `phy_i2c_bbtop_wakeup` runs it when block 103's registers 4 and 6 both read 16 (their power-on
  value).
- `bias_reg_set(on)`: block 106 registers 0 and 1 = 252 and 127 (package 1) or 124; off: both 119.
- `i2c_bbpll_set`: BBPLL register 9 bits 2..3 = 3, bits 4..5 = 2, register 10 bits 0..1 = 1, read
  back into phy_param 0x0D1/0x0D2; register 5 bit 7 off unless phy_param 0x2A6, read back into
  0x2A1.

## Tracking

From libphy's `phy_track.o` (Apache-2.0). ESP-IDF calls `phy_param_track_tot(wifi, bt)` once a
second (`CONFIG_ESP_PHY_PLL_TRACK_PERIOD_MS`); in the PHY's critical section, unless phy_param
0x2A2 (temperature sensor off, `phy_xpd_tsens`) or 0x2A3 (RF closed, `ram_phy_close_rf`) is set:

- RF PLL (phy_param 0x09C on): `rfpll_cap_track` when the temperature (0x092) moved more than 9
  from the last calibration (0x094) and none is running (0x2A4): the hardware frequency sequencer
  stopped (and waited for), 0x2A8 = 0, `rfpll_cap_correct` (debug 0x09B), 0x094 = 0x092, the ULP
  code (if 0x09F is not 0), the sequencer on again.
- ULP code (`ulp_code_track`): the code at the start (0x09F, read from block 97 register 4 by
  `ulp_ext_code_set(1, ...)`, which also sets register 5 bit 6) plus the temperature change since
  the start (0x094 - 0x2C6) / 8 up or / 6 down (C division, at most 15 either way) into block 97
  register 6 when it differs from the current one (0x0A0; compared as int16 against the byte).
- TX power (`ram_txpwr_cal_track(bt, apply, debug)`, Bluetooth only with `bt` and 0x09D, Wi-Fi with
  `wifi`): the temperature clamped to 0x0AE..0x0B0 (Bluetooth 0x0B2..0x0B4) against the reference
  (0x2C4; Wi-Fi with init_mode 1: 0x206, Bluetooth with init_mode 16: 0x208) gives a power
  (`ram_temp_to_power`) once it moved 2 (4 when at least 8 from the reference) from the last
  setting (0x096); else the last power (0x1FA). With `apply` and a power different from the
  current (0x1FB Wi-Fi, 0x1FC Bluetooth), between ROM `rom_phy_bbpll_cal(1)` and `(0)`: 0x1FA,
  0x096 and that power, then the gains (`ram_wifi_set_tx_gain(channel, 0)`,
  `ram_bt_set_tx_gain(0)`).
- Then a new temperature reading (`ram_tsens_temp_read`).
- `txpwr_offset` (once at the start, flags bit 22): the supply in mV (`phy_get_vdd33`) into
  phy_param 0x202..0x203 and, below 3300 mV, a TX power offset of (2 x (dB(mV) - dB(3300)) as int8
  + 2) / 4 (ROM `rom_linear_to_db`, scale 3) into 0x201; 0x200 = 0.

## Register settings

From libphy's `phy_reg.o` (Apache-2.0); BB = 0x6001C000, FE = 0x60006000, NRX = 0x6001D000,
SYSCON = 0x60026000, analog I2C master = 0x6000E000. Each is a read-modify-write of the bits
named, in this order:

- AGC off (`ram_disable_wifi_agc`): BB 0x01C bits 16..23 = 0x7F, 0x034 bit 7, 0x080 bit 0. On
  (`ram_enable_wifi_agc`): 0x080 bit 0 off, 0x01C bits 16..23 = 0x20, 0x034 bit 7.
- `rx_agc_reg_opt`: BB 0x1B0 bits 21..27 = 0x20, 0x068 = 0x404 (after a read), 0x05C bits 0..18 =
  20000, 0x134 bits 0..11 = 0xA60, bits 24..26 = 5.
- `rx_11b_opt(on)`: BB 0x044 bits 16..21 = 0x3F (off: 0x3E), bits 8..13 = 0x21 (0x18); 0x124
  bits 10..15 = 0x21 (0x18), bits 0..3 = 3 (4); 0x804 bits 12..15 = 9 (6); 0x104 bits 0..8 =
  0x1E2 (0x1C8); SYSCON 0x010 bit 17; then `rx_agc_reg_opt`.
- `btbb_wifi_bb_cfg2`: SYSCON 0x010 bits 0, 1, 3, 16..19. `phy_wifi_enable_set(on)`: SYSCON
  0x00C bit 1.
- `ram_fe_i2c_reg_renew`: master 0x058 bits 0..7 = 100, 0x060 bits 8..15 = 0x50, FE 0x000 bit
  26, then bit 27, master gates 0x048 bits 4..16 = 0x1FE0 (bits 9..16), FE 0x0FC bits 8..15 =
  0xC8, `btbb_wifi_bb_cfg2`, BBPLL register 5 = phy_param 0x2A1.
- `ram_set_pbus_reg`: the six words of phy_param 0x2AC into FE 0x0E0..0x0F4.
  `ram_wifi_tx_dig_gain_reg(g)`: FE 0x024..0x02C = g[0..11] (four per word), 0x030 = g[12] |
  g[13] in bytes 1..3.
- `read_hw_noisefloor`: BB 0x08C bits 0..11 as (value - 4096) / 4 (arithmetic shift).
- `phy_freq_correct(on, offset)`: c = 2 x offset / 5 (C division); NRX 0x030 bits 0..9 and FE
  0x090 bits 0..8 = 250, FE 0x070 bit 30 off, FE 0x064 bits 0..19 = 1000000, 0x068 bits 0..19
  replaced by 1000000 + c (OR-ed in whole), BB 0x850 bits 9..14 = 2 (c > 100), 61 (c < -100) or
  31, BB 0x850 bits 0..8 = c, BB 0xC98 bits 0..9 = c. Off: those fields 0, FE 0x070 bit 30 on,
  BB 0x850 bits 9..14 = 31.
- `start_tx_tone_step(on1, step1, att1, on2, step2, att2)`: with a tone on FE 0x000 bit 26 off
  and FE2 0x1E4 bit 10 on, else the reverse. FE 0x040 / 0x044 bits 0..27 = on << 18 | step | (-att
  & 0xFF) << 10 (the step as a sign-extended 16-bit value, OR-ed); with FE 0x040 bit 29 (fine
  steps) the steps' bits 0..1 into FE 0x050 bits 0..1 / 2..3 and the steps >> 2 into the words.

## Wake-up and interface

From libphy's `phy_api.o`, `phy_basic.o`, `phy_debug.o`, `phy_feature.o` and `phy_init.o`
(Apache-2.0):

- phy_param 0x2A2: temperature sensor off (`phy_xpd_tsens` turns it off once and sets it);
  0x2A3: RF closed. Either stops the tracking.
- `ram_phy_close_rf`: unless 0x2A2, a last temperature reading; ROM `rom_phy_xpd_rf`, bias block
  off, block 103 register 2 = 6, `rom_phy_bbpll_cal(1)`, the frequency sequencer off; 0x2A3 = 1.
- `ram_phy_wakeup_init` (in the PHY's critical section): bias on, master 0x130 bit 17 off and on,
  sequencer off, temperature sensor on, FE2 0x110 bits 8..9 = 2; BBPLL registers 9 and 10 from
  phy_param 0x0D1/0x0D2; through the function table: pbus registers, front-end init, I2C renew,
  TX rate power offsets, Wi-Fi and Bluetooth digital gains (0x1BA, 0x1AA), TX/RX reset, power
  control background, I2C power-up, the analog blocks' init values, the channel's frequency
  entry, the PHY register init; `rx_11b_opt(1)`, `rom_set_chan_reg(0)`, wait for the sequencer,
  block 103 after a power-down, FE2 0x110 bit 9 off, AGC on, sequencer on,
  `rom_phy_bbpll_cal(0)`; 0x2A2 and 0x2A3 = 0; Wi-Fi's baseband part off if 0x2A7.
- esp_phy's flags: `phy_bbpll_en_usb` = phy_param 0x2A6, `phy_init_param_set` = 0x2A7 (bit 0);
  `phy_change_channel(mhz, ..., second)` = `set_chanfreq(mhz, second)`, returns 0;
  `phy_get_rf_cal_version` = 711; `noise_check_loop` is empty.
- `ram_i2c_master_reset`: for each host (0x6000E000, 0x6000E004) with bit 25 (busy): bit 26
  written, then wait until bit 25 clears.
- `ram_set_chan_cal_interp(v, ch)`: channels 1..6 v[0] + (v[1] - v[0]) x (ch - 1) / 5, 7..11
  v[1] + (v[2] - v[1]) x (ch - 6) / 5 (C division), 12..14 v[2] + 2.
- Channel 14 (Japan): `chan14_mic_enable(on, p)` sets phy_param 0x0E6 and the power limit 0x0E4
  (at most 48), off also `chan14_mic_cfg(0)`. `chan14_mic_cfg(on)`: BB 0x400 bits 13..14 = 1 and
  the power limit 0x0E4, else 3 and the normal limit (0x098), through `phy_set_most_tpw`
  (phy_param 0x098, then the gains of the current channel).
- `phy_enable_low_rate`: BB 0x860 bits 10, 11, 0x87C bit 11.
- `get_iq_value(out, iq, wide)`: gain = bits 6..11 as 6-bit (wide) or bits 6..10 as 5-bit two's
  complement, phase = bits 0..5 as 6-bit.
- `get_bias_ref_code`: SAR2 channel 3 (ROM `rom_get_sar2_vol`) with block 106 register 2 bit 1 and
  register 7 bits 2..3 = 1 during the reading. `phy_get_vdd33`: SAR2 channel 3 with pbus test
  mode (4, 1, 2) and block 107 register 9 bit 7, as v x 15 x 256 / bias reference (C division, 16
  bits).

## PHY state and calibration data

From libphy's `phy_init.o` (Apache-2.0):

- `phy_param`'s start values (libphy's `.data`, everything else 0): 0x068 the 14 Bluetooth TX gain
  codes 0x7F, 0x6F, ..., 0x0F, 0x0B, 0x07, 0x03, 0x02, 0x01, 0 and from 0x076 their power in
  0.25 dB (int16: 43, 40, 35, 29, 22, 13, 0, -23, -34, -48, -72, -80, -92, -116); 0x098 = 100
  (TX power limit); 0x09C, 0x09D = 1 (PLL capacitor and Bluetooth power tracking); 0x0AA = 2
  (temperature sensor range); 0x0AE..0x0B5 the tracking's temperature ranges (int16: -40..95
  Wi-Fi, -40..85 Bluetooth); 0x0B6..0x0B8 = 0xED, 0x0B9..0x0BB = 0x25; 0x0D1, 0x0D2 = 0x9E, 0x01
  (BBPLL registers 9, 10); 0x0D4..0x0D6 = 0x3B, 0x2E, 0x1C; 0x0D8 = 0x50 (TX IQ start
  attenuation); 0x0E4 = 48 (channel 14's power limit); 0x0F1 = 0xFE; 0x2DC..0x2DF = 0x30, 0x24,
  0x17, 0x06.
- `phy_get_romfunc_addr`: `g_phyFuns` = `phy_get_romfuncs()`; 30 entries of the table get libphy's
  functions (offsets in `phy_storage.cpp`), then `rom_phy_param_addr(phy_param)`.
- `register_chipv7_phy_init_param(init)`: bytes 0, 1 to 0x0F2, 0x0F3; bytes 2..15 (the rates'
  target power) to 0x0F4.., each limited by the chip's rate limit (`pwr_limit_force`, the limit
  where it is lower than the signed target); 18 to 0x104; 19..60 to `chip7_phy_init_ctrl` (42
  bytes); 61..69 to 0x105..0x10D; 0x118 = 70 << 8 | 71; 0x11A = 72; 0x11C = (73 & 0x7F) << 8 |
  74; 0x11E, 0x11F = 75, 76.
- The calibration data (esp_phy's 0x2F4 bytes): bytes 0..3 the version (`phy_set_mac_data`),
  `phy_param` as words from byte 12 (`phy_rfcal_data_sub`, both directions), at 0x2F0 the
  inverted sum of the words before it (`phy_rfcal_data_check`: compare, or write).
  `rf_cal_data_backup` = sub to the data, returns 0. `rf_cal_data_recovery`: `phy_param`
  0x120..0x20B and the SAR zero and reference (0x0DA, 0x0DC) from the data.
- `phy_rfcal_data_check_value(data, scratch, compare)`: without `compare`, recovery and a 93-byte
  snapshot of the calibration results (TX DC 0x124 40 bytes, Bluetooth TX DC 0x182 24 bytes, TX/RX
  IQ 0x14C..0x157, Bluetooth TX IQ 0x180, power control steps 0x172..0x174 and 0x176..0x178, TX
  capacitors 0x158 9 bytes); with it, the number of values that differ by 5 or more (ROM
  `rom_abs_temp`) from the snapshot: the first two of every four TX DC values, the IQ values as
  gain and phase (`get_iq_value`; RX wide), the steps signed, the capacitors unsigned.
- `phy_get_mac_addr`: the eFuse MAC (`esp_phy_efuse_get_mac`: 0x60007044, 0x60007048) in
  reversed byte order. `get_txcap_data` is empty.

## pbus memory

`set_pbus_mem` (libphy `phy_pbus.o`, Apache-2.0) fills the pbus memory from index 0x200 with 46
words in twelve groups: each word through FE 0x0CC (data) and FE 0x0C8 bits 8..17 (index), bits
16..17 cleared after each; each group's range (last << 8 | first, relative) into one half of FE
0x0E0..0x0F4 (low half first). The words are libphy's table (`phy_pbus.cpp`); then
`save_pbus_reg`.

## RC calibration

From libphy's `phy_analog_cal.o` (Apache-2.0). `get_rc_dout(mode)`: block 106 register 2 bits
5..6 = 2, register 6 bits 0..4 = 2, register 4 bits 4..7 = 7 (mode 1), 6 (mode 2) or 11; block
97 register 8 bit 2 and block 106 register 4 bit 0 on, register 4 bit 3 pulsed, 100 us, the
result is block 106 register 5 bits 0..5; bits off again. `rc_cal` (once, flags bit 23):
measurement m at the crystal code (0x0F3) into 0x166; x = 82 (m + 56); block 103's eight init
values (0x167..0x16E) = x / d - 8 limited to 2..63 with d = 190, 190 or 155, 410, 410 or 355
(0x2A5 selects the second), 260, 312, 197.6, 312. libphy divides by 260 and 197.6 as doubles; for
every m the integer quotient (820 x / 1976 for 197.6) is the same (checked at compile time).

## Spur filters

From libphy's `phy_rx_cal.o` (Apache-2.0). `spur_coef_cfg_new(ch, bw, force, mode, mask, freq,
search)` (through the table, offset 84): f = `rom_chan_to_freq(ch)`; tone 0 with `force`, or when
USB keeps the BBPLL on (0x2A6) and the 2448 MHz spur's power (0x2D7) is above 10:
`rom_spur_cal(f, bw >= 2 ? 20 : 10, 48 with USB else 40/26/24/40 by mode, 1)` x 1024 / 100 into
`rom_spur_reg_write_one_tone(0, ...)`, else NRX 0x014 bit 13 off; tone 1 when `mask`:
`rom_spur_cal(f, width, freq, search)`, written when it is not 0 and bit (ch - 1) of `mask` and
bit 14 are set, else 0; without `mask` NRX 0x018 bit 13 off. AGC 0xC48 bits 0..23 = (80 << bits
24..28) / f. `phy_2448m_spur_pwr(print)`: channel 7 at 2443 MHz, RX gain forced to 54, a TX tone;
up to ten IQ estimates: (I^2 + Q^2) >> 38 in dB (I = FE 0x148 + 0x154, Q = 0x14C - 0x150) and FE
0x164 >> 9 in dB, both (+8) >> 4; the pair with the lowest second value, stopping at 24 or
below; into 0x2D7, 0x2D8.

## Bluetooth TX calibrations

From libphy's `phy_tx_cal.o` (Apache-2.0), each once (flags bits 12, 11, 15):
`bt_txdc_cal` (pbus debug mode, TX on, the baseband gain of Bluetooth index 0, `txdc_cal_v70`
into 0x182, then 0x18A..0x199 = 0x100), `bt_txiq_cal` (block 103 registers 28, 29 = 0 during
`rfcal_txiq(0, 0x182, 0x180, 32, 0x0D8, 1)`), `bt_tx_pwctrl_init` (registers 28..31 = 2, the DCO
of the gain index of baseband gain 0, `tx_pwctrl_init_cal(1, 0x179, 0x17C, 0x176)` unless
init_mode's high nibble is 1, 0x17E = 0, registers back with 31 = register 30's old value).
`bt_txpwr_freq(p)`: for i = 0..84, analog I2C master 0x0C4 bits 0..7 = 3 i, 0x148 = (0x0C0 &
0xFF00FFFF) | (p[1] - `bt_chan_pwr_interp(p, i)`) << 16, 0x0C4 bit 9 pulsed.

## 802.11p and RX sensitivity

From libphy's `phy_feature.o` (Apache-2.0). `phy_11p_set(on, half)`: 0x0EF, 0x0F0 = on, half;
on: SYSCON 0x00C bits 2..4 = 4 (5 MHz) or 5 (10 MHz), AGC 0x030 bit 5 off, block 103 registers
4, 5, 12, 13, 6, 7, 14, 15 = min(103 (RC measurement + 56) / (100 or 50) - 8, 63); off: bits 2..4
= 0, AGC 0x030 bit 5 on, the registers from 0x167 (4, 5, 12, 13) and 0x168. `set_rx_sense(l)`:
t = 2 l - (noise floor + 1) / 2, u = 4 (l + 256), both 16-bit; with l = 0 the defaults: AGC
0x01C bits 16..23 = 0x20 (t <= 32) else 1, 0x010 bits 23..31 = 12 (t <= 12) else t, 0x014 bits
23..31 = 2 (t < 3) else t, 0x0CC bits 0..9 and 20..29 = 680 (u <= 680) else u, bits 10..19 = 654
(u <= 654) else u, 0x044 bits 0..7 = 254 (t < -1) else t, 0x124 bits 16..23 = 0x20 (as 0x01C)
else t.
