# ESP32-S3 Wi-Fi without Espressif's libraries: inventory and plan

Goal: replace the binary Wi-Fi libraries (`libnet80211`, `libpp`, `libphy`, `libcoexist`,
`libcore`) and the WPA supplicant behind the shim of `docs/esp32s3.md` (stage 4) step by step with
rto5s code: C++26, MIT, no heap, configuration at compile time, testable on the host and in QEMU.
This document refines stage 4, step 2 ("reverse engineering, piece by piece") of `docs/esp32s3.md`.

State: 2026-12-14, decisions taken (below); phase 0 under way: QEMU traces the radio registers and
runs `esp_wifi_start` and a scan of the unmodified libraries to the end (`docs/esp32s3-wifi-hw/`).

## What the shim carries today

Measured on `esp32s3_wifi_scan` (map file, ESP-IDF v6.0 libraries):

| Library | Code linked (flash) | Role |
|---|---|---|
| `libnet80211` | ~122 KB | upper MAC: scan, auth/assoc, BSS state machines, key handling towards the supplicant, power save policy |
| `libpp` | ~57 KB | lower MAC: `hal_*` register layer, TX/RX DMA, queues, `ppTask`, rate control (`RC_*`) |
| `libphy` | ~32 KB | RF: channel set-up, calibration, TX power, temperature tracking (most of the PHY is in the ROM, `rom_*`) |
| `libcore`, `libcoexist` | < 1 KB linked | glue; coexistence is not linked (no BLE) |
| supplicant (BSD, compiled from ESP-IDF) | separate | WPA2-PSK 4-way handshake, PMF |

Plus: a heap of 35 KB in 34 blocks after init, peak 66 KB of 96 KB in `wifi_web`
(`rtos::foreign::Heap`), one Wi-Fi task at FreeRTOS priority 24, an ETSTimer thread, the OS
table with 118 entries, and 99 ROM functions the libraries call.

## Hardware the libraries touch

`tools/wifi_blob_inventory.py` lists, per 4 KB MMIO page, the functions whose literal pools name
an address there (a lower bound: base-plus-offset accesses show only the base):

| Page | Name (ESP-IDF `reg_base.h`) | Users |
|---|---|---|
| `0x60033000` | not in `reg_base.h`: **Wi-Fi MAC** | libpp 52 functions/90 addresses, ROM 42 (`hal_mac_init`, `hal_enable_mac`, BA sessions, beacon filter, interrupts) |
| `0x60034000` | not in `reg_base.h`: **MAC TX/PLCP, crypto key table** | libpp 12 (`hal_crypto_set_key_entry`, ...), ROM 11 (`mac_tx_set_plcp1/2`, `mac_tx_set_htsig`, `hal_mac_tx_set_ppdu`) |
| `0x60035000` | not in `reg_base.h`: **WDEV**: TSF/TBTT, power, DMA state, RNG (`WDEV_RND_REG`) | libpp 46, libnet80211 25, ROM 26 (`lmacTxFrame`, `hal_get_sta_tsf`) |
| `0x60006000`, `0x60005000` | FE, FE2 (front end) | libphy 25, ROM 28 (`rom_fe_reg_init`, IQ estimation, DAC rate) |
| `0x6001C000`, `0x6001D000` | NRX/AGC, BB | libphy 22, ROM 27 + 13 (`rom_agc_reg_init`, `rom_bb_reg_init`, noise floor, BB watchdog) |
| `0x6000E000` | regi2c master (analog: BBPLL, RF PLL, SAR) | libphy 21, ROM 28 (`rom_i2c_*`, `rom_phy_bbpll_cal`) |
| `0x60026000` | SYSCON (`WIFI_CLK_EN`, `WIFI_RST_EN`) | libphy 5, the shim's `phy_enable` |

The MAC block sits at the same addresses as on the classic ESP32 (its `0x3FF73000` mirrors
`0x60033000`), so the esp32-open-mac findings are a starting point, not an answer: descriptor
layouts differ (see below).

ESP-IDF's own headers cover only the PHY power-down bits (`bb_reg.h`, `fe_reg.h`, `nrx_reg.h`);
there is no TRM chapter and no SVD for the MAC.

## Prior work: esp32-open-mac

- Project (Jasper Devreker and others, Ghent University), MIT:
  <https://github.com/esp32-open-mac/esp32-open-mac>, blog <https://esp32-open-mac.be/>,
  first write-up <https://zeus.ugent.be/blog/23-24/open-source-esp32-wifi-mac/>.
- Done there for the **classic ESP32** (and the S2 in the Rust HAL `esp-wifi-hal`): TX and RX of
  frames with their own DMA descriptor handling, hardware auto-ACK, channel and rate switching, TX
  power, the MAC's address filters; WPA2 with the hardware crypto engine (post 0010); an async
  Rust 802.11 stack (FoA).
- Still from the blobs there: the whole hardware **initialization** (`esp_phy_enable`: RF
  calibration, MAC init, filters, buffers, ACK policy) and power save.
- ESP32-S3: not supported on `esp-wifi-hal` main. A third-party PR (#23, Sept 2026) claimed a
  working S3 port and was closed unmerged; two RX DMA fixes were taken from it. Its description
  names the S3 differences: a 48-byte RX header, a TX descriptor stride of 0x4C, other PLCP2
  fields, HT20/short-GI encoding, other DMA register offsets and status bits. Unverified, but a
  list of what to check first.
- Method there: Ghidra with an Xtensa module, a QEMU fork that logs every Wi-Fi MMIO access
  with a stack trace, JTAG, and an RF-shielded bench (USB Wi-Fi adapter, 60 dB attenuators).
- `esp-wifi-hal` has no license file: rto5s takes no code from it, only facts. The maintainers
  have asked not to receive AI-generated contributions; rto5s does not send any there.

## Legal frame

Not legal advice; the points that decide the method:

1. **The libraries are Apache-2.0 in object form** (`LICENSE` and `README.rst` of
   `esp32-wifi-lib`, `esp-phy-lib`, `esp-coex-lib`: "the license text refers to this as 'Object'
   form"). Apache-2.0 grants the right to reproduce, analyse and prepare derivative works; it has
   no reverse-engineering ban. So disassembly is permitted by the licence itself; Art. 6 of
   Directive 2009/24/EC (§ 69e UrhG, decompilation for interoperability) is not needed as a
   justification, and its narrower conditions do not bind us.
2. **The licence of our code.** Code translated from a library is a derivative work: allowed,
   but it must carry the Apache-2.0 notice and a change notice (§ 4), file by file. MIT and
   Apache-2.0 combine without conflict, so even a slip would not make rto5s undistributable.
   The goal is still plain MIT files, which needs the method below.
3. **The ROM** (`esp32s3_rev0_rom.elf` from esp-rom-elfs) is part of the chip. Calling ROM
   functions copies nothing; rto5s may keep calling them for as long as it wants, at no flash
   cost.
4. **Radio regulation.** Our own MAC/PHY code changes how the device transmits. Before rto5s
   transmits on its own (phase 2), the RED essentials have to hold: channels and TX power from
   the regulatory table (EU: channels 1-13, 20 dBm EIRP), EN 300 328 medium access (the MAC's
   EDCA/CCA, which we configure, not replace), and from 1 Aug 2025 Delegated Regulation
   (EU) 2022/30 for internet-connected radio equipment. Bench tests transmit only shielded or
   at minimum power.

## Method: specification first, code from the specification

A full clean room (two separate people) is not possible here and, given point 1, not needed. The
discipline that keeps the new files MIT:

- **Analysis produces behaviour, not code**: register addresses, bit meanings, sequences ("write
  A, wait for bit B, then C"), descriptor layouts and constants are recorded in
  `docs/esp32s3-wifi-hw/*.md` (one file per block: MAC, WDEV, TX/PLCP, crypto, DMA descriptors,
  PHY sequences), each fact with its source: trace, ROM symbol, esp32-open-mac post, measurement.
  Facts and interfaces are not protected; expression is.
- **Sources of facts**, in this order: traces of the unmodified libraries (QEMU MMIO trace,
  register dumps on the board), symbol names and their call graph, esp32-open-mac's
  publications, and only where those don't answer, reading the disassembly (Ghidra on the ELF
  objects and the ROM ELF; Espressif's ELFs keep function names).
- **Code is written from the docs** in rto5s style (register structs, `constexpr` encodings with
  host tests, compile-time config), never as a translation of a disassembled function. No
  disassembly listings go into the repository; the tools only print symbols, addresses and
  constants.
- If a sequence cannot be understood (RF calibration), its code is kept as assembly with the
  calls to the outside redirected, in an Apache-2.0 file (decision 1 below); ROM functions are
  called.

## Plan

Every phase ends with a working Wi-Fi station on the board and keeps the previous path buildable
until the new one passes the same tests.

**Phase 0: instrumentation (no behaviour change).**
- QEMU (`emulation/qemu-esp32/patches`): a trace device on `0x60033000..0x60035FFF`, FE/FE2,
  NRX/BB and the regi2c master: logs every access with PC and the caller's symbol. Its first use
  is the trace of `esp_wifi_init_internal` in the existing `esp32s3_wifi_init_qemu`.
- Board: a register dump of the MAC pages after `esp_wifi_start` and after association (the
  "golden state"), compared run to run to separate configuration from status bits.
- `tools/wifi_blob_inventory.py` (done), extended to the call graph: which `hal_*`/ROM
  functions each `esp_wifi_*` entry reaches.
- Output: `docs/esp32s3-wifi-hw/` with the MAC interrupt, the RX/TX DMA descriptor formats on the
  S3, the TX slot registers, the address filters.

**Phase 1: own lower data path, blobs still initialise.**
- The libraries start the radio (`esp_wifi_start`, channel set), then rto5s takes the MAC
  interrupt and its own static RX/TX descriptors (as esp32-open-mac does on the ESP32): raw
  802.11 TX/RX, auto-ACK, address filter, channel and rate.
- A `RawWifi` interface (monitor and injection) with a compile-time config.
- Tests: descriptor encodings as host tests; QEMU model of the MAC DMA (frames in and out
  through a socket, like the USB host script of patch 0033), so a self-test runs without a radio;
  on the board, frames against a PC adapter (see "Testing").

**Phase 2: own upper MAC for a station, `libnet80211` goes.**
- Scan (active/passive), authentication, association, the station state machine, beacon loss,
  rate control (Minstrel-like, host-tested), as `NetDriver` behind `wifi::Station`'s interface.
- Keys: CCMP in the MAC's crypto engine (`hal_crypto_set_key_entry` → the key table at
  `0x60034000`; esp32-open-mac post 0010 for the ESP32), software CCMP (AES unit) as fallback
  and as test reference.
- 4-way handshake and PMF: decision below (keep ESP-IDF's supplicant or own EAPOL on wolfCrypt).
- The heap goes with it: all buffers static. Flash saving about 120 KB.

**Phase 3: own MAC initialization, `libpp` goes.**
- `hal_mac_init` and the rest of `ppTask`'s set-up from the phase-0 traces, checked by
  comparing the register state with the golden state; ETSTimer and the Wi-Fi task disappear.
  The OS table and `adapter.hpp` are then only needed by `libphy`.

**Phase 4: PHY.**
- First: `libphy` alone behind a minimal adapter (the few OS calls it makes).
- Then the parts that are configuration (channel table, TX power, init data, the start-up order
  of `docs/esp32s3-wifi-hw/phy.md`) in rto5s; the ROM's `rom_*` functions are called (no flash
  cost). The calibration routines of `libphy` (TX DC, IQ, PLL, power detector) are written from
  their documented behaviour where the trace explains them, otherwise taken over as assembly
  (decision 1); the comparison is the register state and, on the board, the calibration results
  of both versions side by side. `libphy` is then gone.

Later: SoftAP, power save (TBTT, modem sleep with the tickless idle of 66e3296), BLE.

## Power save (modem sleep)

Since 2026-12-16 the own upper MAC sleeps between beacons, as ESP-IDF's modem sleep does
(`WIFI_PS_MIN_MODEM` / `WIFI_PS_MAX_MODEM`); chip independent in `include/rtos/wifi/link.hpp`
and `power_save.hpp`, the radio side in `port/esp32s3/wifi/.../radio.hpp` (used by `esp32s3_io`
and `esp32s3_webmanager`).

- **Protocol** (IEEE Std 802.11-2020, 11.2.3): once the link is up and has been quiet for
  `power_save_awake_ms` (100 ms; the first 2 s after link-up always awake), a Null frame with PM 1
  goes to the AP; only when it is acknowledged does the receiver go off. It comes on
  `power_save_wake_lead_ms` (3 ms) before the next beacon the station listens to, waits up to
  `power_save_beacon_wait_ms` (10 ms) for it and reads the TIM: its own AID set - a PS-Poll per
  buffered frame (More Data: one more), after 3 unanswered PS-Polls a Null frame with PM 0
  instead (`power_save_ps_poll = false`: always that); the group bit of a DTIM - receive until a
  group frame without More Data, at most 20 ms after the last; nothing - asleep again. Sending
  wakes the station: data frames carry PM 0, the AP sends at once from then on, until the station
  has been quiet for `power_save_awake_ms` again.
- **Which beacons**: `min_modem` every DTIM; `max_modem` every `listen_interval` beacons (3,
  announced in the association request), on DTIM beacons when the DTIM period divides it -
  otherwise group frames of the DTIMs in between are lost (as in ESP-IDF).
- **Beacon times** (`BeaconClock`): the TBTT on the station's clock is the beacon's reception
  time (kernel milliseconds less its age from the RX header's timestamp, WDEV 0x000) less
  timestamp mod beacon interval. Beacons are only ever late, so the clock takes an earlier one at
  once and moves towards later ones by 1/16 (clock drift). A beacon more than a quarter interval
  off, or with another DTIM count, starts it over. A missed beacon is waited for at the next
  wake-up; after 4 in a row the receiver stays on until one comes.
- **Link loss** (`Link::loss_reason()`, with and without power save). A deauthentication or
  disassociation ends the link at once; besides that it ends when
  * nothing (beacon, data frame) came from the AP for `beacon_timeout_ms` (6 s, as ESP-IDF),
  * the AP's TSF went backwards by more than 1 s: it restarted and knows the station no longer.
    Its beacons look like before, so they alone kept the link "up" (2026-12-18, hostapd
    restarted: at least 55 s, until a reset),
  * the AP acknowledged none of at least 10 Null frames with PM 1 for `beacon_timeout_ms`.

  After a keep-alive Null frame the receiver stays on for `group_wait_ms`: an AP that dropped the
  station answers with a deauthentication a few ms after the ACK. `web::DualWifiControl` then
  joins again (3 times from the last scan) and reports a failure; the Wi-Fi manager's retry 30 s
  later scans first, so that an AP that came back on another channel is found. Tests:
  `WifiLinkLoss` in `wifi_power_save_test.cpp`, `WifiDualControl.FindsTheNetworkAgainOnAnotherChannel`.
  On the board (2026-12-19, `esp32s3_io`, hostapd on an MT7921 killed without a
  deauthentication), each time followed by 10 of 10 pings:

  | AP | noticed | connected again |
  |---|---|---|
  | back at once, same channel | as soon as it beaconed ("access point restarted") | 3 s after that |
  | silent for 15 s | after 6 s ("no beacons") | 23 s after its return (the manager's retry) |
  | back at once on channel 6 instead of 11 | after 6 s ("no beacons") | 6 s after that |
- **Missed beacons on a busy channel** (2026-12-18/19, Fritzbox on channel 1 at -83 dBm at the
  board, several other networks on that channel): the station missed 21 % of the beacons. The power save is not the
  cause. With the receiver always on (`power_save = none`) 43 % and 32 % were missing in two
  minutes; `esp32s3_wifi_diag`, which only listens, received 54-78 % in 10 s rounds with the own
  PHY and 46-74 % with libphy. An independent monitor (MT7921, -71 dBm) captured 55 % and 48 % of
  them at the same times. The captured beacons came 0.4 ms after their TBTT (more than 3 ms late:
  3 of 175), well inside the window from `power_save_wake_lead_ms` to `power_save_beacon_wait_ms`.
  So the beacons are lost on the air (collisions, weak signal); another channel for the AP helps,
  other driver settings do not. On a quiet channel 11 the same firmware missed 3 of 528.
- **Radio** (`Adapter::radio_sleep` / `radio_wake`, ESP-IDF's `esp_phy_disable` / `esp_phy_enable`
  for the Wi-Fi modem): PHY digital registers saved, `phy_close_rf`, the Wi-Fi/BT common modem
  clocks gated (the MAC keeps its state, its microsecond clock stands); back: clocks,
  `phy_wakeup_init`, the registers, the PLL tracking when its second is due, an RX list reload.
  Unlike `esp_phy_disable` the temperature sensor stays powered (the application reads it). The
  radio refuses to sleep while a frame is on the air; `Dual` refuses while its access point is
  open or a scan runs (the station then stays awake with PM 0).
- **Configuration**: `rto5s_config::wifi` (docs/configuration.md); default `min_modem`, as
  ESP-IDF. A radio without `set_receiver` (QEMU firmware, the cycle test) compiles it out.
- **Tests**: `tests/wifi_power_save_test.cpp` against a scripted AP that buffers as 11.2.3 asks
  (PS-Poll, More Data, group frames behind the DTIM, late beacons, a silent AP and a restarted one,
  max_modem, Null-frame retrieval, a refused sleep); `WifiDualPowerSave` in `wifi_dual_test.cpp`
  (asleep only while the access point is closed). Found on the way: the own access point beaconed
  every 102 ms instead of at the TBTTs of its TSF (102.4 ms) - a station in power save computes
  the TBTTs from the timestamps and missed most of its beacons; it now beacons at the TBTTs.
  In QEMU, `esp32s3_wifi_radio_qemu` (`apps/esp32s3/wifi_radio.cpp`) drives `wifi::Radio`'s modem
  sleep on the own PHY: 30 times receiver off and on, the modem clocks gated while off (the model
  receives nothing then, patch 0037), the simulated access point's beacons after every wake-up,
  a frame sent while asleep wakes the radio and completes. The association with power save
  needs an access point that answers; QEMU replays a pcap, so that part runs on the host only.
- **Measured on the board** (2026-12-17, ESP32-S3 board `esp32s3_io`, open lid, room air): a
  Windows 11 mobile hotspot as access point (2.4 GHz, channel 1, WPA2; it runs on the PC's Intel
  AX201 - the ALFA AWUS036AXML's MediaTek driver 1.0.0.68 has no Wi-Fi Direct group owner, which
  the hotspot needs). The hotspot announces DTIM period 3; Windows offers no setting for it, so
  `min_modem` and `max_modem` (listen interval 3) listen to the same beacons here. Three runs of
  20 minutes, one after the other, each: the chip temperature over OPC UA every 15 s, a ping
  every 4 s (300, 1 s timeout), the HTTPS start page every minute. The variants were built from
  the same sources with the configuration overridden in their own build trees.

  | | `none` | `min_modem` (lead 3 ms) | `min_modem`, lead 4 ms |
  |---|---|---|---|
  | chip temperature, mean of the last 5 min | 45.7 °C | 41.0 °C | 39.9 °C |
  | receiver off | 0 % | 84 % | 83 % |
  | ping min / median / p90 / max | 2 / 3 / 5 / 48 ms | 2 / 213 / 261 / 544 ms | 2 / 262 / 288 / 486 ms |
  | pings without answer within 1 s | 0 / 300 | 5 / 300 | 4 / 300 |
  | HTTPS start page answered, mean time | 20 / 20, 94 ms | 20 / 20, 324 ms | 20 / 20, 277 ms |
  | beacons / missed (20 min) | - | 3021 / 1 | 3042 / 7 |
  | PS-Polls sent / frames fetched with them | - | 1246 / 1145 | 1227 / 1124 |
  | radio wake-up mean (max) | - | 407 (533) µs | 401 (532) µs |

  Power save takes about 5 °C off the chip temperature with the receiver off 84 % of the time.
  The ping latency follows the DTIM: a frame for the station waits in the access point until the
  next DTIM beacon (300 ms), hence the median of about 200 ms; a ping that arrives while the
  station is awake (it sent within the last 100 ms) is answered in 2-3 ms, as without power save. Waking 4 ms instead of 3 ms
  before the beacon brought no gain (more missed beacons, within the noise; the temperature
  difference to the 3 ms run is within the room's drift between runs), so the default stays 3 ms.
  For comparison, the firmware before power save on the home router (2026-12-16, other room
  temperature and channel): 53.0 °C saturated, ping median 7 ms.
- **Compared with ESP-IDF's modem sleep** (2026-12-17, same board, hotspot and DTIM 3, runs of
  20 minutes in the order IDF none, rto5s none, IDF min_modem, rto5s min_modem). The ESP-IDF
  side is a minimal ESP-IDF v6.0 station (`esp_wifi_set_ps`, listen interval 3, 240 MHz, no
  DFS, no light sleep, 20 dBm as rto5s) that prints the chip temperature (`temperature_sensor`,
  range -10..80 °C - the same conversion and range as rto5s' `TemperatureSensor`) and
  `esp_wifi_statis_dump` over the console; it answers only pings, while rto5s also served the
  OPC UA reads (every 15 s) and the HTTPS start page (every minute).

  | | IDF `none` | rto5s `none` | IDF `min_modem` | rto5s `min_modem` |
  |---|---|---|---|---|
  | chip temperature, mean of the last 5 min | 41.5 °C | 49.4 °C | 30.5 °C | 38.9 °C |
  | radio off | 0 % | 0 % | 96.3 % (`sleept/totalt`) | 93 % |
  | ping min / median / p90 / max | 1 / 3 / 4 / 42 ms | 2 / 2 / 4 / 27 ms | 8 / 296 / 307 / 348 ms | 2 / 206 / 280 / 590 ms |
  | pings without answer within 1 s | 0 / 300 | 0 / 300 | 0 / 300 | 7 / 300 |
  | beacons expected / received | - | - | 3921 / 3933 | 2981 received, 19 missed |
  | entering power save (Null PM 1) / leaving it (Null PM 0) | - | - | 341 / 324 | 3803 sleeps, 843 PS-Polls, 310 Null PM 1 unacknowledged |

  What the two do differently (ESP-IDF from `wifi-performance-and-power-save.rst`, the `esp_wifi`
  Kconfig and the counters above; the blob itself is not read):

  | | rto5s | ESP-IDF v6.0 |
  |---|---|---|
  | buffered unicast frames | PS-Poll per frame (Null PM 0 after 3 unanswered) | Null PM 0, awake, Null PM 1 later (null0/null1 counters, no PS-Poll counter) |
  | awake after own traffic | 100 ms after the last unicast frame | at least 50 ms (`ESP_WIFI_SLP_DEFAULT_MIN_ACTIVE_TIME`), renewed by traffic |
  | answer to a ping in power save | at once while the station is awake from other traffic (min 2 ms), otherwise after the next DTIM (median 206 ms) | after the next DTIM (min 8 ms, median 296 ms; the ESP-IDF firmware had no other traffic) |
  | group frames after a DTIM | until a group frame without More Data, at most 20 ms after the last | 15 ms (`ESP_WIFI_SLP_DEFAULT_WAIT_BROADCAST_DATA_TIME`), renewed by More Data |
  | wake-up before the beacon | 3 ms, beacon clock from the timestamps | not documented (inside the blob) |
  | beacon wait / loss | 10 ms; after 4 missed in a row the receiver stays on | not documented by default; with `ESP_WIFI_SLP_BEACON_LOST_OPT` 10 TU and 3 in a row |
  | keep-alive | none at the time of this comparison; since then a Null frame with PM 1 after 10 s without TX (`power_save_keepalive_ms`) | Null frame after 10 s without TX (`ESP_WIFI_SLP_DEFAULT_MAX_ACTIVE_TIME`) |
  | awake time per wake-up | about 21 ms per DTIM interval on average (7 % of 300 ms) | 11 ms (`waket/wake`) |

  **Why rto5s runs 8 °C warmer already without power save** - the digital power settings, read
  from both firmwares at run time on the board (same addresses, ESP-IDF v6.0 `system_reg.h`,
  `syscon_reg.h`, `rtc_cntl_reg.h`): rto5s boots straight from the ROM and leaves the reset
  values that ESP-IDF's `rtc_init` (`esp_hw_support/port/esp32s3/rtc_init.c`) and
  `esp_perip_clk_init` (`esp_system/port/soc/esp32s3/clk.c`) change at start-up:

  | register | ESP-IDF | rto5s | meaning |
  |---|---|---|---|
  | `SYSTEM_CPU_PER_CONF` | 0x06 | 0x0E | `CPU_WAIT_MODE_FORCE_ON` set in rto5s: the CPU clock keeps running in `waiti` |
  | `SYSCON_CLKGATE_FORCE_ON` | 0 | 0x3FFF | ROM and SRAM clocks forced on (no automatic clock gating) |
  | `SYSCON_MEM_POWER_UP` | 0 | 0x3FFF | ROM and SRAM forced powered |
  | `RTC_CNTL_REG` | 0x103FC000 | 0xA0000000 | rto5s: regulator and digital boost (`DBOOST_FORCE_PU`) forced on; ESP-IDF: boost forced off |
  | `SYSTEM_PERIP_CLK_EN0` / `_EN1` | 0x7100E007 / 0x400 | 0xF9C1E26F / 0x606 | unused peripherals clocked in rto5s |
  | `SYSTEM_PERIP_RST_EN0` | 0x8EFF1FF8 | 0 | ESP-IDF holds the unused ones in reset |
  | `SYSCON_WIFI_CLK_EN` | 0xFFFFDFDF | 0xFFFFFFFF | rto5s also clocks the BT part |
  | `SYSTEM_CORE_1_CONTROL_0` | 0x2 (core 1 runs) | 0x4 (core 1 in reset) | not a cause: rto5s' second core is off |

  CPU clock (240 MHz), APB (80 MHz), flash clock (`SPI_MEM_CLOCK` 0x80000000 on both) and the
  maximum TX power are the same. The missing start-up gating costs in both modes; with power save
  on, the chip also spends more time awake per DTIM (PS-Poll exchanges, 100 ms awake time). In the
  repeated rto5s `min_modem` run 310 Null frames with PM 1 went unacknowledged (40 at noon), OPC UA
  sessions dropped four times and the HTTPS page took 3.7 s on average (0.3 s at noon) - a
  robustness question for the power-save state machine that this comparison found, not answered
  here.
- **ESP-IDF's start-up power settings in rto5s, and the power-save fixes** (2026-12-17 evening).
  `port/esp32s3/include/rtos/port/esp32s3/power.hpp` (`power::startup<StartupPower>()`, called by
  `startup.cpp` after the watchdogs) does what `rtc_init` (clkctl/pwrctl with
  `RTC_CONFIG_DEFAULT`) and the power-on branch of `esp_perip_clk_init` do: CPU clock gated in
  `waiti`, ROM/SRAM/cache/SPI0-1 clocks and power not forced, regulator, XTAL/BBPLL and RTC
  domains not forced, digital boost forced off, the unused peripherals unclocked and in reset,
  BT clock and LP clock selection as ESP-IDF, the Wi-Fi/BT domain off until the Wi-Fi adapter
  turns it on. Each part can be switched off in `StartupPower`. The drivers turn on their own
  clocks and resets. The modem's baseband/front-end registers of `rtc_sleep_pu` are left to the
  PHY. Read back on the board, the registers of the table above now have ESP-IDF's values
  (`SYSTEM_CPU_PER_CONF` 0x06, `SYSCON_CLKGATE_FORCE_ON` 0, `SYSCON_MEM_POWER_UP` 0,
  `SYSTEM_PERIP_CLK_EN0` 0x71006207, `SYSCON_WIFI_CLK_EN` 0xFFFFDFDF).

  Power save (`include/rtos/wifi/link.hpp`, host tests `LostAckOfNullFrameDoesNotStrandFrames`,
  `TimWhileAwakeWakesTheAp`, `KeepAliveWhileAsleep`): a Null frame with PM 1 whose ACK does not
  come is followed by one with PM 0. The AP may have received it and then buffer for a station
  that stays awake and does not read the TIM. A beacon whose TIM names the station while it is
  awake does the same. After `power_save_keepalive_ms` (10 s, as ESP-IDF) without sending, the
  station sends a Null frame with PM 1 after a beacon.

  Re-measured on the same hotspot (20 minutes each, same load as above):

  | | rto5s `none` | rto5s `min_modem` | before (rto5s `none` / `min_modem`) | ESP-IDF (`none` / `min_modem`) |
  |---|---|---|---|---|
  | chip temperature, mean of the last 5 min | 48.3 °C | 38.8 °C | 49.4 / 38.9 °C | 41.5 / 30.5 °C |
  | radio off | 0 % | 81-83 % under the measurement load, 97 % without it | - / 93 % | - / 96.3 % |
  | ping median / p90 / max, lost | 8 / 27 / 59 ms, 0 / 291 | 234 / 270 / 458 ms, 0 / 297 | 2 / 4 / 27 ms, 0 / 300 - 206 / 280 / 590 ms, 7 / 300 | 3 / 4 / 42 ms, 0 - 296 / 307 / 348 ms, 0 |
  | beacons missed | - | 2 of 3376 | - / 19 | - |
  | Null PM 1 unacknowledged | - | 62 | - / 310 | - |
  | OPC UA reconnects | 0 | 1 | - / 4-5 | - |
  | HTTPS answered, mean | 18 / 22, 1.4 s | 16 / 24, 2.7 s | 21 / 21, 0.09 s - 19 / 21, 3.7 s | not served |

  What this shows:
  * The start-up settings are not the cause of the 8 °C: with ESP-IDF's register values rto5s
    runs 1 °C cooler without power save and the same with it. The CPU load is not the cause
    either. A firmware that sums `CCOUNT` around `waiti` (CPU clock gating off for the
    measurement) counted 0.1-0.4 % busy under the measurement load. About 1050 wake-ups from
    `waiti` per second come from the 1 kHz `CCOMPARE0` tick and about 100 per second from the
    network thread. The remaining difference must be in the radio's analog part or the PHY
    settings (open).
  * Lost ACKs of Null PM 1 frames are down from 310 to 62, OPC UA dropped once instead of four
    or five times, and no ping was lost. The HTTPS failures are not a power-save effect: the
    `none` run had them too. The hotspot conditions were worse than at noon: the PC's own WLAN
    link was on 5 GHz channel 36 while the hotspot ran on channel 1, and the AX201 time-shares
    its radio between the two. The jitter (ping p90 27 ms without power save) and the HTTPS
    stalls after the TLS handshake (`curl`: handshake 0.4-0.65 s, then a 15 s gap) fit that. A
    hotspot that Windows starts on battery stays throttled after mains power returns. Then
    even the committed firmware missed 80 % of the beacons. Restart the hotspot on mains power
    before measuring.
- **PHY, RF and analog settings compared** (2026-12-17 evening, same hotspot, both firmwares
  connected without power save; each read twice a minute apart, values that changed between the
  two reads left out). Read: FE2 (0x60005000), FE (0x60006000), 0x6001C000-0x6001DFFF (NRX, BB),
  SYSCON, RTC_CNTL, the analog I2C master (0x6000E000) and registers 0-15 of the analog I2C
  blocks 0x60-0x6F through the ROM's `rom_i2c_readReg`. Of 883 non-zero words, 52 change on their
  own and 112 differ stably:

  | where | rto5s against ESP-IDF |
  |---|---|
  | NRX, BB | the same |
  | FE TX gain tables (0x60006014-0x30, repeated every 0x200) | every rate's entry 2 steps higher (TX power, matters only while sending) |
  | other FE words (0x6000607C, 0x600060CC, 0x60006120, ...) | a few RX/TX settings, not identified |
  | RTC_CNTL | wait timers, `CLK_CONF` (8 MHz RC trim and divider), brown-out detector (on in ESP-IDF), watchdog, store registers |
  | SYSCON | `WIFI_RST_EN` (ESP-IDF holds the BT blocks in reset), flash access ranges |
  | analog `I2C_DIG_REG` (0x6D) reg 13 | `XPD_RTC_REG`, `XPD_DIG_REG` on (reset value); ESP-IDF's `rtc_init` turns them off |
  | analog `I2C_ULP` (0x61) reg 5, 6 | ESP-IDF forces the bandgap O-code (`EXT_CODE` 0x64, `IR_FORCE_CODE`) and sets the brown-out threshold |
  | analog block 0x6A reg 4-6, 0x62, 0x67, 0x6B | small differences, no ESP-IDF header names them |

  Both run the PHY's periodic tracking (PLL capacitor, ULP code, TX power over temperature, once
  a second; rto5s in `phy_track.cpp`). rto5s sends every frame at 1 Mbit/s DSSS (the data path's
  default rate); ESP-IDF sends data at higher rates. Estimated from the page size, not measured:
  under the measurement load that is less than 2 % of the time on air, a few mA.

  Experiment (rto5s without power save, 30 minutes in one run, the changes made at run time):
  0-10 min as is, plateau 49.0-49.5 °C; from 10 min `XPD_RTC_REG`/`XPD_DIG_REG` off and the
  O-code as in ESP-IDF, 50.3-50.8 °C; from 20 min block 0x6A reg 4-6 as in ESP-IDF, 50.3-50.8 °C.
  Neither lowers the temperature; the step at 10 min looks like the sensor's reference moving
  with the O-code. So none of the settings that differ explains the 8 °C. The offset stays the
  same whether the receiver is on all the time or off 83-96 % of it, which points to a constant
  load or to the reading itself, not to the radio. Switching firmwares while the chip is warm
  (rto5s 50.3 °C, 40 s later ESP-IDF 46.5 °C and falling to 43.5 °C) does not settle that
  either. An external measurement is still needed: the supply current, or a thermocouple on
  the module. The settings above are not taken into rto5s.

  The temperature reading itself is the same in both. rto5s' `TemperatureSensor` follows ESP-IDF
  v6.0's `temperature_sensor` step by step:
  * the formula: `0.4386 raw - 27.88 offset - 20.52`;
  * the eFuse calibration: `TEMP_CALIB` in `RD_SYS_PART1_DATA4[12:4]`, sign bit 8, only with
    `blk_version_major` (bits 1:0 of the same word) not 0;
  * the range: -10..80 °C, DAC 15, offset 0;
  * the power-up, clock, reset and read sequence.

  Read back on the board in both firmwares, the range's DAC register (analog block 0x69,
  register 6) holds 0x2F, the same range. ESP-IDF reads that register back before each
  conversion; the Wi-Fi PHY, which also reads the sensor, leaves it as it is. The only
  difference is ESP-IDF's forced O-code, and with it rto5s read about 1 °C more (experiment
  above). So the 8 °C are not a difference in the reading.

  Nor are the RGB LED and its driver the cause. The test ran in one 30-minute run on the same
  hotspot, rto5s without power save, each change made at run time:

  | minutes | change | temperature |
  |---|---|---|
  | 0-10 | as is, LED dim green | 50.3 °C |
  | 10-20 | LED black (WS2812 on GPIO48) | 50.8 °C |
  | 20-30 | also the RMT's clock off and the RMT held in reset; GPIO48 an input without pull | 50.3-50.8 °C |

  The firmware uses neither USB OTG nor PSRAM.
- **The cause of the 8 °C: core 1 in reset keeps the CPU clock running** (2026-12-18). Found with a
  USB power meter (Alientek C2 Pro, read over Bluetooth LE) between the PC and the board's USB
  serial port; currents at 5.09 V, for the whole board. With the chip held in reset the board
  takes 10.6 mA. Both firmwares at 240 MHz on the same hotspot, connected, no open connections:

  | | ESP-IDF v6.0 | rto5s before | rto5s, core 1 parked |
  |---|---|---|---|
  | without power save (RGB LED off) | 112.2 mA | 146.5 mA | 113.4 mA |
  | modem sleep, mean (rto5s with the LED on, about 2 mA) | 51.8 mA | 89 mA (Klaus's network) | 53.8 mA |
  | modem sleep, between the beacons (the same) | 50 mA | 85 mA | 52 mA |

  rto5s ran on core 0 only and left core 1 as the ROM-direct boot leaves it: held in reset, clock
  gate off. In that state the CPU clock does not stop in core 0's `waiti`, although the clock gate
  (`SYSTEM_CPU_WAIT_MODE_FORCE_ON` = 0, power.hpp) is set up as in ESP-IDF. Seen by writing
  registers on the running firmware: setting or clearing that bit changed nothing (144.7 and
  144.8 mA); 160 instead of 240 MHz took 16 mA off an idle CPU; releasing core 1 from reset took
  15.5 mA off at once, putting it back brought them back. Setting the other system and analog
  registers that were tried to ESP-IDF's values changed less than 1 mA in total. That the gate
  needs both cores waiting is the explanation that fits; the Technical Reference Manual was not
  checked for it.

  Now the start-up parks core 1 in `waiti 15` with its interrupts off (`app_cpu::park`,
  `StartupPower::core1_parked`); `app_cpu::start` takes it from there through a reset (checked on
  the board: core 1 runs its entry). With modem sleep on Klaus's network the chip then read
  34.5-35.9 °C over 10 minutes, LED on, one OPC UA client (before: 38.8 °C on the hotspot, another
  network and another day).

## Phase 4 state

- Inventory in `docs/esp32s3-wifi-hw/phy.md` ("libphy in the image"): 32 KB of code and 19 KB of
  data/literals in 18 objects; state in `phy_param`, ROM functions reached through the
  `g_phyFuns` table with 42 newer `ram_*` versions in libphy.
- Method (2026-12-14): function by function, bottom up. The build weakened replaced functions in
  its copy of libphy (`port/esp32s3/wifi/phy/replaced.txt`); each replacement had to leave the QEMU
  trace of `esp32s3_wifi_radio` unchanged (`tools/wifi_trace_diff.py --reads`) and pass on the
  board. Order: register-only leaves first (pbus, i2c, hw_freq, rx gain table, features), then
  the channel and the start-up sequence (`rfpll`, `phy_init`, `phy_api`) with `phy_param` as an
  own structure, then the calibrations (`rx_cal`, `tx_cal`, `analog_cal`, `pwdet`, `track`):
  from their behaviour where the trace explains it, else as assembly (decision 1).
- Board profile (Klaus, 2026-12-14), optional per build tree. The frame is the build pipeline's
  (`docs/build-pipeline.md`, "Board profile": `builder board read`, the board archive with
  `board_info.json`, the cache variable `RTOS_BOARD`, `board_profile.hpp` in the build tree);
  this plan defines the ESP32-S3 PHY content: the eFuse fields (package version, bias, temperature
  sensor and ADC trims; the MAC is the profile's identity), a calibration firmware that runs the
  full calibration on the board and prints the calibration data and the phy_param fields it
  fills, its output stored by the builder as `esp32s3_phy.json` next to `board_info.json`, and
  the generator that renders it into the constexpr structure the PHY code reads (never in the
  repository: board data, like the Wi-Fi credentials). With a profile the firmware starts in the mode
  "use stored data" from the compiled-in values: no eFuse decoding, no calibration at start, no
  calibration data in flash, and the calibration code can be left out of the image; at run time
  only the temperature tracking (`phy_track`) remains. The firmware compares the chip's MAC with
  the profile's at start; on a different chip it calibrates at run time if the calibration code
  is linked, else it refuses to start the radio and says so. Fixed Espressif values (init
  parameters, gain tables, power limits, PLL dividers) are constexpr in every build.
  Done (2026-12-15, docs/build-pipeline.md step 4): `esp32s3_phy_cal` (RAM image) prints the
  calibration data, the builder stores and renders them, `phy_enable` starts from them when their
  MAC is the chip's, else calibrates (the code stays linked for that fallback). Not done: the
  calibration code left out of profile builds.
- Done (2026-12-15): the firmware links no libphy; every libphy function and datum it used is
  own code (193 symbols in `port/esp32s3/wifi/phy/replaced.txt`). libphy remains only in the
  references: `esp32s3_wifi_radio_libphy` (trace check), `esp32s3_wifi_net_libphy` (board A/B)
  and the differential test's renamed objects.
- Replaced: the register-level leaves (list in `docs/esp32s3-wifi-hw/phy.md`, "Own
  PHY functions"), the channel change ("Channel change") and the PHY start's sequence with `rf_init` and `bb_init` ("PHY start") and the gain tables as
  compile-time tables ("Gain tables"), the power detector's measurements ("Power detector"), the TX DC and TX IQ calibrations ("TX
  calibrations") and the RX DC and RX IQ calibrations ("RX calibrations"), the TX power control ("TX power control"), the temperature sensor ("Temperature sensor") and the TX gain selection ("TX gain"), the RF PLL capacitor ("RF PLL capacitor") and the hardware frequency sequencer ("Hardware frequency change"), the analog I2C bus's PHY side ("Analog I2C") and the periodic tracking ("Tracking"), the register-level settings ("Register settings") and esp_phy's interface with the RF's close and wake-up ("Wake-up and interface"), the state with
  its start values, the ROM function table's set-up, the init parameters and the calibration data
  ("PHY state and calibration data"), the pbus memory ("pbus memory"), the RC calibration ("RC
  calibration"), the spur filters ("Spur filters"), Bluetooth's TX calibrations ("Bluetooth TX
  calibrations"), 802.11p and the RX sensitivity ("802.11p and RX sensitivity"), on `phy_param` (layout in
  the same file) and through the ROM's function table (`phy_rom.hpp`).
- Checks: the trace check (`esp32s3_wifi_phy_trace_qemu`: every radio register access and
  `phy_param` the same as with libphy, for one start-up and scan; the QEMU model shapes the
  measurements so that the calibrations take their real paths) and the differential test
  (`esp32s3_wifi_phy_diff_qemu`: the computing functions against libphy's own object files,
  renamed, on random inputs, for the branches one start-up never takes; since 2026-12-15 also the
  init parameters, the calibration data's checksum, sub, recovery and comparison, the RC
  calibration for every measurement and setting, the 2448 MHz spur's power and the spur
  filters, from the same `phy_param` and register state). Mutation runs on every step: each
  changed constant or comparison fails one of the two, except the equivalent ones (a value that
  equals the limit it is compared with; `rom_bt_bb_to_index(0)` is always 0 on this ROM; the
  spur power loop's exit in QEMU, whose estimates stay constant within one call).

## Testing without a Wi-Fi network

- QEMU: the trace device (phase 0) and a DMA/frame model (phase 1+) keep the self-tests in CI
  without a radio. The radio itself (calibration) is not modelled: QEMU tests start after it.
- Board, without infrastructure: the PC as the counterpart.
  - Windows "Mobile hotspot" turns the PC's Wi-Fi into a WPA2 access point: enough for the
    station tests of phase 2 (and for the blob-based reference).
  - Raw frames (phase 1) need a USB adapter with monitor mode and injection under Linux
    (Docker/WSL with usbipd, or a Linux machine); then scapy sends and captures.
- Differential: the same test once on the blob path, once on the rto5s path; frames on air
  compared in the capture, register state compared with the golden state.

## Decisions (Klaus, 2026-12-14)

1. **All of Espressif's libraries go**, `libphy` and its calibration included. Where a part
   (RF calibration) cannot be understood well enough to be written from a specification, it is
   taken over as assembly from the disassembly, unchanged in its algorithm, with its calls to the
   outside redirected to rto5s. Such files are derived from the libraries: they carry the
   Apache-2.0 notice and a change note (Apache-2.0 § 4) and stay the exception, each listed here.
   Functions in the chip's ROM are not a library in the image and may still be called.
2. Everything else follows the method above: specification first, MIT files.
3. Test equipment: the PC has Wi-Fi (Windows mobile hotspot as WPA2 access point) and a
   monitor-mode adapter is available.
4. WPA: an own heap-free EAPOL/4-way handshake on wolfCrypt replaces ESP-IDF's supplicant.

Files derived from the libraries (Apache-2.0): none yet.

## Phase 0 state

- QEMU patch 0037: `ESP32S3_MMIO_TRACE=<file>` logs every CPU access to the radio's registers
  with pc, caller and virtual time; the digital radio registers keep their values, and the four
  status bits the start-up waits for are modelled. With it, `esp_wifi_start` and a blocking scan
  (13 channels, a probe request each) of the unmodified libraries run to the end in QEMU.
- `tools/wifi_trace.py` symbolizes a trace (firmware ELF and ROM ELF), collapsing polling loops.
- First facts: `docs/esp32s3-wifi-hw/phy.md` (PHY sequence and status bits), `mac.md` (MAC
  start-up, 103 registers, probe request TX).
- `docs/esp32s3-wifi-hw/dma.md`: RX/TX descriptors (lldesc layout, 20-bit DMA offsets from
  0x3FC00000), the TX slot registers of a probe request, the RX classification entries (ARP,
  EAPOL, DHCP), the interrupt registers.
- On the board (`apps/esp32s3/wifi_probe.cpp`): 102 MAC/WDEV registers after start, scan and
  while receiving, the RX list, the 48-byte RX header; MAC 0xC3C bit 7 = TX done, bits 5/14/24 =
  frame received (`dma.md`).
- QEMU models the frame path (`dma.md`, "The QEMU model"): TX into a pcap file, RX from one. The
  unmodified libraries find a simulated access point and complete their frames
  (`esp32s3_wifi_probe_qemu`). Next: phase 1, the own TX/RX data path on top of the libraries'
  start-up.

## Phase 1 state

- `port/esp32s3/wifi/include/rtos/port/esp32s3/wifi/datapath.hpp` (MIT, heap-free): after the
  libraries' start-up, `Datapath::take_over()` moves the RX list (own static descriptors and
  buffers), TX queue 0 and the Wi-Fi interrupt (`Adapter::set_interrupt_handler`) to rto5s;
  `transmit()` sends a raw frame at 1 Mb/s, `receive()` hands over received frames with RSSI and
  timestamp, the interrupt notifies the owning thread. Every register comes from `dma.md`.
- `apps/esp32s3/wifi_datapath.cpp`, test `esp32s3_wifi_datapath_qemu`: 20 own probe requests,
  each with a TX done interrupt, beacons in the own list, no frame reaches the libraries any more.
- On the board (2026-12-14): the same 7 checks pass; access points answer the own probe requests
  (11 probe responses), beacons arrive in the own list (`dma.md`). The MAC leaves the owner bit
  of a filled RX descriptor set; the QEMU model follows the board there.
- Rates and compile-time configuration: `mac_format.hpp` encodes descriptors, the RX header and
  the TX registers of all 28 rates (host test `esp32s3_wifi_mac_test.cpp` against the values the
  libraries write, the same in QEMU and on the board); `Datapath<K, DatapathConfig{rx_buffers,
  rate}>`, `transmit<Rate>()`. On the board every rate completes; 1 Mb/s and 6 Mb/s are
  confirmed on the air so far (probe responses).
- Open: a sniffer check of the higher rates (monitor-mode adapter); auto-ACK; MAC 0xD08 bit 22.

## Phase 2 state

- `include/rtos/wifi` (MIT, heap-free, independent of the chip): `frame.hpp` reads management
  headers, elements, beacons and probe responses (SSID, channel from the DS or HT Operation
  element, security from the RSN/WPA elements: open, WEP, WPA-PSK, WPA2-PSK, WPA3-SAE,
  transition mode, 802.1X) and builds probe requests (IEEE Std 802.11-2020 9.3.3, 9.4.2);
  `scan.hpp` keeps one entry per BSSID in a fixed table. Host test `wifi80211_test.cpp`.
- `apps/esp32s3/wifi_own_scan.cpp`, test `esp32s3_wifi_own_scan_qemu`: after the libraries'
  start-up and a scan of theirs (for comparison) the own driver and upper MAC scan channels
  1..13 (two probe requests, 150 ms per channel); only the channel switch is still
  `esp_wifi_set_channel` (libphy).
- On the board (2026-12-14): the own scan found 15 BSS where the libraries' found 10, including
  every one the libraries heard above -85 dBm; 10 checks pass. Found on the way: after the
  take-over the MAC still fills the libraries' fetched descriptors (`dma.md`); the driver takes
  them, the QEMU model reproduces it.
- Joining: `include/rtos/wifi/station.hpp` (Open System authentication, association with the
  RSN element of a WPA2-PSK CCMP station, retries, deauthentication/disassociation, data frames
  to and from the AP; host tests with a fake radio). `apps/esp32s3/wifi_join.cpp` (board only,
  built when the build tree has `RTOS_WIFI_SSID`): on the board (2026-12-14) the bench's WPA2
  access point answered authentication and association within 11 ms (AID 1) and sent 4-way
  handshake message 1 (key information 0x008A) twice, one second apart; no frame of the AP to
  the station carried the retry bit, so the MAC acknowledges in monitor mode.
- WPA2-Personal: `include/rtos/wifi/wpa_crypto.hpp` (PSK from the passphrase, PRF, HMAC-SHA1,
  AES Key Unwrap; on wolfCrypt's SHA-1 and AES, `src/wifi/wpa_crypto.cpp`, library `rtos_wifi`;
  wolfSSL gains `HAVE_AES_KEYWRAP`/`WOLFSSL_AES_DIRECT`) and `handshake.hpp` (the supplicant of
  the 4-way and the group key handshake: MIC, replay counter, ANonce and the AP's RSN element
  checked, GTK unwrapped). Host test `wifi_wpa_test.cpp`: the primitives against IEEE 802.11
  Annex J and RFC 2202/3394 vectors, the handshakes against frames computed independently in
  Python. On the board (2026-12-14) against the bench's WPA2 access point: PSK in 186 ms,
  association in 25 ms, the 4-way handshake complete 33 ms after it (group key ID 2), and the
  access point keeps the station: 11 checks pass.
- CCMP in software: `include/rtos/wifi/ccmp.hpp`, `src/wifi/ccmp.cpp` (IEEE 802.11-2020
  12.5.3: AAD and nonce from the MAC header, CCMP header with PN and key ID, AES-CCM with an
  8-byte MIC on wolfCrypt; wolfSSL gains `HAVE_AESCCM`). `CcmpKey` counts the transmit PN up
  from 1 and keeps one receive replay counter per TID, starting at the handshake's RSC. Host
  tests: the Annex J.6.4 vector and a QoS frame computed independently in Python (encrypt,
  decrypt, replay, forged MIC, wrong key ID). The MAC's hardware key slots are not used yet.
- On the board (2026-12-14) against the notebook's Windows mobile hotspot (2.4 GHz, WPA2-PSK):
  the keys go in right after message 4, a DHCPDISCOVER encrypted with the pairwise key gets a
  DHCPOFFER, decrypted with the group key; no frame of the AP fails to decrypt; 13 checks pass,
  3 of 3 runs. Found on the way: the hotspot refuses an association request whose RSN element
  is not accompanied by the Privacy capability bit with status 45 ("invalid RSNE
  capabilities"); the bench's other AP did not care. The request now sets Privacy with an RSN
  element, as the libraries do (regression check in `wifi80211_test.cpp`).
- IP over the own Wi-Fi: `include/rtos/wifi/link.hpp` is the station as an rto5s `NetDriver`
  and `NetService`: the upper MAC, the supplicant and CCMP between a frame radio and Ethernet
  frames (802.1H LLC/SNAP); the keys go in after message 4, a renewed group key after the group
  key handshake; with the keys in, only EAPOL may come unprotected. Host test
  `wifi_link_test.cpp`: a scripted AP (authentication, association, the handshake vectors in
  data frames, Ethernet frames both ways under CCMP, group key renewal, replays, deauthentication,
  handshake timeout). `apps/esp32s3/wifi_net.cpp` (board only): own scan, link, the stack's DHCP
  client, then the stack answers pings.
- On the board (2026-12-14) against the Windows mobile hotspot: link up 29..313 ms after the
  join, DHCP lease after 9..10 s, ping from the notebook 10 of 10 (2..7 ms), no frame
  undecryptable, no replay; 12 checks pass. Found on the way, each with a regression test:
  - the MAC discards protected unicast frames to the station while its crypto engine is off
    (MAC 0x800 bit 16, `docs/esp32s3-wifi-hw/dma.md`); `take_over()` clears the bit, the QEMU
    model discards such frames like the board (`esp32s3_wifi_datapath_qemu`);
  - message 4 can get lost (the own TX path did not retry then); the AP then repeats message 3
    unprotected. The link passes unprotected EAPOL to the supplicant, which answers with message
    4 (unprotected, as the frame came) without installing the group key again
    (`WifiLink.RepeatedMessage3`, `WifiWpaHandshake.RepeatedMessage3KeepsTheGroupKey`).
- TX retries: the MAC waits for the ACK only with an ACK policy in the slot (bits 25..24) and
  never retries by itself; the own driver now sends unicast frames with policy 1 and repeats them
  on an ACK timeout, up to 7 tries (`docs/esp32s3-wifi-hw/dma.md`, regression check in
  `esp32s3_wifi_datapath_qemu`). The 9 s lease was not a lost frame: every frame was acknowledged
  at the first try; the DHCP client probes the address for 5.6 s (RFC 5227), and right after the
  hotspot starts its DHCP server answers only after 4..13 s.
- Channel switch without libnet80211 and libpp (2026-12-14): `Datapath::set_channel` pauses the
  MAC's TX blocks itself and calls libphy's `phy_change_channel` with the frequency in MHz
  (`docs/esp32s3-wifi-hw/phy.md`). The QEMU model now hears a beacon only on its channel
  (regression check `esp32s3_wifi_own_scan_qemu`, host test `Esp32s3WifiMac.ChannelFrequencies`).
- Open: libphy starts the PHY and tunes (phase 4).

## Phase 3 state

- The MAC's set-up is rto5s's own (2026-12-14): `mac_init.hpp` replays what `esp_wifi_init`,
  `esp_wifi_start` and monitor mode leave in the MAC (hal_init, mac_txrx_init, the RX queue
  policies and classification table, ACK rates, crypto, antenna words, TSF, coexistence
  priorities, the address filters, the sniffer), each read-modify-write with the masks of the
  libraries' machine code; `Adapter::start_radio()` starts the PHY in the libraries' order
  (libphy), pulses the MAC reset and routes the interrupt. Firmware that uses it links
  `rtos_esp32s3_wifi_radio`: libphy and the adapter only - libnet80211, libpp, libcore,
  libcoexist, wpa_supplicant and the libraries' heap are not in the image.
- Checked on the board: the MAC's registers after the own set-up equal those after the
  libraries' start (whole MAC page, MAC2 and WDEV; what differs are counters, the TSF, the RNG
  and the RX list); the receiver hears the same beacons at the same RSSI on channels 1, 6 and 11.
  `esp32s3_wifi_net` without the libraries: scan, WPA2, DHCP, the stack answers pings (9 of 9
  checks, ping 10 of 10).
- Found on the way: after the reset the MAC holds a stale RX list (MAC 0x088 = 0x000C8000, with
  reception on); the own `take_over()` adopted descriptors from that RAM and crashed on the first
  frame. The set-up clears MAC 0x088. The QEMU model now starts with the board's reset values
  (regression check `esp32s3_wifi_radio_qemu`, `apps/esp32s3/wifi_radio.cpp`).
- Size of `esp32s3_wifi_net` (the IP stack with the own MAC and WPA2): flash (text, rodata, data)
  339 KB -> 116 KB, RAM (data, bss) 211 KB -> 98 KB. What is left of Espressif: libphy (about
  33 KB) and the ROM's functions.
- Not taken over: power save (own since 2026-12-16, "Power save (modem sleep)"), the coexistence
  scheduler (no Bluetooth), the libraries' periodic noise check (only with power save,
  `pm_tbtt_process`). Still on the libraries: `wifi_join`,
  `wifi_own_scan` (compares with the libraries' scan), the web device.
