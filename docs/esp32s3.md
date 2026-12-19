# ESP32-S3 port

Status: stages 0-2 done (upstream GCC 16.2 toolchain, ROM direct boot, CPU port), stage 3 started
with the clock tree (240 MHz from the BBPLL), GPIO and UART: boot test 7/7 and self-test 18/18 in
QEMU, `ctest --preset esp32s3`. This page is the plan; each stage ends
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

Emulator: Espressif's QEMU fork 9.2.2 (`esp-develop-9.2.2-20250817`, machine `esp32s3`, the chip's
real ROM), built from source with the project's patches: `emulation/qemu-esp32/build-qemu-esp32.sh`
(MSYS2 UCRT64, the release archive pinned by SHA-256, `patches/*.patch` applied) installs to
`C:\opt\qemu-esp32-rto5s`. The machine models the CPU, interrupt matrix, UART, SYSTIMER, timer
groups, RTC_CNTL, eFuse, SPI flash with cache/MMU, GDMA, RMT, TWAI, RNG, SHA/AES/RSA/HMAC/DS/XTS-AES -
not the radio, I2C or LEDC, and GPIO only as the strapping register. Gaps are closed in the fork's
models like the STM32 models in `emulation/qemu`:

| Patch | What |
|---|---|
| 0001, 0002 | Windows build: pip's wheel path, the install tree copied instead of symlinked |
| 0003 | `meson.build`: slirp stays off with `--without-default-features` |
| 0004 | Clock tree: `SYSTEM_CPU_PER_CONF`/`SYSCLK_CONF` writable, CPU_CLK drives CCOUNT (the core config's fixed 40 MHz before); a clock change keeps CCOUNT continuous; the analog configuration bus (regi2c master at 0x6000E000) and the BBPLL calibration flag |
| 0005 | GPIO matrix and IO_MUX instead of the strap-only stub: OUT/ENABLE/IN/STATUS, pad interrupts (source 16), plain-GPIO output selection, IO_MUX function/pulls/input enable; pads drivable from outside (`pad-in`) |
| 0006 | UART: `CONF0.LOOPBACK`, FIFO resets, `INT_CLR` clears the raw flags |
| 0007 | UART signals through the GPIO matrix: a byte sent on a pad reaches every UART whose RX the matrix takes from that pad (at once, without bit timing) |

## Stage 1: boot without a second-stage bootloader

The ROM reads an image at flash offset 0, copies its segments into RAM and jumps to the entry point
(`tools/esp_image.py` writes the image; the format is the ROM's, with checksum and SHA-256). The
first images are RAM-only: IRAM from 0x40378000 (SRAM0 stays for the instruction cache), data
behind the code in the same SRAM1 (I-bus and D-bus see it 0x6F0000 apart), everything below the
ROM's stacks and data at 0x3FCE9700.

Start-up (`port/esp32s3`): watchdogs (RTC WDT, super WDT, TIMG0/1 MWDT that the ROM armed) off,
own vector table (VECBASE, `port/xtensa_lx7/src/vectors.S` with the window overflow/underflow
handlers), FPU on, `.bss` zeroed, constructors; the console is UART0 as the ROM configured it. The
CPU keeps the clock the ROM boots with until the firmware applies its clock tree (stage 3).
Test: `esp32s3_boot_test` in QEMU (`ctest --preset esp32s3`).

Code in flash (XIP, `port/esp32s3/esp32s3.ld`, `xip.hpp`): the ROM loads only the small RAM part
(vectors, start-up, the CPU port's interrupt entries, `.iram1*`, `.data`); code (`.flash.text`,
instruction bus 0x42000000) and constant data (`.flash.rodata`, data bus 0x3C000000) stay in flash
behind the boot image, from the next 64 KB page (the image stays as small as its content). One MMU entry maps a page of both buses, so the linker lays them out
in one linear page range (code from page 0, constants from the next free page); the start-up maps
those pages before anything else runs: first what ESP-IDF's bootloader and call_start_cpu0 do
for a ROM that booted a "RAM app" (`ROM_Boot_Cache_Init`, then the cache geometry with
`rom_config_instruction_cache_mode`/`rom_config_data_cache_mode`: 16 KB instruction cache, 32 KB
data cache, 8 ways, 32-byte lines - without it the chip reads the data bus correctly but every
fetch from the instruction bus faults; QEMU does not model this), then the mapping (caches off,
MMU cleared and filled, core 0's buses on, caches invalidated and on; the cache functions are the
ROM's).
`tools/esp_image.py` writes the boot image and the flash part into one flash file. Self-test: a
function and its constant table run from 0x42.../0x3C... . Not yet: code that must run while the
cache is off (flash writes), the APP CPU's buses, and the SPI0 set-up of ESP-IDF's
bootloader_init_spi_flash (the cache reads flash in the DIO mode the ROM configured).
On a board (ESP32-S3 rev 0.2, 8 MB flash, 2 MB PSRAM, ROM direct boot, `esptool write-flash 0x0`
of the `.flash.bin`): self-test 18/18, three runs in a row.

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
- The second core (APP CPU): AMP first, SMP kept possible (Klaus, 2026-12-14). Each core runs a
  kernel instance of its own; the port's state is per core (interrupt stack top in MISC0, the
  place of the first frame in MISC1, nesting counter and tick period indexed by PRID bit 13), so
  one interrupt and switch path serves both cores. SMP later needs a cross-core kernel lock
  (`rtos::SpinLock`) and a scheduler that knows two CPUs; nothing in the port stands in its way.

The self-test in `apps/selftest` becomes CPU-independent (spare interrupts, fault registers, cycle
counter through the target) and runs on the ESP32-S3 in QEMU.

## Stage 3: drivers

Done:

- **Clock tree** (`clock.hpp`, `clock_init.hpp`): `ClockTree{source, pll_mhz, cpu_mhz}` is a template
  argument; the SYSTEM register fields, the BBPLL's analog settings and the LDO slaves are computed
  and checked at compile time (`tests/port_config_esp32s3_test.cpp`), the core voltage comes from the
  chip's calibration fuses (eFuse block 1, ESP-IDF's PVT scheme 1, same arithmetic). The run-time
  sequence is ESP-IDF's (rtc_clk_init / rtc_clk_cpu_freq_set_config): CPU to XTAL, core voltage,
  analog bus, BBPLL power/frequency/configuration/calibration, 240 MHz voltage, LDO slaves, switch.
  The analog registers go through the ROM's `rom_i2c_writeReg(_Mask)`. Self-tests: CCOUNT against
  SYSTIMER (16 MHz from the crystal, independent of the CPU clock) at 240 MHz, and an XTAL/PLL round
  trip that must keep CCOUNT continuous. The kernel tick stays on CCOMPARE0 (CPU port); SYSTIMER
  becomes the tick when the second core or clock scaling needs a CPU-independent time base.
- **GPIO** (`gpio.hpp`): pads as plain GPIOs through the matrix, `configure<std::array{...}>()` with
  pull, drive strength, open drain, initial level and pad interrupt; the list is checked at compile
  time (pads that exist, GPIO26..32 refused: flash and PSRAM of the reference module, no pin twice).
  Self-test: output read back, pulls, one interrupt for a rising edge and none for the falling one.
- **UART** (`uart.hpp`): `BufferedUart<uart1_hw, UartConfig{...}>`, clocked from the crystal
  (independent of the CPU clock), dividers as ESP-IDF computes them and checked at compile time
  (error <= 2 %), RX by threshold and idle timeout, TX refilled from the FIFO-empty interrupt.
  Self-test: 200 bytes through UART1 in loopback.
- **Peripheral signals by name** (`signals.hpp`, generated by `tools/gen_esp32s3_signals.py` from
  ESP-IDF's `gpio_sig_map.h`; the direction where the name does not give it from the `*_periph.c`
  descriptions, LCD/CAM and radio diagnostics left out): `gpio::peripheral_output/input/inout`
  route a signal to or from any usable pad; an input signal has exactly one source (compile-time
  check). Self-test: UART1 and UART2 crossed over GPIO6/7 without wires (a pad's input sees what it
  drives).
- **I2C master** (`i2c.hpp`): `I2cMaster<i2c0_hw, I2cConfig{...}>`, polled, clocked from the
  crystal; the bus timing is ESP-IDF's (`i2c_ll_master_cal_bus_clk`), computed and checked at compile
  time (SDA sample point inside SCL high). A transfer is one command list (RSTART, WRITE, READ,
  STOP; up to 31 bytes out and 32 in); errors reset the controller. The interface is the STM32
  drivers' (`devices::I2cController`: write_read/write/read with a timeout, read_register,
  write_register, probe, busy, recover; results Ok/Nack/BusError/ArbitrationLost/Timeout), checked by
  static_assert for both families.
  On the board with a BME280; no QEMU test yet (Espressif's QEMU models I2C only for the ESP32).
  Lesson from the board: the transfer deadline is checked against the hardware once more after it
  has passed, because the Wi-Fi start-up holds the CPU for more than the transfer timeout (10 ms by default)
  (`i2c_detail::poll`, host test `Esp32s3I2c.DeadlineAfterAPreemptionChecksTheHardwareAgain`).
- **I2C target** (`i2c.hpp`, `I2cTarget<i2c1_hw, {.address}, Handler>`, interface in
  [devices.md](devices.md#i2c-target-the-chip-as-an-i2c-eeprom)): slave mode with SCL stretching
  (`SCL_STRETCH_CONF`: after a read's address, TX FIFO empty, RX FIFO full), the TX side started by
  the hardware (`SLV_TX_AUTO_START_EN`), one byte at a time in the TX FIFO: the controller takes the
  next byte out of the FIFO as soon as one has gone out, so bytes read ahead could not be counted
  back at the STOP (measured: TXFIFO_CNT one short, the current address one ahead). Sequence from
  ESP-IDF's `i2c_slave.c`. Board test `esp32s3_i2c_target` (RAM image): I2C0 writes and reads I2C1
  as an EEPROM; two jumpers, GPIO6 to GPIO4 and GPIO7 to GPIO5 (one pad has one output signal), the
  pads' internal pull-ups suffice at 100 kHz. Passes on the board, including the regression step
  6 (reads of 1..20 bytes, then a current-address read); QEMU has no I2C target model.

Next, in this order, each with a compile-time config, host tests of the `constexpr` calculations and
a QEMU test where QEMU models it: SYSTIMER, timer groups, SPI flash (XIP, FlashFs/settings), I2C in QEMU, SPI master (GDMA), LEDC, RMT,
USB-Serial-JTAG, USB OTG (Synopsys DWC2: the IP of the STM32 OTG_FS, the driver in `port/dwc2`), RNG, SHA/AES (wolfCrypt hardware hooks).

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

Step 2 is refined in `docs/esp32s3-wifi-open.md` (2026-12-14): specification first, new code
MIT and written from the specification instead of translated functions; inventory, prior work
(esp32-open-mac), legal frame and phases there.

### State of the shim (step 1)

`esp_wifi_init_internal` returns `ESP_OK` on rto5s in QEMU (test `esp32s3_wifi_init_qemu`, firmware
`apps/esp32s3/wifi_init.cpp`): the unmodified libraries create their task, queues, semaphores and
timers on the kernel and take 35 KB in 34 blocks from their heap; the image has ~200 KB of code in
flash (the libraries' "IRAM" sections run from flash, as with ESP-IDF's default scheme).

- `port/esp32s3/wifi/osi_funcs.hpp` is generated from ESP-IDF's `wifi_os_adapter.h` with only
  `CONFIG_IDF_TARGET_ESP32S3` set (`tools/gen_esp32s3_wifi_osi.py`): on the ESP32-S3 the table has
  118 entries (version 8). `src/regulatory.cpp` (the country table) is generated from
  `esp_wifi_regulatory.c` (`tools/gen_esp32s3_wifi_regulatory.py`).
- `adapter.hpp` implements the table, bound with `RTOS_ESP32S3_WIFI_BIND(kernel, Config)`:
  semaphores, `RecursiveMutex`, `EventGroup` (`include/rtos/sync`, for foreign code: FreeRTOS
  semantics, no priority inheritance), placement-new'ed into one static heap (`rtos::foreign::Heap`,
  size from the application, failures counted). Queues: the libraries create exactly one, always
  200 items of 8 bytes (`pp_create_task`), sent to by `pp_post` in the ROM and read by `ppTask`; no
  linked code and no ROM function they use reaches `_queue_create`, `_queue_delete` or
  `_queue_send_to_front` (data flow from `g_osi_funcs_p` through the disassembly of the linked
  libraries and of the ROM ELF, confirmed by a trace in QEMU). So it is a `MessageQueue` of 8-byte
  items with static storage, its creation checks the arguments, and the unused entries trap. Tasks are kernel threads
  with FreeRTOS priority 24 at `Config::base_priority` and one rto5s level per step below; ETSTimer
  callbacks run in one timer thread; the Wi-Fi interrupt is CPU interrupt 0 (level 1, kernel-aware)
  through the interrupt matrix; NVS answers "not found" (`nvs_enable = 0`); MAC from eFuse BLOCK1.
- `stubs.cpp`: what the libraries take from other ESP-IDF components or from libraries rto5s does
  not link (ESP-NOW, mesh, Bluetooth). Their direct `free()` calls are wrapped (`--wrap=free`): a
  block of the adapter's heap goes back there.
- The ROM's function addresses (`esp32s3.rom.ld`) are appended to the chip's linker script for Wi-Fi
  firmware (one script per link: GNU ld 2.47 on Windows rejects a second one, see the comment in
  `port/esp32s3/CMakeLists.txt`). The libraries come from `RTOS_ESP_IDF` (preset `esp32s3`).
- QEMU: `emulation/run.py` gives the emulated chip an eFuse file with a locally administered MAC
  (02:00:00:00:53:01); a blank QEMU eFuse array has none.

- PHY: `phy_enable`/`phy_disable` follow `esp_phy_enable`/`esp_phy_disable` for the Wi-Fi modem
  alone: the modem clocks of ESP-IDF's start-up (`esp_perip_clk_init` sets bit 11, which the PHY
  requires), the power domain, a full RF calibration at the first enable (no NVS: nothing stored),
  the PHY's digital registers saved and restored around disable/enable, PLL tracking once a second.
  The 128 init bytes are generated from `esp_phy/esp32s3/phy_init_data.c` as a function of the
  maximum TX power (`Config::max_tx_power_dbm`, `tools/gen_esp32s3_phy_init_data.py`).
- `esp32s3_wifi_scan` (the same firmware with `esp_wifi_start` and a blocking scan) is for the
  board: QEMU has no radio, the calibration does not finish there.

- Supplicant: the libraries call the WPA supplicant through a callback table that
  `esp_supplicant_init` registers (`esp_wifi_register_wpa_cb_internal`); without it the scan
  faults on a NULL `g_ic->wpa_cb` (`scan_get_type`). rto5s compiles ESP-IDF's supplicant
  (`components/wpa_supplicant`, BSD) unchanged as C17 for a station with WPA/WPA2-Personal and PMF
  and hostap's internal crypto (`wifi/supplicant/compat/sdkconfig.h`: no SoftAP, WPS, Enterprise,
  SAE, roaming). Its OS is the shared Wi-Fi OS table (`g_wifi_osi_funcs`, ESP-IDF's name), the
  `FreeRTOS` names in `wifi/supplicant/compat/freertos` (types only, plus `vTaskDelay`) and
  `supplicant_os.cpp` (time, random, sleep). `malloc`/`calloc`/`realloc`/`free` of the libraries
  and the supplicant are wrapped at link time to the adapter's heap.
- On the board (8 MB flash, 2026-12-13): `esp32s3_wifi_scan` passes 8/8, 12 access points on
  channels 1-11, heap high water 38 KB of 96 KB.

- `esp32s3_wifi_connect` (built only when the build tree has `RTOS_WIFI_SSID`/`RTOS_WIFI_PASSWORD`
  as cache variables: the bench network never goes into the repository; CMake writes them into
  the build tree's `wifi_bench/wifi_bench.h`, so spaces and quotes survive) joins that access point
  with WPA2-Personal. On the board: 12/12, connected (authmode 3, WPA2-PSK) 727 ms after
  `esp_wifi_connect`, still connected 5 s later.

- `NetDriver`: `wifi::Station` (`station.hpp`, host tests `Esp32s3WifiStation.*`). The libraries'
  RX callback (Wi-Fi task) only queues their buffer in a lock-free ring; the network thread copies
  it into a packet buffer and returns it. The ring (16) holds fewer frames than the libraries have
  RX buffers (32): with a ring of 32 a stalled network thread kept all of them, no beacon came
  through and the link died (beacon timeout, reason 200). Board self-test "link survives a stalled
  network thread (45 s)" fails with 32 and passes with 16.
- Reconnect: a board reset while associated leaves the access point (PMF) with the old
  association: it refuses the new one for a comeback time, then deauthenticates the retry
  (reason 9 = not authenticated) and the libraries report reason 203. The application connects
  again, as ESP-IDF's examples do; on smopla the second attempt holds.
- On the board (2026-12-13): `esp32s3_wifi_connect` 18/18: connected, DHCP lease
  192.168.2.97 from the router, 10/10 pings from the PC (40-120 ms: modem power save, DTIM 1).

- `esp32s3_wifi_web` (`apps/esp32s3/wifi_web.cpp`): the web device. Station with reconnects
  (backoff 1-30 s), DHCP, mDNS `esp32s3.local`, HTTPS (TLS 1.3, ECDSA P-256 certificate of the
  project CA in `build/<tree>/certs-esp32s3`) with a status page and `/api/status`. Built in
  every tree; without `RTOS_WIFI_SSID` it reports that and stops. On the board (2026-12-13):
  20/20 sequential requests, a TLS handshake takes about 0.5 s (no ECC assembly for Xtensa in
  wolfSSL), 5 of 6 parallel clients served (4 sessions, the sixth gets RST by design),
  Wi-Fi heap peak 66 KB of 96 KB, TLS pool peak 24 KB of 88 KB.
- `esp32s3_weather` (the same source with `RTOS_WEATHER=1`): a weather station. A Bosch BME280
  (`include/rtos/devices/bme280.hpp`, Bosch's integer compensation) on I2C0, SCL GPIO4, SDA GPIO5,
  100 kHz; one forced-mode measurement every 2 s by a service of the network thread, one sample per
  10 min into a 24 h history. The page shows the values and three curves; `/api/weather` the current
  reading, `/api/history?page=k` the history in pages of 16 (the API body holds 384 bytes). On the
  board (2026-12-13): sensor at 0x76 after every reset (10/10), about 19-21 degC, 41-47 %RH,
  1009.8 hPa, no I2C errors over the run.

- USB-Serial-JTAG stays usable while the radio runs: the PHY's initialization switches the USB PHY
  off unless `phy_bbpll_en_usb(true)` comes first (ESP-IDF's default on the ESP32-S3,
  `CONFIG_ESP_PHY_ENABLE_USB`); the adapter calls it, `WifiConfig::keep_usb_phy = false` turns the
  USB PHY off for the best radio performance.

- Crypto on the LX7 (`esp32s3_crypto_bench`, wolfCrypt in software, board at 240 MHz, CCOUNT):
  P-256 make key 8.5 ms, ECDSA sign 13.5 ms, verify 24.8 ms, ECDH 21.6 ms; X25519 make key and
  shared secret 225 ms each (wolfSSL forces its small Curve25519 code on Xtensa: settings.h warns
  that compilers there produced non-constant-time code from the fast one); SHA-256 285 us/KB,
  AES-128-GCM 583 us/KB, ChaCha20-Poly1305 259 us/KB. The ESP32-S3 has no ECC accelerator (only
  AES, SHA, MPI/RSA, HMAC, DS: `soc_caps.h`). The web device therefore accepts only P-256
  (`TlsKeyExchange::P256Only`): a browser's X25519 key share gets a HelloRetryRequest, the TLS
  handshake dropped from about 0.5 s to 0.1 s (curl from the PC, including the extra round trip).
- RSA accelerator (`mpi.hpp`): modular multiplication with the modulus as a template argument,
  its Montgomery constants (M', R^2 mod M) computed at compile time (host test); self-test in
  QEMU and on the board. One 256-bit multiplication costs 1130 cycles: about 600 for the
  operation, the rest for the 32 register accesses. X25519 on it (RFC 7748 ladder, results equal
  to wolfSSL's) took 19 ms per operation, and a well-scheduled software multiplication (product
  scanning, MULL/MULUH, 1260 cycles) 17 ms: still not below P-256 (keygen 8.5 ms + ECDH 21.6
  ms), so TLS stays P-256-only and the X25519 code was not kept. The unit is for RSA (modexp up
  to 4096 bits), should OPC UA come to the ESP32-S3.
- SHA accelerator (`sha.hpp`, `Sha1`/`Sha224`/`Sha256`/`Sha384`/`Sha512` = `ShaStream<Mode>`):
  one block per operation without DMA, padding in software (constexpr, host-tested against FIPS
  vectors with a software unit). The unit holds one state; a stream that takes it from another one
  has that one save its state (SHA_H) and the other writes it back before its next block (host test
  `Esp32s3Sha.StreamsSharingTheUnitSaveAndResumeTheirState`). Board: SHA-256 71 us/KB (17 cycles
  per byte), wolfCrypt in software 285 us/KB.
- AES accelerator (`aes.hpp`, `Aes<16>`/`Aes<32>`: the S3 has no AES-192; `AesCtr`): one block per
  operation without DMA; the key goes into the unit only when it holds another object's key or the
  other direction. Board: AES-128-CTR 187 us/KB (about 700 cycles per block, mostly the register
  accesses and the wait); wolfCrypt's AES-128-GCM in software 583 us/KB. Bulk data would need the
  DMA block mode (GDMA). Both units: self-test in QEMU and on the board (FIPS 180-2, FIPS-197,
  SP 800-38A vectors). In wolfSSL (`wolfcrypt_accel.hpp`, library `rtos_esp32s3_wolfcrypt`):
  `wolfcrypt::enable_accelerators()` registers a crypto-callback device (`WOLF_CRYPTO_CB` +
  `WOLF_CRYPTO_CB_FIND`: every wolfCrypt object uses it). SHA-1/256/512 updates run whole blocks
  on the SHA unit, with the state in wolfCrypt's own object (the unit's state bytes are H in big
  endian; a `ShaStream` holding the unit is saved first); the final padding stays in software.
  AES-128/256-GCM: the counter mode on the AES unit, GHASH in wolfCrypt's software (its
  `GHASH`), the tag checked before decrypting; AES-192 and everything else fall back to
  software. `usb_net` and `wifi_web` enable it. `crypto_bench` compares software and unit
  results (SHA in odd pieces, GCM with 12- and 16-byte IVs, a wrong tag) and times both; QEMU
  (instruction counts, not cycles): SHA-256 1 KB 257 -> 41 us, AES-128-GCM 1 KB 520 -> 323 us.
  Board (240 MHz): SHA-256 1 KB 286 -> 61 us, AES-128-GCM 1 KB 584 -> 424 us (GHASH in software
  is most of the rest), all comparisons equal; HTTPS and SSH of `usb_net` work with it.
- RNG (`rng.hpp`, `Rng<clocks>`): WDEV_RND_REG with its entropy source switched on (RC_FAST
  clock; the radio adds RF noise while it runs), words at least 16 APB cycles apart as
  `esp_random()`; the SAR ADC noise ESP-IDF adds as insurance is left out (needs the ADC). The web
  device seeds wolfSSL from it. Self-test (no repeats, bit balance) in QEMU and on the board.
- Timer groups (`timer_group.hpp`): `GpTimer<TimgId, index, {source_hz, tick_hz, xtal}>`, the
  four 54-bit timers with a compile-time prescaler (2..65536), count (`now()` latches it with
  UPDATE), reload, alarm with or without auto-reload, interrupt sources 50..55;
  `Watchdog<TimgId, {apb_hz, timeout_ms, action}>`, the MWDT's stage 0 (system reset, CPU reset or
  interrupt) with ESP-IDF's prescaler, write-protected as in `wdt_hal`. Self-test in QEMU and on
  the board (rate against SYSTIMER, alarm, auto-reload, watchdog fed and starved). The QEMU model
  needed three fixes (patch 0008): its counters dropped up to one tick per read (a polled SYSTIMER
  ran 8 % slow), DIVIDER 0 divided by zero instead of 65536, and the S3 watchdog's configuration
  only took effect with the C3's CONF_UPDATE_EN bit.
- TWAI (`twai.hpp`, `Twai<{apb_hz, bitrate, tx, rx}>`): classic CAN with the STM32 drivers'
  interface (`devices::CanController`): compile-time bit timing (even prescaler 2..16384), accept
  all, one transmit buffer, 64-byte receive FIFO, RX interrupt (source 37), bus-off recovery.
  A frame that overran the FIFO still reaches its head, marked with SR.MS: `receive()` skips it
  (seen on the board). Self-test: self test mode with TX and RX on GPIO6, a standard and an
  extended frame back by interrupt, the overflow; QEMU (patch 0009: the SJA1000 model ignored the
  self reception request) and the board.
- SPI flash for data (`spi_flash.hpp`, `spi_flash::Region<offset, bytes>`, library
  `rtos_esp32s3_spi_flash`): `storage::FlashMemory` (4 KB sectors, 4-byte program unit) for
  FlashFs, Nvs and the PLC slots, through the ROM's `esp_rom_spiflash_*`. The one function that
  runs with the caches suspended lies in IRAM and masks all interrupts (the code runs from the
  same flash); data passes a 64-byte bounce buffer (it may be a constant in flash). Interrupts
  wait for one operation: board, a 4 KB erase 36 ms, 300 bytes programmed in 0.7 ms. A region
  over the firmware's own flash part (boot image + XIP pages, from the linker script) is refused.
  Self-test (raw operations, a FlashFs file across a remount) in QEMU and on the board; it runs
  in its own thread, the ROM's functions and FlashFs need more than the runner's 1 KB stack.
- LEDC (`ledc.hpp`): `ledc::Timer<{source_hz, frequency_hz, resolution_bits, clock}, n>` and
  `ledc::Channel<Timer, {channel, pin, idle_high}>`: the fixed-point divider (1/256) computed at
  compile time as ESP-IDF rounds it and checked; duty and phase change at the start of the next
  period; 100 % duty except at 14 bits (the erratum ESP-IDF names). No hardware fade yet.
  Self-test: 1 kHz, 10 bits on GPIO6, sampled through the pad (25 %, 75 %, 20 periods, idle after
  stop), in QEMU (LEDC model in patch 0010) and on the board.
- SPI master on GPSPI2 (`spi.hpp`, `SpiMaster<{apb_hz, max_bus_hz, sck, mosi, miso, mode,
  lsb_first}>`): the calls of the STM32 SPI masters (`transfer`, `write`, `read`); the divider
  (APB / (pre 1..16 * n 2..64), never above max_bus_hz) computed and checked at compile time;
  pins through the GPIO matrix (at most 40 MHz), software chip select; transfers in chunks of
  the 64-byte buffer, polled. Self-test: 100 bytes at 10 MHz over one looped pad (GPIO6) come
  back, an open MISO (GPIO15, pull-up) reads 0xFF; board: 114 us. QEMU model in patch 0011.
  With `dma_channel` a transfer of `dma_min_bytes` to `dma_max_bytes` (buffers in internal RAM) goes
  through GDMA in one piece, without gaps; up to 3 received bytes before and after the whole words, and
  transmit data in flash, use the buffer. With a `Wait` policy as the second template argument the thread
  sleeps until the TRANS_DONE interrupt ([Devices](devices.md#spi-polling-or-dma-with-the-thread-asleep));
  test `esp32s3_spi_dma_qemu`, not on the board yet. Self-test: 1000 bytes at 10 MHz, 841 us on the board
  (800 us of SCK). QEMU: patch 0012.
- RMT (`rmt.hpp`): `Tx<{channel 0..3, pin, source_hz, resolution_hz, idle_high}>` sends up to
  47 level/duration symbols (rmt_symbol_word_t), `Rx<{channel 4..7, pin, ..., idle_ticks,
  filter_cycles}>` records up to 48 until the line is idle; group clock APB / 1, channel divider
  1..256 checked at compile time; one RAM block per channel (no wrap/refill, carrier or DMA yet).
  Self-test: 24 WS2812-style bits at 10 MHz ticks out on GPIO6 and recorded back by channel 4
  (+-1 tick), board and QEMU (patch 0013: the RMT model replaces the unimplemented device).
  1-Wire master on two channels: `onewire_rmt.hpp` ([Devices](devices.md#1-wire-without-a-bridge-chip)),
  test `esp32s3_onewire_qemu` (patch 0038: a 1-Wire bus with DS18B20s on a pad, `run.py --onewire <pad>`).
- PCNT (`pcnt.hpp`): `Pcnt<{unit 0..3, ch0/ch1 {pulse, control, rising, falling, high, low},
  limits, thresholds, events, glitch_ns}>`; limits (high > 0 > low), the glitch filter in APB
  cycles (1..1023) and the pins are checked at compile time, unused inputs are constant low (as
  ESP-IDF's virtual IO). Self-test 31: rising edges on GPIO10 up/down by GPIO11's level, the
  threshold event, pause, clear, the counter back to 0 at the high limit - board and QEMU (patch
  0015: the PCNT model; the GPIO model reports input changes to it).
- Temperature sensor (`temperature.hpp`): `TemperatureSensor<{min_c, max_c}>` picks the most
  accurate of the five DAC ranges at compile time (as ESP-IDF's choose_best_range), `tenths_c()`
  converts as temperature_sensor_ll.h and subtracts the eFuse calibration. Self-test 32: board
  35.0 C at room temperature, QEMU 25.1 C (patch 0016: TSENS_CTRL answers 25 C in the selected
  range).
- ADC1 (`adc.hpp`): `Adc1<{channel 0..9 (GPIO1..10), atten}>`, one conversion at a time on the
  RTC controller (ESP-IDF's oneshot), 12 bits, raw values; the initial code per attenuation by
  ESP-IDF's self-calibration (internal ground, binary search, mean of the middle eight of ten),
  as when the eFuse holds no ADC calibration. Self-test 33: GPIO2 driven high/low reads 4095/0
  on the board (calibration 2272 at 12 dB); QEMU: patch 0017. ADC2: `Adc2<{channel 0..9
  (GPIO11..20), atten}>` the same way, through its arbiter with ESP-IDF's default priorities
  (Wi-Fi first): `read()` gives an empty optional when the conversion was not ours. Self-test:
  GPIO15 driven high/low reads 4095/0, calibration 2266 on the board (QEMU patch 0035). Not yet: the digital controller
  with DMA, voltage curves from eFuse.
- MCPWM (`mcpwm.hpp`): `Mcpwm<{group, timer, pin_a, pin_b, resolution_hz, frequency_hz}>`, one
  timer counting up with its operator: edge-aligned PWM on A and B, duty per comparator, applied
  at the next period; both prescales from 160 MHz found at compile time. Self-test 34: 1 kHz with
  25 %/75 % on GPIO6/7 and a duty change, board and QEMU (patch 0018). Dead time
  (`.dead_time = {rising_ticks, falling_ticks}`): B is A's inverted complement, A's rising edge
  and B's (A's falling) delayed - ESP-IDF's active-high complementary topology for half bridges.
  Self-test: 50 % with 50/80 ticks at 1 kHz, A 450, B 420 permille, both low 130, never both high
  (board: A 463, B 406, both low 130; QEMU patch 0035 models the dead-time block). Not yet: up-down counting,
  sync, fault, capture, carrier.
- I2S (`i2s.hpp`): `I2s<{port, sample_rate_hz, bits, mclk_multiple, bck, ws, dout, din, tx_dma,
  rx_dma}>`, standard (Philips) stereo as master, the receiver on the transmitter's clocks
  (ESP-IDF's full duplex), both directions through GDMA; the fractional MCLK divider computed at
  compile time as ESP-IDF does. Self-test 35: 48 kHz 16-bit, data out and back in on GPIO14,
  128 samples in order in 2.67 ms, board and QEMU (patch 0019). TDM (`.slots = 2..16`, Philips:
  WS half a frame, all slots active, at most 128 bits a frame) and slave (`.slave = true`: BCK and
  WS from the pads). Self-test: I2S1 master sends 4-slot TDM frames on GPIO12-14, I2S0 as slave
  receives them from the same pads, 128 samples in order from slot 0, board and QEMU (patch
  0035). A receive-only slave takes its clocks on its own inputs (I2SnI_BCK/WS, no SIG_LOOPBACK):
  measured, with the shared clocks of an idle slave transmitter it receives nothing. PDM (`I2sPdm<{sample_rate_hz, tx_clk, dout, rx_clk, din, tx_dma, rx_dma}>`, I2S0):
  16-bit stereo PCM through the PCM-to-PDM converter (ESP-IDF's default PDM TX settings: PDM clock
  128 x sample rate, high-pass 35.5 Hz) and back through the PDM-to-PCM filter (down-sampling 16,
  the same PDM clock), each direction with its own clock pin. Self-test: a 1 kHz sine sent on
  GPIO14 and received from it, fitted over 8 periods (QEMU patch 0036 passes the PCM samples
  unchanged; board: amplitude about 3550 for 8000 sent, 91..100 % of the energy in the fitted
  sine; the test accepts amplitudes 2000..32000). Not yet: mono, PCM short frames, raw PDM, continuous
  (ring) streaming.
- Touch sensor (`touch.hpp`): `TouchSensor<{channels, charge_times, limits, speed, timeout}>`,
  one channel at a time by software start (ESP-IDF's oneshot scanning), raw counts, nothing on
  timeout; `gpio::analog(pin)` frees the pad. Self-test 36: T9 (GPIO9) free reads about 24400
  three times on the board, driven low by its output it times out (QEMU: patch 0020). FSM timer
  scanning: `start_scanning()` measures all channels in the background, one every
  `interval_cycles` RTC_SLOW cycles, `scan_done()` after each round, `last(ch)` the latest count.
  Self-test: T8 and T9 in 30 ms, counts near the software start's (board: 4 rounds, T8 23949, T9
  24376, software 24360; QEMU patch 0035 models the interval plus the measurement time). Not yet: benchmarks/thresholds/filters, deep-sleep wake-up,
  waterproof, proximity.
- RTC watchdog (`rtc_wdt.hpp`): `RtcWatchdog<{timeout_ms, action, slow_hz}>`, stage 0 on
  RTC_SLOW (RC_SLOW, nominal 136 kHz, uncalibrated) with interrupt, CPU, system or RTC reset.
  Self-test 37: fed every 2 ms it stays quiet, starved a 20 ms timeout expires after 21.5 ms on
  the board (RC_SLOW about 127 kHz), 18.1 ms in QEMU (150 kHz; patch 0021).
- LCD i80 bus (`lcd_i80.hpp`): `LcdI80<{pclk_hz, wr, dc, data[8], dma, dma_max_bytes}>`, LCD_CAM
  as an 8-bit Intel 8080 bus for parallel TFT controllers: `write(cmd, bytes)` sends the command
  with DC low and the bytes by GDMA with DC high, `command(cmd)` the command alone; WR at
  80 MHz / 1..64. Self-test 38: WR, DC and D0 on GPIO10..12 counted by three PCNT units on the
  same pads: 17 WR strobes, 8 D0 edges, one DC edge, then one more strobe (board and QEMU;
  patch 0022 models LCD_CAM's i80 side and plays each strobe through the GPIO matrix).
- UHCI (`uhci.hpp`): `Uhci<{uart, line, tx, rx, tx_dma, rx_dma, dma_max_bytes, rx_packet,
  rx_idle_eof}>` sets the UART up and moves its data through GDMA: `transmit(bytes)`,
  `receive(buffer)` until `rx_packet` bytes (LEN_EOF) or an idle line, `received()`.
  Self-test 39: UART1 at 1 Mbaud in loopback, 200 bytes out and back in by GDMA after 2.0 ms on
  the board and in QEMU (patch 0023: UHCI model, GDMA reports started lists).
  In loopback `init()` ties the UART's RX signal high first: a pad still routed to it and held
  low (an earlier test's output) started a frame in the freshly reset UART, a garbage byte
  (0xF8/0xFC) ahead of the data on the board; the self-test now holds such a pad low on purpose.
- Sigma-delta (`sdm.hpp`): `SigmaDelta<{channel, pin, sample_hz}>` (80 MHz / 1..256),
  `start(density)`, `set_density`, `stop`. Self-test 40: 1 MHz on GPIO10, the CPU samples the pad
  for 1 ms: high 498/250/750 permille at density 0/-64/+64 on the board (502/251/748 in QEMU,
  patch 0024). PCNT edges are no measure of the density: the hardware's bit pattern is not the
  plain first-order one (259 rising edges per ms at density 0, 232 at -64).
- Camera (`camera.hpp`, the DVP side of LCD_CAM): `Camera<{pclk, data[8], vsync, hsync, de,
  vsync_invert, dma, dma_max_bytes}>`, `capture(buffer)` until `buffer.size()` bytes, `done()`.
  Measured on the board: after the start the controller needs three PCLK edges before a VSYNC
  rise counts (with two it misses the frame), and the two edges after the rise bring no data; a
  VSYNC held high starts nothing. The LCD i80 side driving the same pads is not captured (the
  CPU plays the sensor instead). Self-test 41: 20 bytes in order, board and QEMU (patch 0025).
  `lcd::enable()` now resets LCD_CAM only the first time, so the two sides keep their settings.
- eFuse, read only (`efuse.hpp`): `mac()`, `chip_version()`, `package()`, `block_version()`
  (the Wi-Fi MAC mapping uses its decoding). Nothing is programmed: burning cannot be undone.
  Self-test 42: board 48:27:e2:d2:5d:64, v0.2, package 0, BLOCK2 v1.2 (as esptool reports);
  QEMU's eFuse file (run.py) now has the board's wafer version v0.2 next to its locally
  administered MAC.
- SD/MMC host (`sdmmc.hpp`): `SdmmcHost<{slot, clk, cmd, d0, clock_hz}>`, one slot through the
  matrix, 1-bit bus, polled commands with responses (`command(index, arg, response)`); the two
  clock dividers (PLL_F160M / 2..16 / 2n) as ESP-IDF picks them, at compile time. Card detect and
  write protect are held "present, writable"; CMD and D0 push-pull, the controller switches the
  driver (`gpio::peripheral_bidirectional`, OEN_SEL 0). Not yet: data (IDMAC), 4/8-bit, the card
  protocol. The board has no card slot: self-test 43 counts the 400 kHz clock on the pad (board
  397 rising edges per ms, QEMU 400), CMD0 goes out, CMD8 times out. QEMU: Espressif's
  DesignWare model from the ESP32, wired into the S3 with its card clock (patch 0026).
- Dedicated GPIO (`dedic_gpio.hpp`): `DedicatedGpio<{outputs, out, inputs, in}>`, eight output and
  eight input channels of the PRO CPU, written and read by single instructions (`wur.gpio_out`,
  `ee.wr_mask_gpio_out`, `ee.get_gpio_in`; the upstream assembler knows them) and routed through
  the matrix (PRO_ALONEGPIO 221..228). Self-test 44: GPIO10/11 driven and read back, a masked
  write; 1000 writes in a loop: board 30 ns each, QEMU 20 (instructions, not cycles). QEMU patch
  0027: the channels go through the matrix model (before, `ee.get_gpio_in` read the outputs).
- Debug assistant (`assist_debug.hpp`): the PRO CPU's stack pointer monitor (`watch_stack(lo, hi)`:
  an event when SP leaves the range, with the PC that moved it: a hardware stack bound, the S3's
  PSPLIM) and four watched areas (two DRAM0, two peripheral bus; read and/or write events, with
  PC and SP of the access); raw flags and interrupt source 83. ESP-IDF does not use them on the
  S3, so the behaviour is the board's: the stack PC is the first event's (the outermost call that
  crossed), the area PC that of the access. Self-test 45: a call chain crosses a bound 128 bytes
  below SP, a read of a watched buffer leaves it alone, a write is caught. QEMU patch 0028: a
  model that checks SP at every ENTRY and watches the areas with CPU watchpoints (its area PC is
  the next instruction's). Next: the kernel sets the bound per thread at the context switch.
- Light sleep (`sleep.hpp`): `sleep::light_sleep<clocks>(ticks)` sleeps for RTC_SLOW ticks with
  the RTC timer as the wake-up source, nothing powered down, as ESP-IDF's `esp_sleep_start` /
  `rtc_sleep_init` / `rtc_sleep_start` do: CPU to XTAL, sleep configuration, alarm, SLEEP_EN, then
  the clock tree again. All of it runs from IRAM with interrupts off (the flash clock is the PLL's,
  which the sleep state machine powers down); the template's literal pool goes into IRAM by a rule
  in `esp32s3.ld`. Self-test 46: board 2080 RTC ticks for 2000 requested, 16.2 ms (RC_SLOW about
  128 kHz; the systimer keeps counting, XTAL stays on), cause RTC timer, 240 MHz again; QEMU patch
  0030 (RTC_CNTL: SLEEP_EN stalls the CPU until the alarm). Wake-up sources
  (`sleep::WakeSources`, template argument of `light_sleep`): GPIO pads at a level
  (`gpio_high`/`gpio_low` masks: GPIO_PINn INT_TYPE 4/5 with WAKEUP_ENABLE) and UART0/1 RX edges
  (UART_SLEEP_CONF ACTIVE_THRESHOLD = edges - 3); the same sources reject a sleep while active
  (SLEEP_REJECT_ENA, as ESP-IDF), `Result::reject_cause` says which. Self-test: GPIO7 high and
  UART1 RX (looped back on GPIO6, 0x55 at 9600 Bd) end a 150 ms sleep early; QEMU patch 0034
  (RTC_CNTL looks at the sources every 100 us of a sleep, rejects when one is active at its
  start). Board: GPIO7 high rejects the sleep (377 us), UART1 wakes it after 1.7 ms.
- Tickless idle (`idle_sleep.hpp`): `IdleSleep<Kernel, clocks, tick_hz, WakeSources,
  min_ms>::install(kernel)` sets the kernel's idle hook (`Kernel::set_idle_hook`): when only the
  idle thread is ready, nothing is pending and the next timeout is at least `min_ms` away
  (`Kernel::ticks_until_timeout`), the idle thread light-sleeps until 1 ms before it, measures the
  time asleep with the systimer (XTAL stays on), reprograms the tick (CCOMPARE0) and announces the
  passed ticks (`Kernel::announce_ticks`: the timeouts on the way expire in order). Any interrupt
  source in `WakeSources` (and the RTC alarm) ends the sleep early; other interrupts wait for it.
  RC_SLOW is calibrated against the systimer at install. Self-test: a 100 ms `kernel.sleep()`
  becomes one 99 ms light sleep, kernel clock and systimer agree within a tick, board (RC_SLOW
  calibrated to about 127.4 kHz) and QEMU. Not yet: powering domains down in light sleep.
- Deep sleep (`sleep.hpp`): `sleep::deep_sleep<clocks>(ticks)` with `esp_deep_sleep_start`'s
  power-down set (digital part, Wi-Fi, RTC peripherals, VDDSDIO, XTAL, 8 MHz oscillator; RTC
  memories and regulator kept, not the ultra-low mode). The wake-up is a reset: the ROM boots the
  image again (STORE6 cleared: no wake stub), `reset_cause()` is `deep_sleep_reset`,
  `wakeup_cause()` the timer, and objects marked `RTOS_RTC_NOINIT` (`.rtc_noinit` in the RTC fast
  memory, 8 KB at 0x600FE000, never initialised) kept their values. Self-test: the first boot
  marks the RTC memory and sleeps 2000 ticks before the kernel tests, test 47 checks the wake-up
  (board: 3348 ticks = about 25 ms past the alarm for the ROM's boot). QEMU patch 0031: SLEEP_EN
  with DIG_PWC.DG_WRAP_PD_EN stalls both cores, the alarm resets the system with DEEPSLEEP_RESET,
  and the RTC timer and wake-up cause survive that reset (the RTC domain stays powered).
- ULP-RISC-V (`ulp.hpp`): programs in C, built with a second upstream toolchain
  (`tools/riscv/build-toolchain.sh`: binutils 2.47 and GCC 16.2.0, C only, riscv32-unknown-elf,
  `C:\opt\gcc16-riscv32`, RTOS_RISCV_ROOT in the esp32s3 preset), RV32IM without the C extension,
  no C library. `rtos_esp32s3_ulp_program(<name> SOURCES ...)` links them with `ulp/ulp.ld` (4 KB
  of the RTC slow memory from address 0, the RTC peripherals at 0x8000) and `ulp/start.S` /
  `runtime.c` (stack, `rtos_ulp_halt`: COCPU_DONE as `ulp_riscv_halt`), and `tools/ulp_embed.py`
  turns the image into a header: `rtos_ulp::<name>::image` and the addresses of the program's
  global variables for `ulp::var<T>(address)`. `ulp::load(image)` copies it into the RTC slow
  memory, `ulp::run(period)` starts the ULP timer as `ulp_riscv_run` does (period in RTC slow
  ticks), `ulp::stop()`. Self-test 48: the timer runs a program every 1000 ticks, which counts its
  runs and computes from an input the main CPU wrote (board and QEMU: 7 runs in 50 ms). QEMU patch
  0032: an RV32IM interpreter in RTC_CNTL, started by the ULP timer, run in no virtual time.
- An unused APP CPU is parked in `waiti` by the start-up (`app_cpu::park`): in reset it would keep
  core 0's CPU clock running in `waiti` (33 mA at 240 MHz, measured: `docs/esp32s3-wifi-open.md`).
- AMP on the APP CPU (`app_cpu.hpp`): `app_cpu::start(entry, stack)` opens core 1's cache buses,
  takes it out of stall, clock gate and reset and hands the ROM the entry
  (`rtos_esp32s3_entry_core1` in `startup.cpp`, as ESP-IDF's `start_other_core` /
  `call_start_cpu1`); core 1 sets vectors, FPU and its interrupt stack and calls `entry`, which
  creates its threads and starts its kernel. `RTOS_XTENSA_BIND_KERNELS(k0, k1)` routes the
  context switch and the tick by core. Shared data lives in internal SRAM (uncached, shared):
  `rtos::Seqlock<T>` for an area with one writer (a process image: the control core writes inputs
  and measured values, the network core's OPC UA / Modbus servers read snapshots, and one more
  Seqlock for the set points the other way), `rtos::SpinLock` where both cores write, `SpscRing`
  for streams. Cross-core interrupts: FROM_CPU_INTR0..3 through the other core's interrupt
  matrix (`intmatrix::map(source, 1)`). Self-test 49: core 1 publishes an image every tick of
  its kernel, core 0 reads ~90000 snapshots in 50 ms without a torn one, five requests through
  FROM_CPU_INTR3 are answered by a thread on core 1 (board and QEMU, which already models core 1's
  reset and the second matrix).
- USB-Serial-JTAG (`usb_serial_jtag.hpp`): the chip's fixed CDC-ACM serial port on the native USB
  (303A:1001), two 64-byte FIFOs, no USB stack: `write`/`flush`/`read` never wait,
  `host_active()` from the start-of-frame flag. Echo app `esp32s3_usj_echo` (RAM image on the
  board, checked with `tools/usb_echo_check.py 20 303a:1001`). QEMU patch 0029 replaces the stub
  with a model whose serial port is a character device; `esp32s3_usj_qemu`: run.py
  (`--usj-echo`) is the host on its socket and runs the check's steps (79, 64, 4000 bytes).
  Board check open: Windows reports the board's native USB device as unknown (device descriptor
  request failed), also with only the ROM running, so it is the connection; the echo has not run
  on the board yet.
- PSRAM (`psram.hpp`, `src/psram.cpp`): `Psram<{size_bytes, freq_mhz}>::init()` brings the
  quad-SPI PSRAM up as ESP-IDF's quad driver does (from IRAM with the caches suspended: SPI1 at
  20 MHz for the SPI-mode commands, write/read check, ID, reset, QPI; SPI1 restored afterwards),
  sets SPI0's PSRAM side (QPI, 38h/EBh, 40 MHz) and maps the pages at the top of the data bus
  (2 MB: 0x3DE00000). Self-test 25, before the flash test (SPI1 still serves the flash after
  the bring-up): the board's chip answers 0x1B5D0D (AP Memory, 2 MB); every word of the 2 MB
  written with its address and read back through the data cache, then the complement: no bad
  word (board: 267 ms writing, 144 ms reading). QEMU: Espressif's PSRAM model on CS1, `-m 2M`
  in `emulation/run.py`. Not here: octal PSRAM, timing tuning above 40 MHz, ECC.
- Static objects in the PSRAM: `RTOS_EXT_RAM std::array<std::byte, N> buf;` (`rtos/ext_ram.hpp`,
  the same macro for every port with external RAM). The linker scripts place the section
  `.ext_ram.bss` (NOLOAD) at the top 2 MB of the data bus, where the PSRAM is mapped;
  `Psram::init()` zeroes it, or fails if it lies outside the mapped window. Zero-initialised
  objects only (`constinit`: no constructors before `main`), not touched before `init()`.
  The PSRAM self-test checks a 256 KB array and a word there: in the window, zero after init,
  values kept (board and QEMU). The STM32 linker scripts (no external RAM yet) discard the section,
  so such objects fail to link there instead of landing in internal RAM.
- USB OTG (`usb_otg.hpp`): the Synopsys DWC2 core is the STM32's OTG_FS IP, so the device driver
  moved from `port/stm32` to `port/dwc2` (`dwc2::UsbDevice<Regs>`, the H743 binds it as
  `UsbOtgFs`); the ESP32-S3 binds 5 IN endpoints of 16 FIFO words in 256 words of FIFO RAM, TRDT
  5, interrupt source 38. `UsbOtgHardware::enable()` hands the internal PHY to the OTG core
  (RTC_CNTL_USB_CONF), so USB-Serial-JTAG leaves the bus until the next reset; ID/VBUS lines are
  matrix constants (device, no VBUS sensing). Board: `esp32s3_usb_echo` (RAM image, CDC-ACM echo
  1209:0001) passes `tools/usb_echo_check.py` (79, 64 and 4000 bytes, about 400 KB/s echoed).
  QEMU: patch 0014, a DWC2 model with the scripted host of the H743's Renode model
  (`esp32s3_usb_qemu`: enumeration, SET_CONFIGURATION, 79-byte echo).
- USB console and network (`apps/esp32s3/usb_net.cpp`, `esp32s3_usb_net`): one composite device
  on the native USB port, CDC-ACM (a serial console) and CDC-NCM (Ethernet to the PC, no driver
  to install on Windows 11, Linux, macOS), served by one network thread. The device is
  192.168.7.1, its DHCP server gives the PC 192.168.7.2 without router or DNS (the link never
  becomes the PC's default route), mDNS answers esp32s3.local. HTTPS (https://192.168.7.1/, a
  status page and /api/status, certificate of the project CA for 192.168.7.1 and esp32s3.local in
  the build tree's `certs-esp32s3-usb`) and SSH (`ssh -i <build>/certs-esp32s3-usb/ssh_client.key.pem
  shell@192.168.7.1`) next to the serial console; console and SSH run the same commands: `help`,
  `uptime`, `temp` (the internal temperature sensor), `exit`. The console is
  `rtos/terminal/console.hpp` (echo, line editing, prompt; host tests `Console.*`), the SSH side
  `rtos/net/ssh_shell.hpp` (host test `SshShellTest` with a wolfSSH client over the stack). IN
  endpoints 1..4: the OTG core has TX FIFOs for IN endpoints 0..4 only. QEMU patch 0033
  (`esp32s3_usb_net_qemu`): the scripted host opens the console (DTR), types `help` and checks the
  answer, selects the NCM data interface and gets the ARP reply of 192.168.7.1 in an NTB.
  Board (Windows 11, no driver installed): COM port and network adapter "rto5s network", DHCP
  192.168.7.2, ping < 2 ms, esp32s3.local resolves, https://192.168.7.1/ with the CA-signed
  certificate (curl: `--ssl-no-revoke`, the project CA has no CRL), `/api/status`, SSH with
  OpenSSH (interactive and piped: `"temp" | ssh -T ...`, exit status 0), the serial console.
  SshSession now keeps a channel open after the client's EOF until its input is read
  (`input_ended()`; regression test `SshShellTest.PipedInputRunsBeforeTheEof`).
- GDMA (`gdma.hpp`): the channel a template argument, `Chain<N>` descriptors (dma_types.h layout,
  4092 bytes each) in .bss, `start_tx`/`start_rx` as gdma_ll.h does it; SPI2 uses it, AES/SHA
  still run their own block interfaces.
- QEMU's APP CPU: on the chip core 1 stays in reset with its clock off until the firmware releases it
  (SYSTEM_CORE_1_CONTROL_0). Espressif's model let it run the ROM from power-on, and under
  `-icount` its instructions took ~88 % of the virtual time, so the firmware ran in bursts of
  ~65 us per millisecond (patch 0010 holds it).
- RAM-only images for driver tests (`rtos_add_firmware(<name> RAM ...)`, `esp32s3_ram.ld`):
  everything in SRAM1, no flash part. `tools/esp32s3_ramrun.py COM11 <name>.img` has the ROM load
  and start it (esptool `--no-stub load-ram`, 921600 baud) and shows the console: about 3 s instead
  of flashing. `esp32s3_crypto_bench` is one.
- The kernel self-test's GPIO test drives GPIO4/5: on a board with the BME280 on them (external
  pull-ups) its pull-down step fails; it is meant for QEMU and a bare module.

- JTAG on the board over the native USB socket (USB-Serial-JTAG, interface 2): ESP-IDF's OpenOCD
  (`openocd -c "set ESP_ONLYCPU 1" -f board/esp32s3-builtin.cfg`, core 1 is held in reset) halts
  the running firmware and serves GDB on port 3333. Windows: the interface needs a WinUSB binding
  with a `DeviceInterfaceGUIDs` value (Zadig's package, or the value set under the interface's
  `Device Parameters`); Windows' own automatic WinUSB binding has none, OpenOCD then reports
  `LIBUSB_ERROR_NOT_FOUND`.

Not yet: the WPA crypto table (wolfCrypt or hardware), the libraries' power-save setting (pings
40-120 ms), the hardware ECC/SHA accelerators for TLS.

Radio note: a firmware with modified PHY/RF code is no longer the configuration Espressif's module
certification (CE/FCC) covers; for products the original calibration stays bit-identical until a
measurement says otherwise.

## Hardware decisions

- Reference hardware (Klaus, 2026-12-13): 16 MB flash, 2 MB PSRAM (a quad-SPI PSRAM, as in the
  N16R2 modules; octal is not needed). Flash images are built for 16 MB.
  The first board on the bench has 8 MB (N8R2); the images boot there unchanged, the header's
  flash size is not used by a direct boot and the firmware stays far below 8 MB.
- Second core: AMP (each core its own kernel), SMP kept possible (see stage 2).

## Boot selector and A/B firmware slots

`apps/esp32s3/boot_selector.cpp` is an 8 KB RAM-only image at flash offset 0, placed at the top of SRAM1 (data bus 0x3FCD8000..0x3FCE96F0). It reads the boot record (`rtos::update::select`), copies the chosen slot's RAM segments word by word to their load addresses, and passes the slot's flash offset to the firmware in a handoff at 0x3FCE96F0 ("RBSL", base, check word). The firmware's start-up maps its XIP pages from that base, so the same image runs in either slot. Layout: `boot::layout_8mb` (`port/esp32s3/include/rtos/port/esp32s3/boot.hpp`). QEMU models the two bus views of SRAM1 as separate memories, so the selector writes each segment through its own load address, as the ROM does. Tests: `esp32s3_boot_slots_qemu` (update, rollback, confirmation in five starts), and the same firmware on the board. The demo app is in `docs/webmanager.md`.
