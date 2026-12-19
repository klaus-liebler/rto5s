# rto5s documentation

Every page about a part of rto5s has the same order: what it is and what it is for, how to use it,
how it works, and at the end **Tests**: what checks it, on which level. All tests on one page:
[Test overview](test-overview.md).

## Getting started

| Page | Contents |
|---|---|
| [Architecture](architecture.md) | the layers, threads and interrupts, memory model, source tree |
| [Examples](examples.md) | the apps in `apps/`, step by step: the skeleton, the self-test, a complete network product, measuring |
| [Your own project and board](integration.md) | rto5s as the base of a product: CMake, board package, putting the services together, certificates, sizing memory, testing |
| [Configuration](configuration.md) | the application's `rto5s_config.hpp`: kernel, port and network stack settings, their defaults (lwIP's where lwIP has them) |
| [Design decisions](decisions.md) | decisions backed by measurements: zero-copy TLS, the memory pool, one network thread, ARP |

## Kernel and platform

| Page | Contents |
|---|---|
| [Kernel](kernel.md) | threads, scheduling, synchronisation, execution contexts, rules, CPU ports |
| [Logging](logging.md) | non-blocking log journal with independent readers |
| [Silicon errata](errata.md) | every erratum of the supported chips: worked around, not applicable, or accepted |
| [ESP32-S3 port](esp32s3.md) | the port in progress: toolchain, boot, CPU port, drivers, Wi-Fi plan |

## Communication

| Page | Contents |
|---|---|
| [Networking](networking.md) | IP stack, interfaces, the network thread, HTTPS and WebSocket, SSH log terminal, fairness, your own server |
| [W5500](w5500.md) | Ethernet on SPI for chips without a MAC: driver, wiring, limits, demo |
| [Security](security.md) | certificates and the project CAs, TLS, authentication, OPC UA trust, ARP hardening, robustness |
| [OPC UA](opcua.md) | server, security policies, address space, subscriptions; test cases ported from open62541 |
| [Modbus](modbus.md) | Modbus TCP and RTU, the register map every protocol serves |
| [MQTT](mqtt.md) | MQTT client, registers as topics, JSON |
| [BACnet](bacnet.md) | BACnet/IP device: objects, services, COV, alarms, trend logs, BBMD; the VTS scripts |
| [EtherCAT](ethercat.md) | slave stack: SII, AL state machine, mailbox, CoE, process data; LAN9253 driver |
| [CANopen](canopen.md) | slave over the EtherCAT object dictionary: NMT, heartbeat, SDO, PDO, SYNC, EMCY; python-canopen and lely-core as masters |
| [USB device](usb.md) | device stack, CDC-ACM, CDC-NCM, WebUSB, Modbus RTU over a virtual serial port |
| [USB Power Delivery](usb-pd.md) | the board as a USB-C power sink: fixed voltages and PPS, the UCPD driver |

## Application building blocks

| Page | Contents |
|---|---|
| [PLC](plc.md) | bytecode VM for IEC 61131-3 programs: machine model, image format, verifier, instruction set |
| [Storage](storage.md) | SD cards, FAT12/16/32, a power-fail-safe flash file system, settings in flash |
| [Motion](motion.md) | stepper moves with a sigmoid ramp computed by the compiler |
| [Display, menu and dashboard](display.md) | fonts, drawing, SSD1306 and ST7789, a menu and dashboard behind one button |
| [Command terminal](terminal.md) | text commands from a generated catalog |
| [Device drivers](devices.md) | INA226, HX711, TMC2209, VL53L0X, TOFSense, TCS34725, Feetech servos, WS2812 |

## Quality

| Page | Contents |
|---|---|
| [Test overview](test-overview.md) | every test on one page: key figures, levels, protocols by level, independent references, gaps |
| [Testing](testing.md) | how to run each level: host tests, QEMU, Renode, the network test |
| [Sanitizers and fuzzing](fuzzing.md) | AddressSanitizer and AFL++ on Linux: harnesses, campaigns, findings |
| [Hardware end-to-end test](hwtest.md) | the FCU revision 3 on the bench: test firmware, C# runner, PDF report |
| [Conformance tests](conformance.md) | tlsfuzzer, testssl.sh, Autobahn, Paho, ssh-audit against the board |
| [Performance](performance.md) | rto5s against FreeRTOS, open62541, lwIP and TinyUSB, measured on the board |
