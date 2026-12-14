// SPDX-License-Identifier: MIT
//
// External RAM for static objects, the same on every port that has some:
//
//   RTOS_EXT_RAM std::array<std::byte, 512 * 1024> frame;   // namespace scope or static member
//
// The object lands in the section .ext_ram.bss, which the chip's linker script places in the
// external RAM's address window (ESP32-S3: the PSRAM, port/esp32s3/esp32s3.ld) without loading
// anything there. The memory exists only after the port's driver has brought the RAM up
// (ESP32-S3: Psram<...>::init()), which then zeroes the section. Hence the rules:
//   - zero-initialised only: no initialiser other than {} / value-initialisation (a value would
//     not be loaded); constinit enforces that there is no constructor run before main
//   - not touched before the RAM's init() (constinit: global constructors cannot)
//   - DMA from or to it: the port's cache rules (ESP32-S3: write back before, invalidate after)
// A port without external RAM discards the section in its linker script (the STM32 ports): objects
// with RTOS_EXT_RAM then fail to link ("defined in discarded section") instead of silently landing
// in internal RAM.
#pragma once

#define RTOS_EXT_RAM [[gnu::section(".ext_ram.bss")]] constinit
