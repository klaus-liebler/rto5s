# MAC DMA, TX slot and interrupts (ESP32-S3)

Source: trace of `esp32s3_wifi_scan` in QEMU with descriptor dumps (QEMU patch 0037: a value
written to a radio register that points into SRAM is followed), 2026-12-14, ESP-IDF v6.0
libraries. Interrupt source numbers: ESP-IDF `soc/esp32s3/include/soc/interrupts.h`.

## Descriptors

RX and TX use the same three-word linked descriptor (the layout of ESP-IDF's `lldesc_t`):

| Word | Bits | Meaning | Seen |
|---|---|---|---|
| 0 | 11..0 | buffer size | RX 0x640 (1600), TX 0x050 |
| 0 | 23..12 | length (bytes valid) | RX 0x640, TX 0x031 (49-byte probe request) |
| 0 | 30 | end of frame | TX 1 |
| 0 | 31 | owner: 1 = the MAC | RX 1 (handed to the MAC), TX 1 |
| 1 | | buffer address | |
| 2 | | next descriptor (0 = end) | RX: the next one 12 bytes on, TX 0 |

The TX buffer holds the 802.11 frame as it goes on air, starting with the frame control field
(no extra header in front: the probe request's buffer starts `40 00 00 00 ff ff ...`). The RX
buffers are pre-filled with `0xDEADBEEF` in their first word by the libraries.

The DMA reaches internal SRAM through 20-bit offsets: MAC 0xC64 = 0x3FC00000 (the base,
`mac_rxbuf_init`), MAC 0xC5C = 0x000F8000 and 0xC60 = 0x00084000 (written next to it: a window,
meaning not confirmed yet).

## RX

- `mac_rxbuf_init`: MAC 0x088 = the first RX descriptor (full address), MAC 0x080 = 0.
- `ic_enable_rx`: MAC 0x084 bit 31 = 1 (receive on); `wifi_reset_mac` and `mac_txrx_init` clear
  it.
- `mac_last_rxbuf_init` sets up six classification entries, value / pattern / mask at MAC
  0x120+4n / 0x13C+4n / 0x158+4n (n = 0..5), and enables them in MAC 0x11C (0x3F7E). The patterns
  are recognizable: 0x0608 (ARP, EtherType byte-swapped), 0x0808, 0x8E88 (EAPOL 0x888E), the
  UDP ports 0x4400/0x4300 and 0x4300/0x4400 (DHCP 68/67 both ways), 0x0001. Probably the frames
  that may use the reserved last RX buffer when the ring is full (the name), to be confirmed on
  the board.
- MAC 0x09C: 0x08000000 (`mac_last_rxbuf_init`), then bits 0, 9, 20 set by `hal_init`.

## TX

One frame in the trace (the first probe request; the others wait for a TX completion that the
QEMU model does not produce yet):

1. `hal_mac_tx_config_timeout`: MAC 0xD04 = 0x0A.
2. `mac_tx_set_plcp0`: MAC 0xD08 = 0x00696C40: bits 19..0 the descriptor's 20-bit offset
   (0x3FC96C40), bits 23..20 = 6 (not decoded yet).
3. `mac_tx_set_plcp1`: MAC2 0x2F8 (0x600342F8) = 0x31: the length; MAC2 0x2FC.
4. `mac_tx_set_plcp2`, `mac_tx_set_duration` (MAC2 0x318), `mac_tx_set_htsig` (MAC2 0x310 =
   0x00400031, MAC2 0x314 bit 22), `mac_tx_set_txop_q`, `hal_set_tx_pti` (MAC2 0x2FC bit 20).
5. `hal_mac_txq_enable`: MAC 0xD08 bits 31 and 30 set: the slot starts.

The slot registers sit at MAC 0xD04/0xD08 and MAC2 0x2F8..0x318 for this queue; which registers
the other queues (access categories) use is open.

## Interrupts

| Source (interrupt matrix) | Registers | Code |
|---|---|---|
| 0 `WIFI_MAC` (level) | MAC 0xC34 enable mask (0 at start of `hal_init`, then 0x19A879E0), MAC 0xC3C status (`hal_mac_interrupt_get_event`), MAC 0xC40 clear (`hal_mac_interrupt_clr_event`; `hal_init` writes 0xFFFFFFFF) | `wDev_ProcessFiq` |
| 2 `WIFI_PWR` | WDEV 0x110 enable, 0x118 status, 0x11C clear (`hal_pwr_interrupt_*`, `tsf_hal_set_timer_intr_*`) | TSF timers, power save |
| 3 `WIFI_BB` | | baseband |

The meaning of the status bits (RX done, TX done per queue, errors) comes from the board: the
QEMU model raises none yet.

## On the board (2026-12-14, `esp32s3_wifi_probe`)

ESP32-S3 rev 0.2, scan (11 access points) and monitor mode on channels 1, 6, 11 (78 frames).
Register values that are the board's own MAC address are not recorded here.

- MAC 0x088 reads back `0x00092598` after the libraries wrote `0x3FC92598`: the register holds
  the 20-bit DMA offset only (the QEMU model keeps all 32 bits: to fix with the RX model).
- TX completion: after the scan MAC 0xD08 = `0x00696FE8`, bits 31 and 30 are clear again (the MAC
  clears them when the slot is done; the QEMU model does not). The descriptor at 0x3FC96FE8 is
  zero: the libraries free and clear it after completion. MAC 0xD04 = `0x02002077` after TX (0x0A
  written: the upper bits are status).
- WDEV 0x000 counts microseconds (0x000740D7, 0x003108D2, 0x00626A18 at the three dumps; the RX
  timestamps of the same run lie in that range): the MAC's time base.
- MAC2 0x100 + 0x4C·n (n = 0..7) all read `0x004002E0` before the first TX: eight blocks with a
  stride of 0x4C, the eighth (0x314) is the one the probe request uses (`0x00400020` afterwards);
  0x2F8, 0x2FC, 0x310 belong to the block before it. The stride agrees with esp-wifi-hal's S3 PR.
- Monitor mode changes MAC 0x0E4 (`0x7045` → `0xF0E0`, the fourth of the RX policy registers
  0x0D8..0x0E4); MAC 0xCA0 reads `0x00FF1000` while the MAC is held (`hal_mac_deinit`) and 0
  while it runs.
- The promiscuous callback gets a 48-byte header followed by the frame as received (a beacon:
  frame control `80 00` at byte 48). The header's fields sit where ESP-IDF's public
  `wifi_pkt_rx_ctrl_t` for the S3 puts them: word 0 RSSI (bits 7..0, e.g. -84 dBm), rate,
  signal mode; word 3 the timestamp in µs (WDEV 0x000's clock); word 5 bits 7..0 the noise floor
  (-97 dBm); word 11 the length including FCS (bits 11..0, 270) and the RX state (bits 31..24, 0).
  Whether the DMA buffer itself starts with this header (no copy) is still to be checked.

Interrupt status in the Wi-Fi interrupt (MAC 0xC3C; WDEV 0x118 was 0 every time), counts over the
whole run:

| MAC 0xC3C | Count |
|---|---|
| `0x00000080` | 11 |
| `0x01000020` | 7 |
| `0x00004000` | 7 |
| `0x01004020` | 102 |

A second run (2026-12-14, 12 access points) separates the causes, one window each:

| Window | MAC 0xC3C | Count |
|---|---|---|
| start and scan | `0x00000080` / `0x01004020` / `0x01000020` / `0x00004000` | 11 / 21 / 5 / 5 |
| idle station (not connected, no scan, 2 s) | none | 0 |
| monitor mode, channels 1, 6, 11 (177 frames delivered) | `0x01004020` | 177 |
| 20 probe requests with `esp_wifi_80211_tx`, RX as idle | `0x00000080` | 20 |

- **Bit 7: TX done** (exactly one per frame sent, nothing else in that window).
- **Bits 5, 14 and 24: a frame received** (one interrupt per delivered frame). Bits 5+24 and 14
  are separate events that usually arrive together (during the scan each also came alone): which
  of them means "descriptor done" and which "frame complete" is still open.
- An idle, unconnected station gets no interrupts: the RX filters drop the beacons.
- WDEV 0x118 was 0 throughout: the power/TSF interrupt was not used.

The RX ring while monitoring, from MAC 0x088 on: nine descriptors in the MAC's hands (owner 1,
size and length 1600), buffers 0x650 (1616) bytes apart, the last with next = 0: the ring is a
list the libraries append to (`wDev_AppendRxBlocks`), not a circle. The first buffer the
promiscuous callback got (0x3FC97098) is not one of the ring's buffer starts: probably a copy, to
be checked.

## The own data path on the board (2026-12-14, `esp32s3_wifi_datapath`)

After the libraries' start-up (station, monitor mode, channel 6) rto5s's driver
(`datapath.hpp`) took the RX list, TX queue 0 and the interrupt. Result: 20 probe requests, each
with a TX done interrupt; 82 frames received in about 3 s, 13 beacons and 11 probe responses to
the station's address: the own frames went out over the air and access points answered.

- A filled RX descriptor keeps the owner bit (bit 31) set: the MAC marks it with end of frame
  (bit 30) and the length only (seen: `0xC0228640`, `0xC01A0640`, ...). A driver that waits for
  owner 0 never sees a frame. The QEMU model does the same since then
  (`esp32s3_wifi_datapath_qemu` failed with the owner check).
- The empty descriptors the MAC accepts: `0x80640640` (owner, length = size = 1600), as the
  libraries' own; a new list is taken by writing MAC 0x088 with reception off (MAC 0x084 bit 31).
- MAC 0x090 read `0x010AB538`: bit 24 set above the 20-bit offset of the last filled
  descriptor (meaning open).
- A new list written to MAC 0x088 takes effect only at the end of the list the MAC has: the
  MAC first fills the libraries' free descriptors it has fetched (`esp32s3_wifi_own_scan`: the
  libraries' list held 4 free ones at the take-over, all 4 were filled afterwards; 200..300 ms
  without a frame in the own list, with or without the RX off/on of MAC 0x084). The driver now
  links its list behind those descriptors (next, then reload, as `wDev_AppendRxBlocks` appends)
  and takes their frames first.

## TX rates

Source: the TX registers the libraries leave behind after a 32-byte probe request sent with
`esp_wifi_config_80211_tx_rate` + `esp_wifi_80211_tx` at each of the S3's 28 rates
(`wifi_probe.cpp`, lines `TXR`; QEMU traces 2026-12-14, the writes come from `mac_tx_set_plcp0/1/2`,
`mac_tx_set_htsig`, `mac_tx_set_txop_q`). The rate code is ESP-IDF's public `wifi_phy_rate_t`
(no HE on the S3); length = frame + 4 FCS bytes = 36.

| Register | Legacy (codes 0x00..0x0F) | HT (0x10..0x17 long GI, 0x18..0x1F short GI) |
|---|---|---|
| MAC 0xD08 bits 23..20 | 6 | 2 |
| MAC2 0x2F8 | bit 29, code in 16..12, length in 11..0 | the same and bit 25 |
| MAC2 0x310 bits 30..28 | code & 7 (bits 11..0 the length, the rest kept) | MCS |
| MAC2 0x314 bits 9..6 | DSSS/CCK: the code; OFDM: 0xB | MCS 0..2: 0xB, MCS 3..7: 0x9 |
| MAC2 0x300 | not written | HT-SIG: MCS 6..0, bit 7, length 23..8, bits 26..24 = 7, short GI bit 31 |

MAC 0xD04 bits 13..12 change from frame to frame without a pattern (the EDCA set-up); the own
driver leaves MAC 0xD04 as the libraries set it. On the board (2026-12-14) the libraries left
the same values at all 20 rates of the probe (only the slot's descriptor offset and MAC 0xD04
bits 13..12 differ from QEMU).

The own driver at 10 rates on the board (`wifi_datapath.cpp`): every frame completes (TX done)
when MAC 0xD08 bits 23..20 stay 0; written as the libraries write them (6 for legacy) the first
frame never completed. Probe responses came within 50 ms of frames at 1 Mb/s and once of one at
6 Mb/s (OFDM); with only weak access points in range (about -85 dBm) the other rates got no
answer, so whether they leave the antenna as intended is still open: it needs a sniffer (the
monitor-mode adapter). `mac_format.hpp` computes these values,
`tests/esp32s3_wifi_mac_test.cpp` checks them against the table of all 28 rates.

## What the libraries expect from a received frame

From the instructions in `wDev_ProcessRxSucData` and `wdevProcessRxSucDataAll` (libpp and ROM)
that test the bits:

- After an RX interrupt the libraries walk their RX list from its head, take every descriptor
  with end of frame (word 0 bit 30) set, and stop at the descriptor MAC 0x090 names (20-bit
  offset, upper bits from MAC 0xC64): MAC 0x090 is the last descriptor the MAC filled.
- At the end of the list the libraries append new descriptors and set MAC 0x084 bit 0
  (`hal_mac_rx_set_dscr_reload`), then poll it until the MAC clears it.
- RX header byte 47 (the RX state) must be 0 (or 245); otherwise the frame goes only to a
  promiscuous callback and is discarded.
- Word 0 bit 28 (29) marks a frame for address filter slot 0, the station (slot 1, the SoftAP):
  without either bit the libraries discard every frame but the promiscuous copy. The slots are
  MAC 0x040/0x044 (0x048/0x04C), the masks MAC 0x060/0x064 (0x068/0x06C), bit 16 of 0x064
  (0x06C) on while the interface is up (`hal_mac_set_addr`, `hal_mac_rx_set_policy`).
- The libraries overwrite the channel (word 2 bits 19..16) with the one they are on before a
  promiscuous callback sees the header.
- TX: `hal_mac_txq_enable` sets bits 31/30 of queue q's slot at MAC 0xD08 - 8q;
  `lmacProcessTxComplete` reads the done queues from MAC 0xCB0 (bits 3..0) and clears them through
  MAC 0xCAC (`hal_mac_clr_txq_state`).

## ACK, TX status and retries (2026-12-14, `esp32s3_wifi_net`)

The libraries (libpp `lmac.o`, `hal_mac*.o`, ROM `mac_tx_set_plcp0`, disassembled):

- `mac_tx_set_plcp0` writes the slot (MAC 0xD08 - 8q) with bit 21 always, bits 25..24 = 1, 2 or 3
  (from the frame's TX control), bit 22, 27 and 28 for some frames.
- `hal_mac_tx_config_timeout` writes MAC 0xD04 - 8q bits 11..0: the frame's lifetime, in units of
  1024 us of the TSF (MAC2 0x1000 = 0x60035000).
- `wDev_ProcessFiq`: MAC 0xC3C bit 7 TX done (`lmacProcessTxComplete`), bit 8 collisions
  (`lmacProcessCollisions`: queues in MAC 0xCA8 bits 10..0), bit 19 TX timeout
  (`lmacProcessAllTxTimeout`: queues in MAC 0xCA8 bits 23..16); both cleared through MAC 0xCA4
  (`hal_mac_clr_txq_state`), the queue stopped by clearing slot bits 31/30 (`hal_mac_txq_disable`).
- `lmacProcessTxComplete` reads MAC2 0x320 - 76q (`hal_mac_get_txq_pmd`) and dispatches on bits
  15..12: 0 success, 1 RTS error, 2 CTS timeout, 4 TX error, 5 ACK timeout
  (`lmacProcessAckTimeout`, which re-queues the frame in software: the MAC does not retry).

On the board, own driver, frames to the access point and to an absent address
(02:00:00:00:00:99):

| Slot bits | to the AP | to the absent address |
|---|---|---|
| none (as before) | status 0 | status 0: counted as sent |
| bit 21, MAC 0xD04 lifetime 0 | - | no TX done, TX timeout (bit 19) |
| bits 25..24 = 1 (with or without bit 21/22) | status 0 | status 5, 7 tries 588 us apart |
| bits 25..24 = 2 | status 5 | status 5 |

So bits 25..24 are the ACK policy and bit 21 enables the lifetime. The own driver sends unicast
data and management frames with policy 1 and no lifetime, and on status 5 sends the same frame
again with the Retry bit (IEEE 802.11-2020 9.2.4.1.6), up to 7 tries; `Datapath::tx_stats()`
counts acknowledged, retried, lost and failed frames. Status bits 7..0 change with the tries
(not decoded). Collisions and TX timeouts did not occur with these settings; the driver ends the
frame as an error if they do. Against the Windows hotspot every frame was acknowledged at the
first try; the DHCP lease takes 50..90 ms to the ACK, then the client probes the address for
5.6 s (RFC 5227). Right after the hotspot starts, its DHCP server answers only after 4..13 s.

## Crypto control and protected frames (2026-12-14, `esp32s3_wifi_net`)

The libraries' `hal_crypto_*` (libpp, disassembled): MAC 0x800 is the station's crypto control,
MAC 0x804 the SoftAP's. `hal_crypto_init` writes 0x00030000 to both (and 0x808..0x810 = 0,
MAC 0x840 |= 0x19), `hal_crypto_disable` writes 0x00030000 and clears key bits in MAC 0x814,
`hal_crypto_enable` writes 0x00030103 (0x10030103 for one cipher, |0x200 with protected
management frames). `hal_crypto_mgmt_rx_enabled` reads bit 17. MAC 0x814 has one valid bit per
key entry; the key table starts at MAC2 0x400 (0x60034400), 40 bytes per entry: the peer address,
a word with cipher (bits 18..20), key ID and flags, then up to 32 key bytes.

On the board, with the crypto engine off (0x00030000), the MAC discards every protected unicast
frame to the station; protected group frames pass. Clearing bit 16 lets them through (ping from
the notebook 10 of 10, 2..7 ms); bit 17 alone changes nothing. The own driver clears bit 16 in
`take_over()` and decrypts in software (`rtos/wifi/ccmp.hpp`). The hardware key table is not used.

## The QEMU model (patch 0037)

What the board showed and the libraries expect, in QEMU: a slot write with bits 31/30 sends the
descriptor chain into the pcap file `ESP32S3_WIFI_TX_PCAP` (link type 105) and raises TX done
(MAC 0xCB0 bit q, MAC 0xC3C bit 7); the frames of the pcap file `ESP32S3_WIFI_RX_PCAP` are received
every 10 ms of virtual time, round and round, into the descriptor at MAC 0x088 with the 48-byte
header (RSSI -40 dBm, 1 Mb/s, the channel of a beacon's DS element), the filter bits 28/29 for a
group address or the slot's own, and MAC 0xC3C bits 5, 14 and 24. The interrupt is matrix source
0, level: MAC 0xC3C and MAC 0xC34, cleared through MAC 0xC40. WDEV 0x000 counts microseconds.
`tools/wifi_frames.py` writes a beacon of a simulated open access point and lists a pcap's frames.
A write to MAC 0x088 while the MAC still has descriptors waits for the end of that list, as on
the board (`esp32s3_wifi_own_scan_qemu` fails without the driver's linking). A protected unicast
frame to an interface whose crypto control has bit 16 set is discarded, as on the board;
`tools/wifi_frames.py` adds one such frame to the station, and `esp32s3_wifi_datapath_qemu` fails
when `take_over()` leaves the bit set. A unicast frame with an ACK policy (slot bits 25..24) is
acknowledged only by a station of the RX pcap (address 2 of one of its frames), otherwise the
try ends with status 5 in MAC2 0x320 - 76q; `esp32s3_wifi_datapath_qemu` fails when the driver
sends without the policy (the absent station's frame then counts as sent, not retried).

With it the unmodified libraries find the simulated access point in a scan, deliver its beacons
in monitor mode and complete every frame they send (`esp32s3_wifi_probe_qemu`: 10 checks, which
hold on the board as well).

The model is tuned like the radio: once libphy has written the RF PLL (analog I2C master 0x0C4
bits 7..0 = (MHz - 2400) x 2, see `phy.md`), a beacon or probe response is heard only on the
channel of its DS parameter set; frames without one on every channel. `esp32s3_wifi_own_scan_qemu`
fails when the own channel switch leaves the PLL where it was.

With the modem's clocks gated (SYSCON_WIFI_CLK_EN_REG: all of SYSTEM_WIFI_CLK_WIFI_BT_COMMON_M
0x78078F cleared, the modem sleep's `esp_phy_common_clock_disable`) the model receives nothing
(`esp32s3_wifi_radio_qemu`, modem sleep).

Differences from the board: there is no BSSID filter: an idle station that the board leaves alone
takes the simulated beacons in QEMU.

## Open

- MAC 0xC3C bits 5/24 vs. 14 on reception; the TX done bits of the other TX blocks.
- The BSSID and frame-type filters that keep an idle station free of foreign beacons
  (MAC 0x0E4 and the RX policy).
- MAC 0xC5C/0xC60, MAC 0x09C, MAC 0x090 bit 24, MAC2 0x2F8 bit 29.
- The hardware crypto engine (key table at MAC2 0x400, MAC 0x800 bits 0..9): whether it would
  take CCMP off the CPU, and what the RX header says about a frame it decrypted.
- MAC 0xD08 bits 23..20: bit 21 enables the lifetime (MAC 0xD04, see above), which explains why
  6 stopped the own driver's first frame; bit 22 is still open. Whether frames at rates above
  1 Mb/s are on the air correctly (sniffer).
