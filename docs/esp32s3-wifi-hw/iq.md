# Baseband I/Q capture (the MAC's dump engine)

`port/esp32s3/wifi/include/rtos/port/esp32s3/wifi/iq_capture.hpp` reads the receiver's converter
output, one 32-bit word per sample, the analysis is chip-independent (`include/rtos/wifi/iq.hpp`,
host tests `tests/wifi_iq_test.cpp`), the board output comes from `esp32s3_wifi_diag` step 3.

## Sources

- Espressif's RF test command `adctrig` (ESP-IDF v6.0, `components/esp_phy/lib/esp32s3/librftest.a`,
  member `mac_common.o`, Apache-2.0): the register sequence, read from its instructions.
- ESP-IDF's `components/soc/esp32s3/register/soc/sensitive_reg.h`: 0x600C101C is
  `SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE` (bits 3..0).
- The documentation of the ESP-SDR project (github.com/ESPARGOS/esp-sdr, `docs/how-it-works.md`,
  read 2026-12-15): the word format and the rate bits. Its code is GPL-3.0 and was not read; the
  project states that the mechanism itself may be implemented independently.
- The board (2026-12-15): the lane register, the rates.

## Registers

| Address | Use |
|---|---|
| 0x60033D5C | control: bits 14..0 words, 15 → 40 MS/s, 16 → 16 MS/s (neither: 80 MS/s), 17 a flag (`adctrig`'s 6th argument), 27..20 source (0: converter I/Q), 31..28 mode, 19 trigger (pulse), 18 done (hardware), 31 enable |
| 0x60033D60 | status: bits 14..0 the words written |
| 0x60033D90 | lanes: four 6-bit fields (5..0, 11..6, 17..12, 23..18), the bus byte for capture byte 0..3 |
| 0x600C101C | MAC_DUMP_USAGE bits 3..0: 4 lends the SRAM block at 0x3FCD0000 to the engine, 0 gives it back |

Sequence (`adctrig`, mode 0): clear enable; write the control word; MAC_DUMP_USAGE = 4; 1 µs; set
enable; pulse trigger; poll done; MAC_DUMP_USAGE = 0; wait 10 ms; read the status and the block.

The lane register is not touched by `adctrig`. The libraries leave it 0: every byte of a capture
word is then the bus's byte 0 (board: words like `0x71717171`, a smooth 8-bit waveform). With
0, 1, 2, 3 the word is: I in bits 9..0, Q in 19..10 (10-bit two's complement), the AGC gain index
in 27..20; bits 31..28 vary and are ignored. `capture()` sets the identity and restores the value.

At most 16 380 words (64 KB block). The block must not hold any of the image's RAM:
`IqCapture::block_free()` compares `_ebss`.

## Rates, checked on the board

The receiver's channel filter has the same edges in MHz at 80 and 40 MS/s (about ±12.5 MHz around
the carrier: bands of 2.5 MHz resp. 1.25 MHz); at 16 MS/s the filter is wider than the band and
the spectrum is flat, with the image of a spur at -8 MHz at the band edges. So the rate bits are
right. A Wi-Fi frame's occupied bandwidth reads ~20 MHz at 40 MS/s.

## First results (2026-12-15, channel 13, HotspotKL)

Own PHY and libphy alike: AGC gain index 70 at rest, noise -26 to -27 dBFS, DC offset -30 to
-40 dBFS, I/Q imbalance in frames ~0.2 dB and ~1°, and a continuous spur ~8 MHz below the carrier
(-36 dBFS per 2.5 MHz band) with both PHYs.
