# rto5s

**The industrial real-time operating system for 32-bit microcontrollers: define the register model
once, and every fieldbus and IT protocol serves it. No heap, tested on every level.**

rto5s is a real-time kernel with its own IP stack, TLS 1.3, USB device stack and six industrial
protocols, written in C++26 for STM32 microcontrollers (Cortex-M3, M4, M7 and M33; ESP32-S3 in
progress). A controller built on it speaks OPC UA, Modbus, MQTT, BACnet, EtherCAT and CANopen at the
same time, serves an HTTPS web app with WebSocket and an SSH terminal, and runs IEC 61131-3
programs, without `malloc` and without exceptions.

The five o's stand for **o**pen, **o**bject **o**riented, **o**ptimized and **O**snabrück (Hochschule
Osnabrück).

## Why rto5s

- **Define once, serve on every bus.** The device's registers are described once, in one register model. A generator ([UniversalRegisterAccess](https://github.com/klaus-liebler/universal_register_access)) turns it into the Modbus map, the OPC UA address space, the BACnet objects, the EtherCAT object dictionary with its ESI, the CANopen object dictionary with its EDS and the web UI's types. A new value or a new fieldbus costs no programming.
- **Deterministic memory.** No heap at run time, no exceptions, no RTTI. Every thread stack, packet buffer, TLS pool and session table is a static object; the linker map is the memory budget.
- **Hardware configuration checked by the compiler.** Clock trees, baud rates, dividers and prescalers are template arguments, computed at compile time and checked with `static_assert` against the reference manual's limits. Pins are configured by signal name from ST's pin database, never by number. 20 silicon errata are worked around.
- **Fair under load.** All network services share one thread. TLS handshakes, RSA and large downloads run in bounded background steps, so a Modbus request or an OPC UA Read is answered in about a millisecond even while five downloads run (measured on the board).
- **Secure by default.** TLS 1.3 only (testssl.sh grade A+), OPC UA Basic256Sha256 with Sign and SignAndEncrypt, SSH with public keys only, an own certificate authority profile, PBKDF2 logins in background steps, ARP hardening. Every parser that sees network or USB input is fuzzed.
- **Verified against others.** 1272 host test cases, 23 emulator tests, 83 checks on the real board, and 15 independent references: test suites of open62541 and the BACnet VTS, python-canopen and lely-core as CANopen masters, the OPC Foundation's .NET stack, tlsfuzzer, Autobahn, the Eclipse Paho test broker. See the [test overview](docs/test-overview.md).
- **Measured, not estimated.** Every performance figure is measured on real hardware against FreeRTOS, lwIP, open62541 and TinyUSB on the same chip, compiler and flags ([Performance](docs/performance.md)).
- **Modern C++ without legacy.** Exactly one compiler (GCC 16) and one standard (C++26 with contracts): concepts, `std::inplace_vector`, `#embed`, `constexpr` everywhere. No compatibility layers.

## Architecture

![rto5s architecture: application, register map, protocols, network core, USB, storage, kernel, ports](docs/images/architecture.svg)

Everything above the ports is the same code on every target processor. Even for the host tests on
the PC only the port is exchanged: a mock CPU, simulated links and a simulated USB host take the
place of the hardware. Details: [Architecture](docs/architecture.md).

## What is in it

| Area | Contents |
|---|---|
| **Kernel** | preemptive scheduler with preemption threshold and round robin, task notifications, semaphores, message queues, object and block pools, timer wheel; interrupts above the kernel mask have zero latency; non-blocking log journal and trace |
| **IP stack** | IPv4, ARP (hardened), ICMP, UDP, TCP (RFC 5961, zero-window probes, SYN flood handling), DHCP client and server, DNS, mDNS, SNTP; several interfaces, zero-copy packet buffers |
| **Security** | TLS 1.3 (X25519/P-256, AES-128-GCM, ChaCha20-Poly1305) with Thumb-2 assembly, X.509 with an own CA profile, PBKDF2 accounts, sessions, roles, login throttling |
| **Web** | HTTPS server with content encoding, WebSocket (RFC 6455), an API with background steps, the web app embedded in the image |
| **OPC UA** | binary server (opc.tcp), None and Basic256Sha256 Sign/SignAndEncrypt, sessions, browse, read, write, subscriptions, the full namespace 0 from flash |
| **Modbus** | TCP server, RTU over classic UART or virtual serial port (USB CDC), register bank with write filter and hooks |
| **MQTT** | client, registers as topics, JSON parser and writer |
| **BACnet/IP** | device with register-backed objects, priority arrays, COV, intrinsic alarms, trend logs, BBMD and foreign devices |
| **EtherCAT** | slave stack: SII, AL state machine, mailbox, CoE (SDO, SDO information, PDO assignment), process data with watchdog; LAN9253 driver |
| **CANopen** | slave (CiA 301): NMT, heartbeat producer and consumer, SDO server (expedited, segmented, block), PDOs, SYNC, EMCY, store/restore |
| **USB device** | device stack, CDC-ACM, CDC-NCM (Ethernet over USB), WebUSB, Modbus RTU over a virtual serial port |
| **USB Power Delivery** | USB-C power sink: negotiates fixed voltages and PPS with the power supply |
| **Storage** | SD cards (SDMMC with DMA), FAT12/16/32 with long names, a power-fail-safe flash file system, typed settings in flash |
| **Control** | IEC 61131-3 bytecode VM (ST, FBD, SFC compiled in the browser) with verifier and debugger; stepper moves with a sigmoid ramp computed by the compiler |
| **Device drivers** | INA226, HX711, TMC2209, VL53L0X, TOFSense-F, TCS34725, Feetech servos, WS2812, SSD1306, ST7789, LAN9253, CH224Q |

## Supported Microcontrollers

| Chip | Core | Status | Emulators |
|---|---|---|---|
| STM32H743 | Cortex-M7, 400 MHz | full: networking, USB, SD card, EtherCAT, CAN; on the board | QEMU, Renode (with Ethernet, SD card, USB) |
| STM32H563 | Cortex-M33, 250 MHz | full: networking, USB, SD card, USB PD | QEMU, Renode (with Ethernet, SD card, SPI, I2C, timers) |
| STM32G431 | Cortex-M4, 170 MHz | kernel, drivers | QEMU, Renode |
| STM32F407 | Cortex-M4, 168 MHz | kernel, drivers | Renode |
| STM32F103 | Cortex-M3, up to 72 MHz | kernel, drivers | QEMU, Renode |
| ESP32-S3 | Xtensa LX7, 240 MHz | in progress: boot, CPU port, clocks, GPIO, UART ([plan](docs/esp32s3.md)) | QEMU |

The chips share one driver per peripheral IP (`port/stm32`); a board package names the pins, clocks
and PHY.

## Footprint

The complete network example `fcu_net` on the STM32H743 (HTTPS with WebSocket and a web app, SSH,
Modbus TCP, MQTT, OPC UA with Basic256Sha256, BACnet/IP, DHCP, DNS, mDNS, SNTP): 787 KB flash, of
which 100 KB is a throughput test blob, and 427 KB static RAM, of which 57 KB is DMA memory. Each
service is a separate object: a product links only what it uses.

## Quality

| Level | What runs |
|---|---|
| Host | 1272 GoogleTest cases: kernel on a mock CPU, network over simulated links, USB against a simulated host, peripherals against register simulations; power loss at every flash operation |
| Fuzzing | mutation fuzzers in every run; 11 AFL++ harnesses and all host tests under AddressSanitizer and UBSan on Linux |
| Emulators | 23 tests on six chips in QEMU and Renode, with own peripheral models that keep bus time; the real firmware on a real IP network over a TAP adapter |
| Board | 83 end-to-end checks on the real hardware, driven from a PC, with a PDF report |
| Independent references | open62541 (309 ported cases), BACnet VTS (284 scripts pass), python-canopen, lely-core, OPC Foundation .NET stack, asyncua, tlsfuzzer, testssl.sh (A+), Autobahn (240 of 247), Eclipse Paho |

`python tools/test.py` runs what a change needs. The rules: a non-obvious fix gets a regression test
that fails without it, and a test is never weakened. All of it: [Test overview](docs/test-overview.md).

## Quick start

Requirements: GCC 16 (host and arm-none-eabi), CMake ≥ 3.28, Ninja, Python 3; for the emulator
tests QEMU and Renode ([Testing](docs/testing.md)).

```
cmake --preset host     && cmake --build --preset host     && ctest --preset host
cmake --preset arm      && cmake --build --preset arm      && ctest --preset arm
cmake --preset arm-h743 && cmake --build --preset arm-h743 && ctest --preset arm-h743
```

`host` builds and runs the host tests, `arm` the STM32H563 firmware with its emulator tests,
`arm-h743` the same for the STM32H743; `arm-g431`, `arm-f103`, `arm-f407` and `esp32s3` the other
chips. Your own product: [Your own project and board](docs/integration.md), the examples step by
step: [Examples](docs/examples.md).

## Application example: Factory-in-a-Box

rto5s drives the **Factory Control Unit (FCU)** of Hochschule Osnabrück's Factory-in-a-Box, a
learning factory for automation engineering. The FCU controls a conveyor, sensors, steppers and
frequency converters; students program it in IEC 61131-3 in the browser, watch it over OPC UA,
Modbus, MQTT and BACnet, and connect it to fieldbus masters over EtherCAT and CANopen.

- **Board:** FCU revision 3 with STM32H743VIT6, LAN8742A Ethernet, LAN9253 EtherCAT with two ports, CAN, USB-C, SD card, ST7789 display (`boards/fcu_rev3`); revisions 1 and 2 with the STM32H563 (`boards/fcu`)
- **Firmware:** the FCU's own repository, with rto5s as a submodule: web UI, PLC compiler, generated register maps, EDS and ESI files
- **Tested:** the [hardware end-to-end test](docs/hwtest.md) and the [conformance suites](docs/conformance.md) run against this board

## Documentation

Start with the [documentation index](docs/README.md). The most important pages:

| Getting started | Reference | Quality |
|---|---|---|
| [Architecture](docs/architecture.md) | [Kernel](docs/kernel.md) | [Test overview](docs/test-overview.md) |
| [Examples](docs/examples.md) | [Networking](docs/networking.md) | [Testing](docs/testing.md) |
| [Your own project and board](docs/integration.md) | [OPC UA](docs/opcua.md), [Modbus](docs/modbus.md), [MQTT](docs/mqtt.md), [BACnet](docs/bacnet.md) | [Hardware end-to-end test](docs/hwtest.md) |
| [Security](docs/security.md) | [EtherCAT](docs/ethercat.md), [CANopen](docs/canopen.md), [USB device](docs/usb.md), [USB Power Delivery](docs/usb-pd.md) | [Performance](docs/performance.md) |

Rules for contributors (compiler, language standard, workarounds, tests) are in [CLAUDE.md](CLAUDE.md).

## License

rto5s is licensed under the [European Union Public Licence v. 1.2](LICENSE)
(`SPDX-License-Identifier: EUPL-1.2`), a copyleft licence: whoever passes on a modified rto5s,
also as a network service, publishes the modifications under the EUPL. The EUPL is compatible with
the GPLv2 and GPLv3, among others (its Appendix). For other licensing terms, contact the author.

Exceptions, each marked in its files: the USB Power Delivery sink (`include/rtos/usb_pd`) is ported
from Manuel Bleichenbacher's library and stays MIT; the QEMU machine models (`emulation/qemu`,
`emulation/qemu-esp32`) are GPL-2.0-or-later, as QEMU requires; the ESP32-S3 Wi-Fi tables taken
from ESP-IDF and Espressif's Wi-Fi libraries (linked, not in the repository) are Apache-2.0; the fonts and symbols in `fonts/`,
the imported JSON test suites and the BACnet VTS scripts (`third_party/vts`, public domain) keep
their own licences, stated next to them. wolfSSL and wolfSSH (TLS, crypto, SSH) are licensed under
GPLv3 or under a commercial license from wolfSSL Inc.; a closed product needs the commercial
license.
