# Device drivers

[include/rtos/devices](../include/rtos/devices) has drivers for the chips around the FCU, ported from its firmware. They are templates over a bus: an I2C bus with a static `write_read()` (`stm32h5::I2cMaster<Id, Config>`, polled, or `I2cMaster<Id, Config, Wait>` interrupt-driven: the calling thread sleeps while the bytes move), an SPI master, or a byte channel (`BufferedUart`) with a clock. Configuration values (shunt, current range, integration time, gain) are template arguments and become register values at compile time. Every driver is tested on the host against a simulated bus ([devices_test.cpp](../tests/devices_test.cpp)) and instantiated with the real buses in [drivers_check.cpp](../apps/drivers_check.cpp).

| Chip | Header | Bus | What it does |
|---|---|---|---|
| TI INA226 | [ina226.hpp](../include/rtos/devices/ina226.hpp) | I2C | bus voltage, shunt voltage, current, power; calibration computed and range-checked from shunt and maximum current |
| ST VL53L0X | [vl53l0x.hpp](../include/rtos/devices/vl53l0x.hpp) | I2C | single-shot distance, non-blocking (`start()`, `poll()`) |
| Nooploop TOFSense-F/F2 (Waveshare TOF Laser Range Sensor Mini, SKU 28761) | [tofsense_f.hpp](../include/rtos/devices/tofsense_f.hpp) | I2C | laser rangefinder 0.02 .. 7.8 m (F2 Mini), measures continuously: `read()` = distance, status, signal strength in one block read; address 0x08 + ID (set with NAssistant, like the I2C mode); 5 V supply |
| ams TCS34725 | [tcs34725.hpp](../include/rtos/devices/tcs34725.hpp) | I2C | clear/red/green/blue in one block read; ATIME from the integration time |
| Avia HX711 | [hx711.hpp](../include/rtos/devices/hx711.hpp) | SPI (MOSI clocks, MISO samples) | 24-bit load cell readings, moving average; the 8 clock bytes run from the TxFIFO without a pause (see below) |
| WIZnet W5500 | [w5500.hpp](../include/rtos/devices/w5500.hpp) | SPI, optional INTn and RSTn | Ethernet MAC and PHY as a network interface of the stack ([W5500](w5500.md)) |
| Trinamic TMC2209 | [tmc2209.hpp](../include/rtos/devices/tmc2209.hpp) | single-wire UART (with echo) | init (micro steps, StealthChop), currents, internal step generator, sensorless homing with StallGuard4 (StealthChop, CoolStep off, as the datasheet requires): SG_RESULT polled over UART and/or the DIAG output by edge interrupt (stop ~1 ms after the stall; DIAG from a driver error, reset or charge pump undervoltage fails the homing); `velocity()` in full steps/s at the set microstep resolution |
| Feetech STS servos | [feetech_sts.hpp](../include/rtos/devices/feetech_sts.hpp) | UART (1 Mbit/s) | sync write of positions, feedback, torque; `write` (registers), `store` (EEPROM, unlocked only for the write), `set_id` (new bus address) |
| WS2812 LEDs | [ws2812.hpp](../include/rtos/devices/ws2812.hpp) | timer + DMA | timing from the timer clock, bit slots for the compare register |
| Aosong AHT20/AHT21 | [aht2x.hpp](../include/rtos/devices/aht2x.hpp) | I2C | humidity, temperature; calibration repair of an uncalibrated chip, CRC checked (`PolledSensor`) |
| Rohm BH1750 | [bh1750.hpp](../include/rtos/devices/bh1750.hpp) | I2C | ambient light in millilux, mode as template argument (`PolledSensor`) |
| TI HDC1080 | [hdc1080.hpp](../include/rtos/devices/hdc1080.hpp) | I2C | humidity, temperature, resolutions and heater at compile time (`PolledSensor`) |
| ams CCS811 | [ccs811.hpp](../include/rtos/devices/ccs811.hpp) | I2C | eCO2, TVOC; application start, environment compensation, baseline (`PolledSensor`) |
| TI ADS1115 | [ads1115.hpp](../include/rtos/devices/ads1115.hpp) | I2C | 16-bit ADC, single-shot; config word, range and rate at compile time; cycles the configured channels (`PolledSensor`) |
| TE MS4525DO | [ms4525do.hpp](../include/rtos/devices/ms4525do.hpp) | I2C | differential pressure in mPa and temperature, output types A/B (`PolledSensor`) |
| InvenSense MPU-6050 | [mpu6050.hpp](../include/rtos/devices/mpu6050.hpp) | I2C | acceleration, rotation, temperature in one burst (`PolledSensor`) |
| ST LSM6DS3 | [lsm6ds3.hpp](../include/rtos/devices/lsm6ds3.hpp) | I2C | acceleration, rotation (`PolledSensor`) |
| NXP PCA9555 | [pca9555.hpp](../include/rtos/devices/pca9555.hpp) | I2C | 16 I/O; output levels before directions, polarity |
| NXP PCA9685 | [pca9685.hpp](../include/rtos/devices/pca9685.hpp) | I2C | 16 PWM channels; prescaler at compile time, staggered ON times, `flush()` writes only changed channels |
| TI TAS5805M | [tas5805m.hpp](../include/rtos/devices/tas5805m.hpp) | I2C | class-D amplifier control: TI's start-up sequence, volume, mono mix, faults, PPC3 tables (`apply()`) |
| Nuvoton NAU88C22 | [nau88c22.hpp](../include/rtos/devices/nau88c22.hpp) | I2C | audio codec control: the datasheet's pop-free power-up, BTL or stereo speakers, MCLK divider at compile time, volume |
| Maxim DS2482-100 | [ds2482.hpp](../include/rtos/devices/ds2482.hpp) | I2C | 1-Wire master (`onewire::OneWireMaster`): reset, bytes, search triplet, strong pullup; ROM search in [onewire.hpp](../include/rtos/devices/onewire.hpp) |
| 1-Wire on a USART (STM32) | [onewire_usart.hpp](../port/stm32/include/rtos/port/stm32/onewire_usart.hpp) | USART + 2 DMA channels, one pin | 1-Wire master without a bridge chip (see below) |
| 1-Wire on the RMT (ESP32-S3) | [onewire_rmt.hpp](../port/esp32s3/include/rtos/port/esp32s3/onewire_rmt.hpp) | RMT, 1 transmit + 1 receive channel, one pin | 1-Wire master without a bridge chip (see below) |
| Maxim DS18B20 | [ds18b20.hpp](../include/rtos/devices/ds18b20.hpp) | 1-Wire | temperature; `Ds18b20Bus` finds all, converts them together, reads each (CRC checked) |
| onsemi FUSB302B | [usb_pd/fusb302.hpp](../include/rtos/usb_pd/fusb302.hpp) | I2C | USB Type-C/PD controller as the PHY of `usb_pd::Sink` (polled in a thread) |

Sensors that convert for a while satisfy `devices::PolledSensor` ([i2c_sensor.hpp](../include/rtos/devices/i2c_sensor.hpp)): `probe()`, `init()`, `trigger()`, `readout()` never block and return how long to wait before the next step. `SensorRunner<Sensor>` drives one from any thread's loop (`poll(now_ms)`), probes it again after a failure or while it is missing, and keeps the last reading. Their tests are in [sensors_test.cpp](../tests/sensors_test.cpp); where they come from: [components.md](components.md).

Drivers that wait for an answer (TMC2209, Feetech) block the calling thread for a few milliseconds: they belong in an I/O thread, never in the network thread.

## SPI: polling, or DMA with the thread asleep

Every SPI master has the same blocking calls (`write`, `read`, `transfer`; concept `SpiBus`,
[spi.hpp](../include/rtos/devices/spi.hpp)), so a device driver takes any of them. What the CPU does
while the bytes move depends on the master:

| Chip | Polled | Long transfers by DMA, the thread asleep | Tested |
|---|---|---|---|
| STM32H5, H7 | `SpiMaster<Id, {...}>` | `SpiDmaMaster<SpiMaster<...>, TxDma, RxDma, Wait, min_bytes>` | Renode `spi_dma_renode`, `h743_spi_dma_renode` |
| ESP32-S3 | `SpiMaster<{...}>` | `SpiMaster<{..., .dma_channel, .dma_min_bytes}, Wait>` | QEMU `esp32s3_spi_dma_qemu` |
| STM32G4 | `SpiMaster<Id, {...}>` | - | |

- **One interrupt per transfer**, at its end. `Wait` is the application's policy (concept `SpiWait`), usually a
  semaphore; the interrupt handler calls the master's `on_irq()` and needs a kernel-aware priority.
- **Short transfers stay polled**, below `min_bytes` (`rtos::config::spi::dma_min_bytes`, 64).
- **Memory:** a buffer the DMA must not use is polled, not refused. STM32H7: only `RTOS_DMA_BUFFER` goes by
  DMA (the DTCM is out of reach, the AXI SRAM cached). STM32H5: internal SRAM and flash. ESP32-S3: internal RAM.
- **`read()`** needs no second buffer for the fill bytes: they come from the receive buffer itself.
- **Timeout:** the transfer and its DMA channels are stopped, nothing is written to the buffer after the return.

The test firmware [apps/spi_dma](../apps/spi_dma/main.cpp) runs on an SPI with MOSI connected to MISO: sizes from 1
to 4000 bytes at every alignment, other memory, a timeout, and the CPU left for another thread while 20 frames
of 1514 bytes move (polled none, by DMA nearly all). It has not run on hardware yet; the emulators model neither
the H7's data cache nor the bus load.

## HX711 on an SPI master

The HX711 has no SPI. Its clock input PD_SCK hangs on MOSI, and every byte `0x55` gives four clock pulses. PD_SCK high for more than 60 µs powers the chip down; a reading in progress is lost and the chip comes back at channel A, gain 128, after 400 ms of settling. Two things keep PD_SCK low when it must be:

- between transfers: the last byte of every transfer is `0x00`, `init()` drives MOSI low once, and the SPI keeps its pins driven while disabled (`AFCNTR`), at the level of the last bit;
- during a transfer: `SpiMaster` fills the TxFIFO before it sets `CSTART`. A master whose TxFIFO runs empty mid-transfer suspends SCK with MOSI at the last bit, and every `0x55` ends with a 1: an interrupt of more than 60 µs between two TXDR writes used to power the chip down. All 8 bytes now sit in the FIFO before the first bit goes out (`Hx711` checks `Spi::fifo_frames >= 8` at compile time), so the transfer runs in hardware alone.

Without polling at all: the DOUT falling edge (conversion ready) raises an EXTI interrupt (`stm32h5::ExtiLine`), whose handler calls `start_read()` - the 8 bytes into the TxFIFO, `CSTART`, return. The SPI's end-of-transfer interrupt calls `complete()`: the RxFIFO holds the 64 sampled bits, they are decoded and stored, the average is published (an atomic: `average()` is safe from any thread). Mask the DOUT line between the two, the data bits toggle DOUT.

The Renode test `hx711_renode` ([apps/hx711](../apps/hx711/main.cpp)) checks all of this against a bit-timed SPI model and an HX711 model ([Testing](testing.md#hx711-test-renode)).

## INA226: conversion ready on ALERT

`enable_conversion_ready_alert()` sets MASK/ENABLE.CNVR: ALERT (open drain, active low) goes low when a measurement is done and stays low until `acknowledge()` reads MASK/ENABLE. An EXTI interrupt on the ALERT pin tells the thread when `read()` has new values instead of reading on a fixed period. The default configuration (0x4327: 4 averages, 1.1 ms per conversion) gives a new measurement every 8.8 ms.

## 1-Wire without a bridge chip

The native masters satisfy the same concept as the DS2482 (`onewire::OneWireMaster`), so the ROM search and `Ds18b20Bus` run on them unchanged. The bus needs one open-drain pin and its external pull-up (DS18B20: 4.7 kΩ). The calling thread sleeps during every transfer, in a `onewire::TransferWait` that the application implements with a semaphore or a notification.

| Chip | Driver | How | Tested |
|---|---|---|---|
| STM32H5/G4/H7 (new USART), F1/F4 (first generation) | `stm32h5::OneWireUart<Id, {.kernel_hz, .pin}, TxDma, RxDma, Buffer, Wait>` and the same in `stm32g4`, `stm32h7`, `stm32f1`, `stm32f4` | half-duplex USART (Maxim application note 214): reset at 9600 baud, a slot is a byte at 115200 baud, 8 slots per DMA transfer | Renode `onewire_renode` (H563), `onewire_f103_renode`; G4, H7 and F4 are only built (`drivers_check`) |
| ESP32-S3 | `esp32s3::OneWireRmt<{.tx_channel, .rx_channel, .pin, .source_hz}, Wait>` | the slots are RMT symbols, a receive channel on the same pad measures the lows | QEMU `esp32s3_onewire_qemu` |

None of them has run on a real board yet.

The pulses are checked at compile time against the DS18B20's limits ([onewire_line.hpp](../include/rtos/devices/onewire_line.hpp), which names the sources); `rto5s_config::onewire` changes them ([Configuration](configuration.md)).

**Strong pullup** (`write_byte_power`, parasite-powered devices): the end-of-transfer interrupt makes the pin push-pull and high, until the next reset or transfer. The DS18B20 wants it within 10 µs after the command. On the STM32 the DMA interrupt may run above the kernel's priority, so critical sections do not delay it. The ESP32-S3 has one interrupt for the whole RMT, which also wakes the thread: there the application must not mask interrupts for longer than about 7 µs at that moment.

**Parasite-powered conversions:** reading the results ends the strong pullup, so `Ds18b20Bus` counts the conversion time only from when the command is out: `Ds18b20Config::command_ms` (default 10 ms) after the `now_ms` passed to `poll()`. The command itself takes 2 to 4 ms; set a larger value if other threads can hold up the calling thread for longer.

The test ([apps/onewire](../apps/onewire/main.cpp)) is the same for all chips. Both emulators model a bus with two DS18B20 with a supply, one parasite-powered and a device of another family; the devices check every slot against the datasheet, and the parasite-powered one converts only with the strong pullup.

## I2C target: the chip as an I2C EEPROM

[i2c_target.hpp](../include/rtos/devices/i2c_target.hpp) is the target (slave) side, the same for every chip: a driver (`devices::I2cTargetDriver`: `init(handler)`, `on_interrupt()`, `disable()`) hands the bus events to a handler (`devices::I2cTargetHandler`: `start(read)`, `write(byte)`, `read()`, `stop(unsent)`). The drivers hold SCL (clock stretching) until the handler has answered, so the handler may take as long as it needs; `stop(unsent)` reports the bytes the driver fetched ahead and never sent.

`EepromTarget<Size, AddressBytes, Hooks>` makes the chip look like an I2C EEPROM (24Cxx): the first bytes of a write set the address (big-endian, 1 or 2 bytes), the rest is stored there; a read starts at the address, which counts on and wraps at `Size`. Hooks: `pre_read(memory, address)` runs when a read is addressed, before its first byte (fill the memory with fresh values there), `post_write(memory, address, length)` after the STOP (or repeated START) that ends a write with data.

| Chip | Driver | Tested |
|---|---|---|
| STM32H5/G4/H7 | `stm32h5::I2cTarget<I2cId, {.kernel_hz, .address, .bus_hz}, Handler>` (shared `stm32::I2cTarget`) | Renode `i2c_renode`: I2C4 writes and reads I2C1 as an EEPROM ([apps/i2c](../apps/i2c/main.cpp); the I2C model links the two instances, `ConnectTarget`) |
| ESP32-S3 | `esp32s3::I2cTarget<i2c1_hw, {.address}, Handler>` | on the board, I2C0 to I2C1 over two jumpers ([apps/esp32s3/i2c_target.cpp](../apps/esp32s3/i2c_target.cpp)); QEMU has no I2C for the S3 |
| STM32F1/F4 | not yet (first-generation I2C, Renode's own model has no target mode) | |

## CAN: one interface for every chip

[can.hpp](../include/rtos/devices/can.hpp) holds the classic CAN types the chip drivers share (`devices::CanFrame`, `devices::CanStatus` with the last error in the FDCAN's numbering, `devices::CanLastError`) and the concept `devices::CanController`: `init()`, `send(frame)`, `receive(frame)`, `rx_overflowed()`, `status()`, `recover()`. Every driver satisfies it (checked in the drivers_check of each chip and in the ESP32-S3 self-test).

| Chip | Driver | Tested |
|---|---|---|
| STM32H5/G4 | `stm32h5::Fdcan`, `stm32g4::Fdcan` (shared `stm32::Fdcan`) | bit timing on the host; compiled in drivers_check |
| STM32H7 | `stm32h7::Fdcan` | bit timing on the host; compiled in drivers_check |
| STM32F1/F4 | `stm32f1::BxCan`, `stm32f4::BxCan` (shared `stm32::BxCan`) | bit timing on the host; compiled in drivers_check |
| ESP32-S3 | `esp32s3::Twai<{.apb_hz, .bitrate, .tx, .rx}>` (SJA1000 in PeliCAN mode) | self test mode over one pad (no transceiver), QEMU and the board |

## Tests

- **Host** ([devices_test.cpp](../tests/devices_test.cpp), 15 cases): every driver against a
  simulated bus: INA226 calibration at compile time and scaling, CH224Q, VL53L0X, TOFSense, TCS34725,
  the HX711 bit decoding, TMC2209 datagrams with CRC and sensorless homing (StallGuard and DIAG),
  Feetech packets, WS2812 bit slots. [drivers_check.cpp](../apps/drivers_check.cpp) instantiates every
  driver with the real buses.
- **Renode**: `hx711_renode` (the HX711 model behind the SPI with bus time, interrupts at every point
  of a transfer), `i2c_renode` and `exti_renode` (the INA226 model, its ALERT pin)
  ([Testing](testing.md)).
