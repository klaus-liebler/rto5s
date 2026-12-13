# Hardware end-to-end test (FCU revision 3)

The fourth level of the [test pyramid](testing.md): the real board. A C# program on the PC,
[tools/hwtest](../tools/hwtest), flashes three firmware images one after the other over the ST-LINK,
reads each one's console and talks to the board the way a user's PC does: over Ethernet, USB and the
serial console. When every check passed it writes a PDF report; a text log with the firmware
consoles is written after every run.

| Part | Image | Checks |
|---|---|---|
| Kernel self-test | `h743_selftest` ([apps/selftest](../apps/selftest)) | the kernel on the real Cortex-M7: context switch, lazy FPU stacking, priorities and BASEPRI, SysTick, notifications from zero-latency interrupts, the D2 SRAM clocks; the board must pass every test, none may be `UNSUPPORTED` |
| Board checks | `fcu_hwtest` ([apps/hwtest](../apps/hwtest/main.cpp)) | HSE and PLL1, SysTick against DWT_CYCCNT, I- and D-cache on, RNG (no stuck bit, bit balance), LAN8742A over MDIO and the link, the SD card (identification, capacity, block 0; read only), the LAN9253 on its GPIO SPI (Direct Mapped, configuration loaded from the emulated EEPROM, both PHYs) |
| USB | `fcu_hwtest` (afterwards) | CDC-ACM echo (VID 1209, PID 0002) enumerated by Windows' own USB stack: packet boundaries 63/64/65, 4 KB |
| EtherCAT | `fcu_hwtest` (afterwards, with `--ethercat`) | a master on the PC ([EtherCatMaster.cs](../tools/hwtest/EtherCatMaster.cs), raw frames through Npcap) against the image's slave: one slave on the bus, ESC identity, DL status, the SII (CRC, identity, SyncManagers), the AL state machine with the refusals (PRE-OP without mailbox 0016h, INIT -> OP 0011h, wrong output length 001Dh, BOOT 0013h), CoE (identity against the SII, normal upload, SDO information, aborts, download and read back), 2000 process data cycles in OP whose outputs the slave echoes, the IRQ line, the SyncManager watchdog (SAFE-OP 001Bh, outputs to 0), the port's error counters |
| Network | `fcu_net` ([apps/net](../apps/net/main.cpp)) | the checks of the Renode test [net_test.py](../emulation/net_test.py) against the board: DHCP lease and renewal, DNS, ping with full frames, mDNS, SNTP, TLS 1.3 (chain to the project CA, host name), the web app byte-exact, 404/406, the PBKDF2 API hook, cross-origin refusals, WebSocket (100 echoes, LED, ping timeout, eviction), Modbus TCP, OPC UA (OPC Foundation's .NET stack: None read-only, Basic256Sha256 Sign/SignAndEncrypt with the client certificate, a self-signed client rejected, subscription), BACnet/IP, MQTT (the PC is the broker), the SSH log terminal (SSH.NET), fairness under 5 parallel downloads, the wolfSSL pool and the network thread's stack |

Nothing writes to the internal flash beyond the images themselves, nor to the SD card.

## Set-up

```
 PC ──USB── ST-LINK ──STDC14 (J2)── FCU        flashing (SWD) + console (USART3, VCP)
 PC ──USB-C──────────────────────── FCU        USB device (USB2_OTG_FS)
 PC ──Ethernet (own adapter)─────── FCU        192.168.250.1/24 on the PC, the FCU gets .2
                                                (for the EtherCAT part: the same adapter on EtherCAT port A, IN)
```

- A network adapter only for the test, directly connected (no other DHCP server on it), with the static
  address 192.168.250.1/24. The runner serves DHCP (the FCU gets 192.168.250.2, lease 20 s), DNS,
  SNTP on port 12300 and the MQTT broker `mqtt.test` on this adapter only.
- Windows Firewall: allow inbound UDP 67, 53, 12300, 47808, 5353 and TCP 1883 on that adapter (for
  example a rule for `dotnet.exe` limited to the adapter's profile).
- STM32CubeProgrammer (its `STM32_Programmer_CLI.exe`), .NET SDK 10.
- An SD card in the slot, or the SD check is skipped (and says so in the report).
- For the EtherCAT part: [Npcap](https://npcap.com) (the runner sends raw frames through its
  `wpcap.dll`). One adapter serves either the LAN port (network part) or EtherCAT port A: two runs,
  the second one with the cable moved.

## Running it

```
cmake --preset fcu-rev3-hwtest && cmake --build --preset fcu-rev3-hwtest
dotnet run --project tools/hwtest -- --console COM7
```

`--console` is the ST-LINK's virtual COM port. The preset `fcu-rev3-hwtest` is the real board's
`fcu-rev3` with the test network's settings (SNTP port 12300, MQTT broker `mqtt.test`, short
WebSocket ping timeouts). The EtherCAT part, with the cable on port A:

```
dotnet run --project tools/hwtest -- --console COM7 --ethercat "Ethernet 5"
```

(`--ethercat` names the PC's adapter; the default parts are then `selftest,board,usb,ecat`, without
`net`, and the board check `eth.link` is skipped: the cable is on port A; `--only ecat` runs the
LAN9253 cases and the master alone). Options: `--only selftest,board,usb,net,ecat`, `--usb COMy` (default: found by
its VID/PID), `--stlink SN` with several ST-LINKs, `--operator NAME`, `-v` shows the consoles. The
report and log go to `build/hwtest-reports/hwtest-<date>-<time>.pdf|.log`; the exit code is 0 only
when every check passed.

The report names the board (MCU unique ID, MAC address), the ST-LINK, the source revision (and whether
the working tree had changes), each image's SHA-256, and every check with its result and duration.

### Without a board: Renode

```
cmake --build --preset arm-h743
dotnet run --project tools/hwtest -- --renode
```

runs the same chain in Renode (the FCU revision 3 model, TAP adapter `rtoos-tap` with 192.168.77.1,
see [Testing](testing.md#network-test-renode-over-tap)): for developing the runner and the test
firmware. The USB check is skipped there (the USB host is the model's script, `usb_renode`), the
I-cache check too (Renode's Cortex-M7 does not keep CCR.IC set), the LAN9253 and the EtherCAT part
(no LAN9253 model in the platform: `ecat.esc` reports UNSUPPORTED there), and the report says in amber that it
is an emulator run. `ctest --preset arm-h743 -R hwtest_renode` runs the board checks alone in Renode.

## Console protocol of fcu_hwtest

```
HWTEST BEGIN fcu_rev3 STM32H743
HWTEST INFO mac 02:..   HWTEST INFO uid ...   HWTEST INFO sysclk_hz 400000000
HWTEST CASE <id> PASS|FAIL|SKIP|UNSUPPORTED <detail>
HWTEST RESULT: PASS (p/n, s skipped, u unsupported)
HWTEST ECAT READY                       the EtherCAT slave runs (the LAN9253 passed ecat.*)
HWTEST USB READY
```

A new check is a function in [apps/hwtest/main.cpp](../apps/hwtest/main.cpp) that prints one `HWTEST
CASE` line; the runner takes every case it finds. A check that only the hardware can pass (an emulator
gap) reports `UNSUPPORTED` when it can tell, and `hwtest_renode` allows exactly that case.
