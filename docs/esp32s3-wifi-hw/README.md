# ESP32-S3 radio hardware: behaviour notes

The specification the rto5s Wi-Fi code is written from (method: `docs/esp32s3-wifi-open.md`). Every
fact names its source: a trace of the unmodified libraries in QEMU (`ESP32S3_MMIO_TRACE`, QEMU patch
0037, symbolized by `tools/wifi_trace.py`), a register dump on the board, a ROM or library symbol
name, esp32-open-mac's publications, or the instruction that tests a bit (where only that answers
"which bit is polled"). No disassembly listings are kept here.

- `phy.md`: the PHY start-up, the status bits it waits for, what QEMU models.
- `mac.md`: the MAC's start-up, the registers it touches, TX of a probe request.
- `dma.md`: RX/TX descriptors, the TX slot, RX classification, interrupt registers.
- `iq.md`: the baseband I/Q capture (dump engine), its sources and the first results.

## Recording a trace

```
ESP32S3_MMIO_TRACE=trace.txt python emulation/run.py qemu build/esp32s3/apps/esp32s3/esp32s3_wifi_scan.flash.bin --platform esp32s3 --exe C:/opt/qemu-esp32-rto5s/qemu-system-xtensa.exe
python tools/wifi_trace.py <xtensa-esp32s3-elf-nm> trace.txt build/esp32s3/apps/esp32s3/esp32s3_wifi_scan.elf C:/Espressif/tools/esp-rom-elfs/20241011/esp32s3_rev0_rom.elf
```

The libraries' static functions have no symbols: the symbolizer then names the preceding global
function (`wep_encap+0x87` touching WDEV inside `pm_attach` is such a case). The caller column (a0)
is reliable.

The scan firmware does all of `esp_wifi_start` and one blocking scan on 13 channels (2026-12-14:
about 35 000 accesses, 2.6 s of virtual time; the self-test then fails its step 7, "at least one
access point", as it must without a radio).
