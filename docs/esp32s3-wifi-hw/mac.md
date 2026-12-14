# MAC start-up and TX (ESP32-S3)

Source: trace of `esp32s3_wifi_scan` in QEMU (2026-12-14), ESP-IDF v6.0 libraries. The MAC
occupies three pages: `0x60033000` (MAC: filters, RX DMA, interrupts), `0x60034000` (TX slots,
PLCP, crypto key table) and `0x60035000` (WDEV: TSF, power, DMA state, RNG at 0x6003507C).

## Sequence (function level)

1. `pm_attach`: WDEV 0x028, 0x02C (TSF wake-up).
2. After the PHY: `wifi_reset_mac`, then `hal_mac_deinit`/`hal_mac_init` (MAC 0xCA0) around every
   channel change (`rom_mac_tx_chan_offset`).
3. `hal_init` (from `ic_set_interrupt_handler`): MAC 0xD14 bit 1, wait for bit 0; MAC 0xC34 = 0,
   MAC 0xC40 = 0xFFFFFFFF; `mac_txrx_init` (70 accesses), `hal_mac_rx_set_policy` per filter,
   `mac_rxbuf_init`/`mac_last_rxbuf_init` (RX DMA descriptors), `hal_mac_rate_autoack_init`,
   `hal_mac_disable_low_rate`, `hal_crypto_init`, `hal_attenna_init` (68), TSF from RTC
   (`hal_timer_update_by_rtc`), coexistence priorities (`hal_coex_pti_init`, `hal_set_*_pti`).
4. Interface up: `hal_mac_set_addr` (filter slots 0x040/0x044 and 0x048/0x04C hold the station and
   the SoftAP address: low four bytes, then the last two), `hal_mac_rx_set_policy`,
   `hal_mac_set_rxq_policy`, `ic_enable_rx`, `hal_enable_sta_tsf`, `hal_mac_set_bssid`
   (0x000/0x004, mask 0x020), `hal_crypto_disable`.
5. Probe request per channel: `ieee80211_set_tx_desc` → `ppTxPkt` → `lmacSetTxFrame` →
   `hal_mac_tx_config_timeout`, `mac_tx_set_plcp0/1/2`, `mac_tx_set_duration`,
   `mac_tx_set_htsig`, `mac_tx_set_txop_q`, `hal_set_tx_pti`, `hal_mac_tx_config_edca`,
   `hal_mac_txq_enable`.

The whole trace touches 103 MAC/WDEV registers in 535 accesses: the hardware interface of the
lower MAC is small; the bulk of `libpp` is queueing, timers and rate control.

## Own set-up and the board's reset values

`port/esp32s3/wifi/include/rtos/port/esp32s3/wifi/mac_init.hpp` replays the sequence above
without the libraries. Its masks come from the machine code of the functions named (every
read-modify-write keeps the bits the libraries keep): the board's reset values are not QEMU's
zeros. Measured on the board after the SYSCON WIFIMAC reset pulse (2026-12-14, the same on two
boots; the QEMU model starts with them since then):

| MAC offset | Reset value | Note |
|---|---|---|
| `0x080` | `1000000C` | mac_rxbuf_init clears bits 7..0 |
| `0x084` | `80000000` | reception on ... |
| `0x088` | `000C8000` | ... with a stale RX list at 0x3FCC8000: the set-up writes 0 |
| `0x09C` | `00000100` | hal_init replaces bits 15..0 |
| `0x0D8`..`0x0E4` | `00007960` | hal_init clears bits 8 and 11, mac_txrx_init bit 5 |
| `0x0F4`, `0x0F8` | `000000FF` | |
| `0x100`..`0x10C` | `87800000` | mac_txrx_init clears bits 31..16 |
| `0x114` | `000000FF` | mac_txrx_init clears bits 7..4 (the libraries leave `0F`) |
| `0x118` | `00E00000` | mac_txrx_init replaces bits 27..20 (bit 22 goes) |
| `0x2A8` | `00000020` | |
| `0x2B8` | `00000002` | |
| `0xC10`, `0xC14`, `0xC18` | `C00000F0`, `800000F0`, `000000F0` | |
| `0xC54` | `0FFF0FFF` | |
| `0xC5C`, `0xC60`, `0xC64` | `000FFFFF`, `00098000`, `3FC00000` | mac_rxbuf_init replaces the low 20 bits / the high 12 |
| `0xC6C` | `A1481D24` | |
| `0xC74` | `00000018` | |
| `0xC88` | `60124000` | mac_txrx_init clears bits 27..24 |
| `0xC94` | `00000060` | mac_txrx_init replaces bits 7..4 with 4 |

MAC2 0x100..0x314 (the TX queues' antenna words) are not reset (they read as RAM does).

## Registers seen

Generated from the trace (values are those of the QEMU run: station MAC 02:00:00:00:53:01).

| Address | Accessed by (first seen first) | Values written |
|---|---|---|
| `0x60033000` | hal_mac_set_bssid | 00000002 |
| `0x60033004` | hal_mac_set_bssid | 00000153 |
| `0x60033020` | hal_mac_set_bssid | ffffffff |
| `0x60033024` | hal_mac_rx_set_policy, hal_mac_set_bssid | 00000000, 0000ffff, 0001ffff |
| `0x6003302c` | hal_mac_rx_set_policy | 00000000 |
| `0x60033034` | hal_mac_rx_set_policy | 00000000 |
| `0x60033040` | hal_mac_set_addr | 00000002 |
| `0x60033044` | hal_mac_set_addr | 00000153 |
| `0x60033048` | hal_mac_set_addr | 00000002 |
| `0x6003304c` | hal_mac_set_addr | 00000253 |
| `0x60033060` | hal_mac_set_addr | ffffffff |
| `0x60033064` | hal_mac_rx_set_policy, hal_mac_set_addr | 00000000, 0000ffff, 0001ffff |
| `0x60033068` | hal_mac_set_addr | ffffffff |
| `0x6003306c` | hal_mac_rx_set_policy, hal_mac_set_addr | 00000000, 0000ffff, 0001ffff |
| `0x60033074` | hal_mac_rx_set_policy | 00000000 |
| `0x60033080` | mac_rxbuf_init | 00000000 |
| `0x60033084` | wifi_reset_mac, mac_txrx_init, ic_enable_rx, ic_set_vif | 00000000, 80000000 |
| `0x60033088` | mac_rxbuf_init | 3fc92598 |
| `0x6003309c` | mac_last_rxbuf_init, hal_init | 08000000, 08000001, 08000201, 08100201 |
| `0x600330d8` | mac_txrx_init, hal_init, hal_mac_rx_set_policy, hal_mac_set_rxq_policy | 00000040, 00000045, 00000155 |
| `0x600330dc` | mac_txrx_init, hal_init, hal_mac_rx_set_policy | 00000040, 00000045 |
| `0x600330e0` | mac_txrx_init, hal_init, hal_mac_rx_set_policy | 00000040, 00000045 |
| `0x600330e4` | mac_txrx_init, hal_init | 00000040, 00000045 |
| `0x60033100` | mac_txrx_init | 00000000, 01000000, 05000000 |
| `0x60033104` | mac_txrx_init | 00000000, 01000000, 05000000 |
| `0x60033108` | mac_txrx_init | 00000000 |
| `0x6003310c` | mac_txrx_init | 00000000 |
| `0x60033114` | mac_txrx_init | 00000000 |
| `0x60033118` | mac_txrx_init | 80000000, 81b00000 |
| `0x6003311c` | mac_last_rxbuf_init | 00003f00, 00003f7e |
| `0x60033120` | mac_last_rxbuf_init | 00023006 |
| `0x60033124` | mac_last_rxbuf_init | 00023006 |
| `0x60033128` | mac_last_rxbuf_init | 00023006 |
| `0x6003312c` | mac_last_rxbuf_init | 0002301c |
| `0x60033130` | mac_last_rxbuf_init | 0002301c |
| `0x60033134` | mac_last_rxbuf_init | 00023011 |
| `0x6003313c` | mac_last_rxbuf_init | 00000608 |
| `0x60033140` | mac_last_rxbuf_init | 00000808 |
| `0x60033144` | mac_last_rxbuf_init | 00008e88 |
| `0x60033148` | mac_last_rxbuf_init | 44004300 |
| `0x6003314c` | mac_last_rxbuf_init | 43004400 |
| `0x60033150` | mac_last_rxbuf_init | 00000001 |
| `0x60033158` | mac_last_rxbuf_init | 0000ffff |
| `0x6003315c` | mac_last_rxbuf_init | 0000ffff |
| `0x60033160` | mac_last_rxbuf_init | 0000ffff |
| `0x60033164` | mac_last_rxbuf_init | ffffffff |
| `0x60033168` | mac_last_rxbuf_init | ffffffff |
| `0x6003316c` | mac_last_rxbuf_init | 000000ff |
| `0x600332a8` | hal_attenna_init | 00000000, 00000020 |
| `0x600332ac` | hal_set_rx_active_pti, hal_set_rx_ack_pti | 00000000 |
| `0x600332b8` | mac_txrx_init | 00000002 |
| `0x60033400` | rom_mac_tx_chan_offset | 00000000 |
| `0x60033404` | hal_mac_disable_low_rate | 00090a0b |
| `0x60033408` | hal_mac_disable_low_rate | 00050100 |
| `0x6003340c` | hal_mac_rate_autoack_init | 19191919 |
| `0x60033410` | hal_mac_disable_low_rate | 00090a0b |
| `0x60033414` | hal_mac_disable_low_rate | 00050100 |
| `0x60033418` | hal_mac_rate_autoack_init | 00000000 |
| `0x60033800` | hal_crypto_init, hal_crypto_disable | 00030000 |
| `0x60033804` | hal_crypto_init | 00030000 |
| `0x60033808` | hal_crypto_init | 00000000 |
| `0x6003380c` | hal_crypto_init | 00000000 |
| `0x60033810` | hal_crypto_init | 00000000 |
| `0x60033814` | hal_crypto_disable | 00000000 |
| `0x60033840` | hal_crypto_init | 00000019 |
| `0x60033c10` | mac_txrx_init | 000000f0, 800000f0, c00000f0 |
| `0x60033c14` | mac_txrx_init | 000000f0 |
| `0x60033c18` | mac_txrx_init | 000000f0 |
| `0x60033c34` | hal_init | 00000000, 19a879e0 |
| `0x60033c40` | hal_init | ffffffff |
| `0x60033c54` | mac_txrx_init | 7fff0000, ffff0000 |
| `0x60033c5c` | mac_rxbuf_init | 000f8000 |
| `0x60033c60` | mac_rxbuf_init | 00084000 |
| `0x60033c64` | mac_rxbuf_init | 3fc00000 |
| `0x60033c6c` | mac_txrx_init, hal_init | 8080a000, 8080a100, 8080a300, 9080a300 |
| `0x60033c74` | mac_txrx_init | 00000008 |
| `0x60033c78` | mac_txrx_init | 00000003 |
| `0x60033c88` | mac_txrx_init | 00000000 |
| `0x60033c94` | mac_txrx_init | 00000040 |
| `0x60033ca0` | hal_mac_init, hal_mac_deinit | 00000000, 00ff1000 |
| `0x60033d04` | hal_mac_tx_config_timeout, hal_set_tx_pti, hal_mac_tx_config_edca | 0000000a, 0200000a, 0200200a |
| `0x60033d08` | mac_tx_set_plcp0, hal_mac_txq_enable | 00696c40, c0696c40 |
| `0x60033d14` | hal_init | 00000002 |
| `0x60034100` | hal_attenna_init | 00000000, 00000020 |
| `0x6003414c` | hal_attenna_init | 00000000, 00000020 |
| `0x60034198` | hal_attenna_init | 00000000, 00000020 |
| `0x600341e4` | hal_attenna_init | 00000000, 00000020 |
| `0x60034230` | hal_attenna_init | 00000000, 00000020 |
| `0x6003427c` | hal_attenna_init | 00000000, 00000020 |
| `0x600342c8` | hal_attenna_init | 00000000, 00000020 |
| `0x600342f8` | mac_tx_set_plcp1 | 00000031 |
| `0x600342fc` | mac_tx_set_plcp1, hal_set_tx_pti | 00000000, 00100000 |
| `0x60034310` | mac_tx_set_htsig | 00400000, 00400031 |
| `0x60034314` | hal_attenna_init, mac_tx_set_plcp1, mac_tx_set_plcp2, mac_tx_set_htsig ... | 00000000, 00000020, 00400020 |
| `0x60034318` | mac_tx_set_duration | 00000000 |
| `0x60035000` | phy_2448m_spur_pwr, scan_start_handler, ieee80211_set_tx_desc, ppTxPkt ... | (read only) |
| `0x60035024` | hal_timer_update_by_rtc | 02000000 |
| `0x60035028` | hal_set_sta_tsf_wakeup, hal_enable_sta_tsf | 00000000, 98000000 |
| `0x6003502c` | wep_encap | 00000001 |
| `0x60035058` | hal_timer_update_by_rtc | 0002d2d2 |
| `0x60035084` | hal_coex_pti_init | 00000002 |
| `0x60035094` | hal_set_wifi_default_pti | 00000000 |
| `0x6003509c` | set_chan_freq_hw_init | 0c800000 |
