# Test overview

All tests of rto5s on one page: what is tested, on which level, against which independent reference.
The figures are from 13.12.2026 (rto5s 203c60c, Klaus' PC with Windows 11,
the FCU revision 3 with an STM32H743). This page is the basis for the AALE 2027 paper. The details are
on the pages of each protocol (linked in the matrix), the levels in [Testing](testing.md), the
board in [Hardware end-to-end test](hwtest.md), the external suites in [Conformance](conformance.md)
and the fuzzers in [Fuzzing](fuzzing.md).

## Key figures

| What | Number |
|---|---|
| Production code (include, src, port) | 78 400 lines of C++26 |
| Tests, emulator peripheral models and the board runner (tests, emulation, tools/hwtest) | 45 900 lines (C++, Python, C#) |
| Host test cases (GoogleTest, `rtos_tests`) | 1272 in 62 files (30.12.2026: 1671 in 90 files) |
| Coverage of the host tests (30.12.2026) | 94.1 % of the lines, 98.3 % of the functions, 74.6 % of the branches of the portable code, without `port/` and generated tables ([rule and command](testing.md#coverage)) |
| Further host tests (ctest) | 4: `fat_compat`, `bacnet_vts`, `canopen_python`, `canopen_lely` |
| Emulator tests (QEMU, Renode) | 23 in 6 presets, 6 chips (STM32H563, H743, G431, F103, F407, ESP32-S3) |
| Fuzzing | 2 host mutation fuzzers (fixed seed, every run), 11 AFL++ harnesses, every host test under AddressSanitizer + UBSan (Linux) |
| Hardware end-to-end checks (FCU revision 3) | 83 (kernel, board, USB, network), plus 31 of the EtherCAT master; all passed on 13.12.2026 |
| Test cases taken from other projects | open62541 309 ported (of 4503, every other one explained), BACnet VTS 284 passing (of 676, every other one explained), JSONTestSuite and RapidJSON 478, the PLC compiler's corpus 133 |
| Independent references (other implementations, test suites, audit tools) | 15 (see [below](#independent-references)) |

## Levels

Each level covers what the level below it cannot.

| Level | Where | What only this level shows | Command |
|---|---|---|---|
| 1 Host | GoogleTest on the PC; the kernel on a mock CPU port, the network over simulated links, USB against a simulated host, the peripherals against register simulations | all logic, every error path, power loss at every flash operation, the order of frames on the wire | `ctest --preset host` |
| 1a Fuzzing | host (MinGW, fixed seed) and Linux (AFL++, ASan, UBSan) in Docker | reads past buffers, wraps, hangs, lost packet buffers | `tools/fuzz/run.sh` |
| 2 QEMU | own machine models of the H563 (`fcu`), G431, H743, F103; Espressif's QEMU with own patches (ESP32-S3) | the kernel on the real CPU mechanisms: PendSV, lazy FPU, BASEPRI, SysTick, PSPLIM | `ctest --preset arm` and the chip presets |
| 3 Renode | the FCU (H563 and H743) with own peripheral models (SPI and I2C with bus time, SDMMC with IDMA, timers with compare outputs, GPDMA, EXTI, USB OTG with a scripted host, the HX711, the INA226, the W5500), Ethernet over a TAP adapter | peripheral drivers under interrupt load, the real firmware on a real IP network | `ctest --preset arm -R renode` |
| 4 Board | `tools/hwtest` (C#): flashes, reads the console, talks to the board over Ethernet, USB and EtherCAT; PDF report | the real core, caches, RNG, PHY, SD card, Windows' USB and TLS stacks | `dotnet run --project tools/hwtest -- --console COMx` |
| 4a Conformance | external test suites against the board | the protocol against the test suite of others | [Conformance](conformance.md) |

Emulator tests, by preset: `arm` (H563) `selftest_qemu`, `selftest_renode`, `net_renode`,
`stepper_renode`, `sdcard_renode`, `flashfs_renode`, `plcslots_renode`, `hx711_renode`, `spi_dma_renode`,
`w5500_renode`, `onewire_renode`, `i2c_renode`,
`exti_renode`; `arm-h743` `h743_selftest_qemu`, `h743_selftest_renode`, `h743_plcslots_renode`, `h743_spi_dma_renode`,
`net_renode`, `usb_renode`, `hwtest_renode`; `arm-g431` and `arm-f103` the self-test in both emulators;
`arm-f407` the self-test in Renode; `esp32s3` boot and self-test, `esp32s3_spi_dma_qemu`
and others in QEMU.

`python tools/test.py` runs what a change needs: every test of the changed packages (host and the
emulator tests that cover them), the first test of every other test file; `--all` runs everything.

## Matrix: protocols and levels

Host: test cases. ✓: covered. Empty: not covered.

| Protocol | Host | Taken from others | Fuzzing | Emulator | Independent implementation | Conformance suite | Board |
|---|---|---|---|---|---|---|---|
| [Kernel](kernel.md) | 61 | | | self-test on 6 chips | | | ✓ 12 checks |
| [IP, ARP, ICMP, UDP, TCP](networking.md#tests) | 69 | cases after lwIP, NetX Duo, FreeRTOS-Plus-TCP | ✓ host, AFL++ | ✓ | Windows' IP stack | | ✓ |
| [DHCP, DNS, mDNS, SNTP](networking.md#tests) | 49 | | ✓ AFL++ `dns`, `dhcp` | ✓ | the test scripts' own servers and clients (Python, C#) | | ✓ |
| [TLS 1.3](networking.md#tests) | 12 + 18 fairness | | ✓ host | ✓ | Python `ssl` (OpenSSL), Windows SChannel (`SslStream`) | tlsfuzzer, testssl.sh: A+ | ✓ |
| [HTTP, WebSocket](networking.md#tests) | 23 | | ✓ AFL++ `http`, `websocket` | ✓ | Python, .NET | Autobahn\|Testsuite: 240 of 247 | ✓ |
| [SSH](networking.md#ssh-log-terminal) | 5 | | | | SSH.NET | ssh-audit | ✓ |
| [Modbus TCP and RTU](modbus.md#tests) | 33 | specification examples | ✓ host, AFL++ | ✓ TCP, RTU over USB | | | ✓ |
| [MQTT, JSON](mqtt.md#tests) | 41 | JSONTestSuite, RapidJSON (478) | ✓ AFL++ `mqtt`, `json` | ✓ | | Eclipse Paho test broker: 6 of 6 | ✓ |
| [OPC UA](opcua.md#tests) | 198 | open62541: 309 ported | ✓ host, AFL++ | ✓ asyncua | asyncua, OPC Foundation .NET stack | (UACTT: members only) | ✓ |
| [BACnet/IP](bacnet.md#tests) | 56 | Clause 20/Annex F examples | ✓ AFL++ | ✓ | | VTS scripts: 284 pass, 392 do not apply | ✓ |
| [EtherCAT (CoE)](ethercat.md#tests) | 40 | | ✓ AFL++ | | own master (C#, raw frames) | (ETG tool: members only) | ✓ 31 checks |
| [CANopen](canopen.md#tests) | 37 | | | | python-canopen (14), lely-core (6) | lely `dcfchk` on the EDS | |
| [USB device](usb.md#tests) | 100 | cases from TinyUSB, USBX | ✓ host | ✓ H743 | Windows' USB stack | | ✓ |
| [USB Power Delivery](usb-pd.md#tests) | 15 | | | | | | |
| [Storage, FAT](storage.md#tests) | 107 | | ✓ AFL++ `fat` | ✓ SD card, FlashFs | dosfstools, mtools (`fat_compat`) | | ✓ SD card |
| [PLC VM](plc.md#tests) | 184 | the TypeScript compiler's corpus (133) | ✓ AFL++ `plc` | ✓ program slots | the TypeScript VM (byte-identical traces) | | |

Host counts per protocol: kernel = kernel, sync, block pool; IP = net, tcp_server; DHCP... =
dhcp_dns, dhcp_server, net_services; HTTP = http_ws, websocket_outbox; MQTT = mqtt, json; OPC UA = all
`opcua_*`; BACnet = codec, device, B/IP; USB device = all `usb_*` but usb_pd, and serial_frame; storage = nvs, flash_fs,
flash_disk, fat, fs_path, sd_card; PLC = plc_vm, plc_corpus, plc_slot_store. The rest (port
configuration 102, display 27, auth 23, motion and steppers 18, devices 15, UI 13, logging 10,
terminal 9, the network fuzz driver 7) belongs to no protocol; all rows add up to the 1272.

## Independent references

A test written by the same person as the code shares its reading of the specification. The tests
that matter most are the ones whose expected results come from someone else:

| Reference | Kind | Protocol | Result 13.12.2026 |
|---|---|---|---|
| open62541 test suite | test cases ported (each marked `// open62541: <file> <test>`), every other one explained in `rules.tsv` | OPC UA | 309 ported, 4194 explained, catalog checked by `tools/open62541_catalog.py` |
| BACnet Visual Test Shell scripts (NIST, ASHRAE 135.1) | own interpreter of the script language, run without VTS's window | BACnet | 284 pass, 392 not applicable (reason per test), none fails |
| JSONTestSuite, RapidJSON | test cases imported | JSON | 478 cases |
| TypeScript PLC compiler and VM (FCU firmware) | differential: same image, byte-identical traces | PLC | 133 programs |
| dosfstools, mtools | the PC's FAT reads ours, ours reads the PC's | FAT | pass |
| python-canopen 2.4.1 | master against the slave | CANopen | 14 of 14 |
| lely-core 3.2.0 (`coctl`) | master over vcan | CANopen | 6 of 6 |
| asyncua (FreeOpcUa) | client, Renode | OPC UA | pass |
| OPC Foundation .NET Standard stack | client, board | OPC UA | pass |
| Eclipse Paho MQTT test broker | broker checking normative statements | MQTT 3.1.1 | 6 of 6 |
| tlsfuzzer | 57 TLS 1.3 test scripts | TLS | 14 fully green; the rest are features not offered by design or alerts missing in wolfSSL |
| testssl.sh 3.2 | configuration audit | TLS | grade A+ (96) |
| Autobahn\|Testsuite 25.10.1 | WebSocket fuzzing client | WebSocket | 240 of 247 (7: 64 KB messages, refused by design) |
| ssh-audit | algorithm audit | SSH | findings by choice: NIST P-256, encrypt-and-MAC |
| Windows (USB stack, SChannel), SSH.NET | the user's PC as the peer | USB, TLS, SSH | pass |

Not available to us: the OPC Foundation's Compliance Test Tool (UACTT), the BACnet Testing
Laboratories' test plan beyond VTS, CiA's CANopen conformance test (CiA 310-1), the ETG conformance
test tool, the Modbus Organization's conformance test: all of them for members only.

## Rules that keep the tests honest

- A non-obvious fix gets a regression test that fails without the fix (checked once) and names the
  combination of causes ([CLAUDE.md](../CLAUDE.md)).
- Tests are never weakened. An emulator gap is fixed in the emulator model; where it cannot be, the
  self-test reports exactly that feature as `UNSUPPORTED` and the runner allows exactly that one.
- Emulator models follow the reference manual and the measured hardware; emulator cycle counts are
  instruction counts and are never quoted as performance (performance comes from the board).
- A test of other people's suites lists every case it does not run, with a reason
  (`tests/open62541/rules.tsv`, `tests/vts/catalog.tsv`); a case marked "not applicable" that starts to
  pass fails the run.
- Tools that are missing report the test as skipped (exit code 77), never as passed; a skip does not
  count as a pass for network changes.

## Gaps

- CANopen: no fuzzing, no test on a real CAN bus yet.
- EtherCAT: no independent master yet (SOEM or IgH are the free candidates).
- Modbus: no independent client or conformance suite.
- USB Power Delivery: only against a simulated source; neither emulator models the UCPD.
- The F407 has no QEMU machine; Renode does not enforce PSPLIM and MSPLIM, nor the stack guard on the Cortex-M7.

## Material for the AALE 2027 paper

A possible thread, each claim backed by a figure on this page:

1. **Problem:** small industrial controllers speak many protocols (here: TCP/IP with TLS, HTTPS,
   WebSocket, SSH, Modbus, MQTT, OPC UA, BACnet, EtherCAT, CANopen, USB); the official conformance
   tests are mostly closed to non-members, so a university or a small company cannot buy certainty.
2. **Approach:** four levels (host, QEMU, Renode, board) and, on each protocol, an *independent oracle*
   from free sources: ported test suites of other implementations, other implementations as peers,
   free conformance suites. Two mechanisms make it reproducible: catalogs that explain every case
   not run, and a change-based test selection.
3. **Results:** the [key figures](#key-figures), the [matrix](#matrix-protocols-and-levels) and the
   [independent references](#independent-references) with their results.
4. **Teaching:** the same chain (host test → emulator → board with a PDF report) runs on a student's
   PC; the emulators replace the board where there are not enough of them.
5. **Limits:** the [gaps](#gaps), the closed conformance tests, emulators count instructions.

Figures that fit: the level pyramid with the number of tests per level; the matrix as a coloured
table.
