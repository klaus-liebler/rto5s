<!-- SPDX-License-Identifier: MIT -->
# Components

Status 2026-12-15. What rto5s offers as components, how an application chooses them, and what
was taken over from Klaus's older libraries (`C:\repos\stm32_libs`, `C:\repos\espidf-components`).

## The component model

An application *composes*: it includes the headers of what it uses and instantiates the templates
with its buses, pins and configuration. Three kinds of components:

| Kind | Examples | Chosen by | Compiled |
|---|---|---|---|
| Header-only | kernel, sync, net, devices, led, display, motion, modbus, usb, web | `#include` in the application | only what the application instantiates (templates); nothing for a component nobody includes |
| With sources (a static library) | tls (`rtos_tls`), opcua, bacnet, plc, update, wifi, audio | the application's headers - the library is needed exactly when a header it implements is included | once per build tree; the linker takes only referenced objects (`--gc-sections`) |
| Chip and board packages | `port/<chip>`, `boards/<board>` | the preset (`RTOS_CHIP`, one chip per build tree) | what the firmware references |

Configuration is not part of the selection: register values are template arguments (computed and
checked at compile time), application-wide values come from the application header
(`rto5s_config.hpp`, [configuration.md](configuration.md)). Libraries never read that header
(`RTOS_LIBRARY_TU`), so one library build serves every application of a tree.

**The catalog** is C# in the builder: [Components.cs](../tools/builder/rto5s_builder/Components.cs)
(name, description, header directories, library, sources, third-party code and licence).

```
dotnet run --project tools/builder/rto5s_builder -- Components
dotnet run --project tools/builder/rto5s_builder -- Components --app apps/esp32s3/io_demo.cpp
```

The first checks the catalog against the tree (every header of `include/rtos` belongs to exactly
one component - a file entry wins over its directory -, every source of `src/` to one library,
every listed file exists) and lists the components. With `--app` (files or directories,
repeatable) it follows the application's includes through rto5s, the chip packages and the
boards, and reports the components used, the libraries to link (a library counts when a header
one of its sources implements - the source's first rto5s include - is reached) and the
third-party code that goes into the firmware with its licence. For `fcu_net` and `esp32s3_io` the
libraries it derives are exactly the `LIBRARIES` lists of their CMake files.

What is still in CMake: the `LIBRARIES` list of each `rtos_add_firmware()` and the `add_library()`
of the seven libraries. Next step (proposal, needs Klaus's decision): the builder generates both
from the catalog and the application's includes (`generated/<app>/components.cmake`), so an
application is described only by its sources, its configuration header and its preset - CMake
keeps compiling, nobody writes library lists any more.

## Taken over on 2026-12-15

All header-only, templates over the bus (`devices::I2cBus`: `stm32::I2cMaster`,
`stm32::v1::I2cMaster`, `esp32s3::I2cMaster` - the same upward interface on every chip), host tests
against simulated chips in [sensors_test.cpp](../tests/sensors_test.cpp), every driver instantiated
with the FCU's buses in [drivers_check.cpp](../apps/drivers_check.cpp).

- **I2C sensor abstraction** ([i2c_sensor.hpp](../include/rtos/devices/i2c_sensor.hpp)): the
  predecessor's state machine (probe, initialize, trigger, readout) as the concept `PolledSensor`
  (static steps that never block and return how long to wait) and `SensorRunner<Sensor>`, which
  drives one sensor from any thread's loop with the current time, and probes it again after a
  failure or while it is missing.
- **Sensors**: AHT20/21 ([aht2x.hpp](../include/rtos/devices/aht2x.hpp)), BH1750
  ([bh1750.hpp](../include/rtos/devices/bh1750.hpp)), HDC1080
  ([hdc1080.hpp](../include/rtos/devices/hdc1080.hpp)), CCS811
  ([ccs811.hpp](../include/rtos/devices/ccs811.hpp)), ADS1115
  ([ads1115.hpp](../include/rtos/devices/ads1115.hpp)), MS4525DO
  ([ms4525do.hpp](../include/rtos/devices/ms4525do.hpp)), MPU-6050
  ([mpu6050.hpp](../include/rtos/devices/mpu6050.hpp)), LSM6DS3
  ([lsm6ds3.hpp](../include/rtos/devices/lsm6ds3.hpp)).
- **Actuators**: PCA9555 I/O expander ([pca9555.hpp](../include/rtos/devices/pca9555.hpp)),
  PCA9685 PWM ([pca9685.hpp](../include/rtos/devices/pca9685.hpp), prescaler at compile time,
  staggered ON times, writes only what changed), TAS5805M amplifier
  ([tas5805m.hpp](../include/rtos/devices/tas5805m.hpp): TI's start-up sequence, analog gain as a
  board constant, the predecessor's volume scale, mono mix, faults, PPC3 tables).

Bugs of the predecessors that the ports fix: HDC1080 read its 16-bit values little-endian and, in
mode 0, restarted conversions instead of reading them; MS4525DO converted the temperature as
counts / 10 °F; BH1750 ignored the halved lux of H-resolution mode 2; PCA9555 set the direction
before the output level (a short pulse at the power-on level); the sensors slept inside their
initialization.

Second round, the same day (datasheets: DS2482-100 Rev 10, DS18B20, NAU88C22 Rev 1.1, FUSB302B):

- **Controllers** ([control/pid.hpp](../include/rtos/control/pid.hpp)): `Pid` with conditional
  integration and `PidT1` (difference equation, three anti-windup modes); values in, output out,
  wrap-safe cycle timing. Fixed from the predecessor: `Direction::reverse` was ignored, Tn = 0
  divided by zero, the PID-T1's state limit added the working point instead of subtracting it.
- **1-Wire** ([onewire.hpp](../include/rtos/devices/onewire.hpp), [ds2482.hpp](../include/rtos/devices/ds2482.hpp),
  [ds18b20.hpp](../include/rtos/devices/ds18b20.hpp)): the master as a concept (reset, bytes,
  search triplet, strong pullup), the ROM search of application note 187, the DS2482-100 over
  I2C, DS18B20s found by search and converted together (parasite power supported). Tests against a
  DS2482 model with simulated devices ([onewire_test.cpp](../tests/onewire_test.cpp)).
- **NAU88C22** ([nau88c22.hpp](../include/rtos/devices/nau88c22.hpp)): the datasheet's pop-free
  power-up, BTL or stereo speakers, MCLK divider and sample-rate filter at compile time, volume
  and mute. The predecessor switched on everything (PLL, microphone bias, ADC path).
- **FUSB302B** ([usb_pd/fusb302.hpp](../include/rtos/usb_pd/fusb302.hpp)): the PD controller as
  the PHY of the existing `usb_pd::Sink`; attach by VBUS and BC_LVL, GoodCRC and retries in the
  chip, everything in one thread (I2C cannot run in an interrupt). Tested against a register
  model with the real Sink ([fusb302_test.cpp](../tests/fusb302_test.cpp)); not yet on a board.
- **RTTTL** ([audio/rtttl.hpp](../include/rtos/audio/rtttl.hpp)): `rtttl::melody<"...">` is parsed
  by the compiler (a syntax error is a compile error), `MelodyPlayer` plays it on a `ToneOutput`
  (a buzzer on a PWM) without blocking.

To check on hardware (values from the datasheets, not yet measured): the MS4525DO temperature
transfer function, the LSM6DS3 gyroscope sensitivity (the predecessor's 131 LSB/(°/s) differs from
the datasheet's 114.3 at ±250 °/s).

## Inventory

Source: `C:\repos\espidf-components` (MIT, Klaus) and `C:\repos\stm32_libs` (Klaus). There is no
`C:\repos\espidf`; nearby are `espidf-components-lcd`, `espidf-component-webmanager` and
`espidf-blemesh` (not part of this inventory; the display and web manager already have rto5s
successors: `rtos/display`, `rtos/web`).

Effort: S = a few hours, M = a day, L = several days.

### espidf-components

| Module | What it does | In rto5s? | Take over? | Effort | Licence |
|---|---|---|---|---|---|
| i2c, i2c_sensor | I2C bus/device interfaces, sensor state machine | **yes, now**: `devices/i2c.hpp` (I2cBus/I2cController), `devices/i2c_sensor.hpp` | done | - | MIT |
| aht_sensor | AHT20/21 humidity, temperature | **yes, now** `aht2x.hpp` | done | - | MIT |
| bh1750 | ambient light | **yes, now** `bh1750.hpp` | done | - | MIT |
| hdc1080 | humidity, temperature | **yes, now** `hdc1080.hpp` | done | - | MIT |
| ccs811 | eCO2/TVOC | **yes, now** `ccs811.hpp` (without firmware flashing, nWAKE) | done | - | MIT (after M. Pennings' library, MIT) |
| ads1115 | 16-bit ADC | **yes, now** `ads1115.hpp` | done | - | MIT |
| ms4525 | differential pressure (pitot) | **yes, now** `ms4525do.hpp` | done | - | MIT |
| mpu6050 | IMU | **yes, now** `mpu6050.hpp` (without complementary filter) | done | - | MIT |
| lsm6ds3 | IMU + Kalman filter | **yes, now** `lsm6ds3.hpp`; the Kalman filter not | filter: no (GPL-2.0, TKJ Electronics) - a new MIT filter if needed | S | MIT / GPL-2.0 |
| pca9555 | 16-bit I/O expander | **yes, now** `pca9555.hpp` | done | - | MIT |
| pca9685 | 16-channel PWM | **yes, now** `pca9685.hpp` | done | - | MIT |
| tas580x | TAS5805M amplifier | **yes, now** `tas5805m.hpp` (control port) | done; the ESP-ADF register table no (see below) | - | MIT / ESPRESSIF MIT |
| bme280 | pressure, humidity, temperature | yes (`bme280.hpp`) | - | - | BSD-3 (Bosch) |
| vl53l0x | time of flight | yes (`vl53l0x.hpp`, single ranging) | the predecessor's extra registers (timing budget) only on demand | S | MIT |
| audio | MP3 player (AudioPlayer, codec manager, sounds) | yes: `audio/mp3.hpp`, `audio/player.hpp`; minimp3 at upstream HEAD (eeac2cf, checked 2026-12-15) | the I2S sink for ESP32-S3 (continuous DMA, see below) | M | MIT, minimp3 CC0 |
| max98357, ns4168 | I2S amplifiers with an enable pin | no | yes, with the I2S sink: only a GPIO for SD/CTRL | S | MIT |
| nau88c22 | audio codec (labathome) | **yes, now** `nau88c22.hpp` (control port; playback needs the I2S sink, below) | done | - | MIT |
| led, rgbled | single LEDs, RGB strips, animations, RMT | yes (`led/led.hpp`, `led/strip.hpp`, `esp32s3/led_rmt.hpp`, `devices/ws2812.hpp` for STM32 timer+DMA) | - | - | MIT |
| ds2482 | I2C to 1-Wire bridge | **yes, now** `onewire.hpp` (master concept, ROM search, CRC), `ds2482.hpp` (DS2482-100; not the -800) | done | - | MIT |
| ds18b20ext | DS18B20 on ESP-IDF's onewire_bus | **yes, now** `ds18b20.hpp` on any 1-Wire master | masters without DS2482: `onewire_usart.hpp` (STM32), `onewire_rmt.hpp` (ESP32-S3) ([Devices](devices.md#1-wire-without-a-bridge-chip)) | - | MIT |
| rotenc | rotary encoder on PCNT | partly: `esp32s3/pcnt.hpp`, STM32 timer encoder mode | a small encoder component (steps, acceleration) | S | MIT |
| adc_buttons_and_encoder | buttons and an encoder on one ADC pin | no | yes, header-only on the ADC drivers | S | MIT |
| pidcontroller | PID and PID-T1 controller templates | **yes, now** `control/pid.hpp` | done | - | MIT |
| ringtones | RTTTL buzzer melodies (+ TS converter) | **yes, now** `audio/rtttl.hpp`: parsed by the compiler (no converter), `MelodyPlayer` on any `ToneOutput` | done | - | MIT |
| fft | arduinoFFT | no | no (GPL-3.0); if needed a new MIT radix-2 FFT | S | GPL-3.0 |
| usb-pd | FUSB302 PD sink | **yes, now** `usb_pd/fusb302.hpp`: the FUSB302B as PHY of `usb_pd::Sink` (AUTO_CRC, AUTO_RETRY, polled in a thread) | done; test on a board with the chip | - | MIT (PD_UFP, Ryan Ma; only the PHY idea remains) |
| modbus_rtu | Modbus RTU server | yes (`modbus/`) | - | - | MIT |
| nrf24, milight, rx470c | 2.4 GHz radio, MiLight remote protocol, 433 MHz receiver | no | on demand (sensact) | M | MIT |
| hoymiles | Hoymiles inverter protocol over nRF24 | no | on demand, with nrf24 | M | MIT |
| syslogudp | syslog over UDP | no | yes, as a `log` sink in the network thread | S | MIT |
| otamanager, wifi_sta_softap, ethernet, spifilesystem | ESP-IDF OTA, Wi-Fi, Ethernet, SPIFFS | yes (own: `update/`, `wifi/`, `net/`, `fs/`, `storage/`) | - | - | - |
| common, errorcodes | ESP-IDF helpers, error enum | not needed (`std::optional`, contracts) | no | - | MIT |
| flatbuffers-25.1.24 | FlatBuffers library | no (BestBinaryBuffers in the builder) | no | - | Apache-2.0 |

### stm32_libs

| Module | What it does | In rto5s? | Take over? |
|---|---|---|---|
| common_stm32 (gpio pin generator, timer capabilities, logging, HAL selector) | STM32 HAL helpers | yes, replaced: `port/stm32`, pin database (`pin_functions.hpp`, `tools/gen_pin_functions.py`), `rtos/log` | no |
| hx711 | load cell ADC | yes (`devices/hx711.hpp`, on SPI) | - |
| tmc2209 | stepper driver over UART | yes (`devices/tmc2209.hpp`) | - |
| sigmoid_stepper | sigmoid acceleration profiles | yes (`motion/sigmoid_stepper.hpp`) | - |
| modbus | Modbus RTU/TCP servers | yes (`modbus/`, `net/modbus_tcp_server.hpp`) | - |
| usb_pd | USB PD sink on UCPD (PDController, decoder, ThreadX scheduler) | yes (`usb_pd/`, `port/stm32/ucpd.hpp`) | the protocol analyzer only if wanted |
| tinyusb_port | TinyUSB on STM32 | replaced by rto5s's own USB stack (`usb/`, `port/dwc2`) | no |

Everything of `stm32_libs` is in rto5s. The local checkout has no uncommitted changes and nothing
unpushed (GitHub `klaus-liebler/stm32_libs`, last commit 2026-10-04). It is still a git submodule of
`factory_in_a_box` (`factory_in_a_box/stm32_libs`, a separate checkout); the FCU firmware's CMake
does not use it (one mention in its `docs/build-process.md`). Deleting `C:\repos\stm32_libs` loses
nothing; the submodule entry in `factory_in_a_box` is a separate decision.

## Open for the TAS5805M and the NAU88C22 to play

Both drivers are the control port. For sound, the ESP32-S3 needs an `AudioSink` (player.hpp) on I2S:
`esp32s3::I2s` sends one buffer and stops the clocks after it (TX_STOP_EN). The TAS5805M wants
clocks without gaps (it mutes and re-locks when they stop), so the sink needs a continuous
transmit: a ring of GDMA descriptors, the thread refilling the half that has been sent. Its test:
the I2S model of Espressif's QEMU (frames in order, no gap) and the board with the amplifier
(coordinate with the thread that has the board). The amplifier's start (`enter_hiz()` after the
clocks run, `play()` 5 ms later) belongs into that sink's `power()`.

Not taken from the predecessor: its 1700-entry register table (`tas5805m_reg_cfg.h`, ESP-ADF's
tuning for the Korvo DU1906 speaker). Its licence, the "ESPRESSIF MIT License", permits use on
Espressif products only; rto5s is MIT for every chip. A board's own tuning from TI's PPC3 goes in
through `Tas5805m::apply()`.
