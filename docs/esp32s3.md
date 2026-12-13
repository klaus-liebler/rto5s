# ESP32-S3 port

Status: stages 0-2 done (upstream GCC 16.2 toolchain, ROM direct boot, CPU port: boot test 7/7 and
the kernel self-test 12/12 in QEMU, `ctest --preset esp32s3`). This page is the plan; each stage ends
with tests that run in the emulator (QEMU) and, where the emulator cannot help (radio), on a board.

## Goals and constraints

- The same rules as for every rto5s target: one compiler (upstream GCC 16, here for
  `xtensa-esp32s3-elf`), C++26 with contracts, no heap at run time, no exceptions, no RTTI,
  compile-time peripheral configuration, hardware access only through ports that satisfy concepts.
- No ESP-IDF at run time and no ESP-IDF build system. The ROM of the chip is used where it must be
  (it loads the image), the Wi-Fi/Bluetooth binary libraries of Espressif are used only as an
  intermediate step and replaced piece by piece by C++26 (see below).
- Hardware facts come from the ESP32-S3 Technical Reference Manual and the register descriptions
  Espressif generates (ESP-IDF `components/soc/esp32s3/register`, Espressif's SVD), never from memory.
  Chip code, the QEMU model and the docs must agree.

## Toolchain (stage 0)

Upstream GCC knows Xtensa, but each Xtensa core is configured: the core overlay of the ESP32-S3
(`github.com/espressif/xtensa-overlays`, `xtensa_esp32s3`) replaces `xtensa-config.h`,
`bfd/xtensa-modules.c` and newlib's `core-isa.h`. Nothing else from Espressif's toolchain fork.

| Part | Version | Source |
|---|---|---|
| binutils | 2.47 | ftp.gnu.org, sha512 from sourceware |
| GCC | 16.2.0 | ftp.gnu.org, GPG signature checked |
| newlib | 4.6.0.20260123 | sourceware, nano configuration as the only libc |
| core overlay | xtensa-overlays `ef3bd5ed` | Espressif, pinned by sha512 |

`tools/xtensa/build-toolchain.sh` builds it in MSYS2 (UCRT64) into `C:\opt\gcc16-xtensa-esp32s3`.

Emulator: Espressif's QEMU fork 9.2.2 (`esp_develop_9.2.2_20250817`, machine `esp32s3`, the chip's
real ROM) in `C:\opt\qemu-esp32`. Its esp32s3 machine models the CPU, interrupt matrix, IO MUX/GPIO,
UART, SYSTIMER, timer groups, RTC_CNTL, eFuse, SPI flash with cache/MMU, GDMA, RMT, TWAI, RNG,
SHA/AES/RSA/HMAC/DS/XTS-AES - not the radio, I2C or LEDC (missing models are added to the fork like
the STM32 models in `emulation/qemu`).

## Stage 1: boot without a second-stage bootloader

The ROM reads an image at flash offset 0, copies its segments into RAM and jumps to the entry point
(`tools/esp_image.py` writes the image; the format is the ROM's, with checksum and SHA-256). The
first images are RAM-only: IRAM from 0x40378000 (SRAM0 stays for the instruction cache), data
behind the code in the same SRAM1 (I-bus and D-bus see it 0x6F0000 apart), everything below the
ROM's stacks and data at 0x3FCE9700.

Start-up (`port/esp32s3`): watchdogs (RTC WDT, super WDT, TIMG0/1 MWDT that the ROM armed) off,
own vector table (VECBASE, `port/xtensa_lx7/src/vectors.S` with the window overflow/underflow
handlers), FPU on, `.bss` zeroed, constructors; the console is UART0 as the ROM configured it. The
CPU keeps the clock the ROM boots with until the clock tree driver exists (stage 3).
Test: `esp32s3_boot_test` in QEMU (`ctest --preset esp32s3`).

Later in this stage: code in flash (XIP). The firmware maps flash pages into the instruction and
data buses itself (MMU tables in EXTMEM), the ROM only loads the small RAM part with the start-up.

## Stage 2: CPU port Xtensa LX7

`port/xtensa_lx7` satisfies `rtos::CpuPort`:

- Kernel lock = interrupt level 2 (`rsil`), the analogue of BASEPRI: levels 1 and 2 are
  kernel-aware, level 3 is zero-latency (never masked by the kernel, lock-free services only, C++
  allowed: level 3 is the core's EXCM_LEVEL, so it never interrupts exception or window-handler
  code). Levels 4, 5 and NMI are for assembly handlers only.
- Windowed ABI: an interrupt saves the frame on the interrupted stack, spills the live register
  windows of the thread to its own stack (window overflow handlers, triggered by `rotw` + a
  register access, no stack of its own; a1 must still be the interrupted stack pointer then,
  because the caller's a0..a3 go 16 bytes below it - regression test: self-test "register
  windows survive interrupts at levels 1-3"), switches to the interrupt stack and calls the C++
  dispatcher. A context switch is then only the exchange of the saved stack
  pointer, like PendSV on Cortex-M. The deferred switch is a level-1 software interrupt.
- Saved state: a0..a15, PC, PS, SAR, LBEG/LEND/LCOUNT (GCC uses zero-overhead loops), SCOMPARE1,
  ACCLO/ACCHI (MAC16), the FPU (f0..f15, FCR, FSR). The PIE/SIMD unit stays disabled (CPENABLE);
  use traps.
- Tick: CCOMPARE0 (internal timer interrupt 6, level 1), counting CPU cycles.
- Stack overflow: no stack limit register; the kernel's check of the saved SP at each switch, plus a
  watchpoint (DBREAK) on the lowest word of the running thread's stack (hardware-enforced, QEMU too).
- The second core (APP CPU) stays parked for now (Klaus, 2026-12-13), but every design keeps it in
  mind: per-core state (ISR stack, nesting counter, interrupt matrix of core 1, CCOMPARE) is not
  assumed to be global, and nothing relies on "only one CPU touches this" where a second core
  could later share it (the kernel itself stays single-core: AMP image or dedicated function on
  core 1).

The self-test in `apps/selftest` becomes CPU-independent (spare interrupts, fault registers, cycle
counter through the target) and runs on the ESP32-S3 in QEMU.

## Stage 3: drivers

In this order, each with a compile-time config, host tests of the `constexpr` calculations and a QEMU
test where QEMU models it: clock tree (PLL, CPU 80/160/240 MHz, APB 80 MHz), interrupt matrix, GPIO
matrix and IO MUX (pins by signal name from Espressif's pin table, like ST's pin database),
UART, SYSTIMER, timer groups, SPI flash (XIP, FlashFs/settings), I2C, SPI master (GDMA), LEDC, RMT,
USB-Serial-JTAG, USB OTG (Synopsys DWC2: the IP of the STM32 OTG_FS, so `port/stm32`'s USB device
driver is the starting point), RNG, SHA/AES (wolfCrypt hardware hooks), the second core.

## Stage 4: Wi-Fi (and later BLE) with the binary libraries behind an rto5s shim

Espressif's radio stack consists of `libpp` (lower MAC, hardware queues), `libnet80211` (upper MAC,
802.11 state machines), `libphy` (RF calibration), `libcoexist`, `libcore`, the BLE controller
`libbtdm_app`, plus code in the chip's ROM. All are Apache-2.0 (ESP-IDF submodules
`esp32-wifi-lib`, `esp-phy-lib`, `esp-coex-lib`, `esp32c3-bt-lib`); translated code keeps that license
and its notice.

Inventory (ESP-IDF v6.0, esp32s3): the Wi-Fi/PHY/coex libraries define ~2 300 functions and need from
outside only 130 symbols, 99 of them in the ROM, the rest libc (`memcpy`, `sprintf`, ...), log hooks
and a few tables (`regdomain_table`, mesh hooks). The operating system is reached through function
tables that the IDF fills in: `wifi_osi_funcs_t` alone has 122 entries (interrupts, semaphores,
mutexes, queues, event groups, tasks, timers, `malloc`/`free` and friends, NVS, PHY and clock
control, coexistence, logging), plus `g_osi_funcs_p`, the coexistence and PHY tables.

The plan:

1. **Shim**: rto5s implements these tables in C++ (semaphores, queues, timers, the Wi-Fi task, ISR
   registration, NVS, the RF calibration data) on the kernel, with static memory pools for the few
   allocations the libraries make (bounded and measured). The Wi-Fi interface becomes a `NetDriver`;
   WPA2/WPA3 uses the supplicant on wolfCrypt. First Wi-Fi on a board.
2. **Reverse engineering, piece by piece**: Ghidra (Xtensa processor module) on the libraries and
   the ROM (Espressif publishes the ROM ELF with symbols, `esp-rom-elfs`). Each function or group is
   translated into C++26; where the context is unclear (start-up, PHY calibration sequences,
   hardware register choreography) it is kept as assembly first and only its calls to the IDF are
   redirected. Order: `libcore` (tiny) → `libcoexist` → PHY init/calibration → `libpp` → `libnet80211`
   → the ROM parts they use.
3. **Differential tests**: a translated function and the original run on the same inputs in QEMU
   (both linked into a test image, the register writes of the hardware recorded by a QEMU trace
   device); host tests for what is pure logic (frame parsing, state machines, rate control).
4. BLE controller (`libbtdm_app`, VHCI) after Wi-Fi, with the same method.

Radio note: a firmware with modified PHY/RF code is no longer the configuration Espressif's module
certification (CE/FCC) covers; for products the original calibration stays bit-identical until a
measurement says otherwise.

## Hardware decisions

- Reference hardware (Klaus, 2026-12-13): 16 MB flash, 2 MB PSRAM (a quad-SPI PSRAM, as in the
  N16R2 modules; octal is not needed). Flash images are built for 16 MB.
- Second core: parked for now, kept in mind in every design (see stage 2).
