<!-- SPDX-License-Identifier: MIT -->
# Build pipeline: board profile, code generation, web app (plan)

Status 2026-12-14: decisions taken (Klaus: C#, .NET 10 and Node required, MIT, Vite plugin moves in); step 1 done. Goal: what the FCU and sensact builders do before
compiling becomes part of rto5s, so that every rto5s firmware gets it from one place.

## What exists today

| Part | Where | Size | State |
|---|---|---|---|
| `FirmwareBuilder.Common` (build steps, board archive, STM32 and ESP32 identity, certificates, git info, web build, display fonts, terminal catalog) | `C:\repos\dotnet_libs\firmware_builder_common` (C#, net10.0) | ~5.6k lines | own git repository (GitHub `klaus-liebler/firmware_builder_common`), no licence file |
| `UniversalRegisterAccess` (register schema as C# classes -> C++ register map, OPC UA address space, BACnet, EtherCAT, CANopen, TypeScript, Markdown) | `C:\repos\dotnet_libs\universal_register_access` | ~2.5k lines | own git repository, **no tests** |
| `BestBinaryBuffers` (WebSocket protocol schema -> C++ and TypeScript) | `C:\repos\dotnet_libs\best_binary_buffers` | ~4k lines incl. tests | own git repository |
| FCU builder (`[BuildStep]` methods, pipelines, labels, DFU, Renode board) | `factory_in_a_box/firmware_factory_control_unit/builder` | ~2k lines | git (factory_in_a_box) |
| sensact builder (house model, station packages, ESP-IDF build/flash) | `sensact/sensact_firmware/builder` | ~1.4k lines | git (sensact) |
| Vite plugin: inline JS/CSS, minify (Lit-aware), Brotli -> `index.html.br` | `npm-packages/@klaus-liebler/vite-firmware-single-file` (moved to `web/packages`, deleted there 2026-12-14) | 3 files | git (npm-packages), ISC |
| Shell (`@klaus-liebler/ui-shell`) | `npm-packages`, a sibling checkout (`file:` link from `web/packages/webmanager-parts`) | | shared with factory_in_a_box, sensact, labathome, MatPerfekt |
| rto5s web | `web/index.html` (static test page), Brotli by `brotli.exe` in `apps/net/CMakeLists.txt`, `--embed-dir` | | |
| Board archives | `OneDrive - HSOS\esp32_boards\<last6>_<mac12>\board_info.json` (sensact), `...\stm32_boards\<short>_<uid>\` (FCU) | | outside every repository |

The generators already write rto5s code: the FCU's `register_map_opcua.hpp` includes
`rtos/opcua/registers.hpp`, `address_space.hpp`, `node_ids.hpp`. rto5s itself does not use them:
`apps/net/main.cpp` writes its OPC UA register nodes by hand, and the display fonts are generated
with `FirmwareBuilder.DisplayFonts` and checked in so that rto5s builds without the C# tools.

## Target

1. **One code generator in rto5s.** The three C# libraries move to `tools/builder/` (SPDX MIT,
   with their tests in `tools/test.py`). The FCU references them through its `rto5s` submodule,
   sensact through `C:\repos\rto5s`. `C:\repos\dotnet_libs` goes away once both build from there.
2. **The builder drives, CMake compiles** (changed 2026-12-14 on Klaus's request: no generation
   logic in CMake). `tools/builder/rto5s_builder` generates into the build tree (never into the
   repository) and then calls `cmake --preset`/`cmake --build`; CMake only adds the generated
   directories (`rtos_generated()`). Steps: `GenerateRegisterMaps`, later `GenerateWsProtocol`,
   `BuildWebApp` (`vite build` -> `index.html.br`), `GenerateBoardProfile` (see 4).
   The .NET 10 SDK and Node become required build tools of rto5s (as Python and brotli are now).
   The fonts then move to a build step too and their checked-in output goes.
3. **Web app base in rto5s.** `web/` becomes an npm workspace: the Vite plugin moves in
   (`web/packages/vite-firmware-single-file`, MIT), plus a small base app (Lit, the connection to
   the firmware's WebSocket protocol, generated register map) that `apps/net` uses instead of the
   static page. The `brotli.exe` step goes (the plugin compresses). The shell stays in
   `npm-packages` (sensact and labathome on ESP-IDF use it too); the FCU app keeps using it.
4. **Board profile before compiling.** Two parts with a clear border to the Wi-Fi work
   (`docs/esp32s3-wifi-open.md`, "Board profile"):
   - *Pipeline (this plan):* `builder board read` reads the connected board (ESP32: `esptool` /
     `espefuse summary --format json`; STM32: `STM32_Programmer_CLI` UID, as the FCU does now)
     and stores it in the board archive. A CMake cache variable `RTOS_BOARD` (board id, set in a
     gitignored `CMakeUserPresets.json`, archive roots as `RTOS_BOARD_ARCHIVE_ESP32` /
     `RTOS_BOARD_ARCHIVE_STM32` defaulting to the OneDrive folders) makes the build generate
     `board_profile.hpp` in the build tree: identity (MAC/UID), hostname, and the chip sections.
     Without `RTOS_BOARD` no profile header exists and the firmware takes the run-time path.
   - *Content (Wi-Fi thread):* which eFuse fields the ESP32-S3 needs (package version, bias,
     temperature sensor and ADC trims), the calibration firmware and its output format, and the
     `constexpr` structure the PHY code consumes. The builder stores that output as
     `esp32s3_phy.json` next to `board_info.json` and renders it through a generator the Wi-Fi
     thread defines.
   Board archive layout stays as it is (`board_info.json` per board, existing sensact boards keep
   working); rto5s adds files next to it, never renames folders.

## Steps (each one builds and passes its tests)

1. **Move the C# libraries** into `tools/builder/` (done: history merged, SPDX headers,
   `tools/builder/builder.slnx`); `dotnet test` in `tools/test.py`; first tests for `UniversalRegisterAccess`
   (golden files of the FCU schema). FCU and sensact switch their `ProjectReference`; FCU bumps
   its submodule. Nothing in the firmware changes.
2. **Register maps in rto5s** (done): the builder `tools/builder/rto5s_builder` (`[BuildStep]`
   methods as in the FCU and sensact builders) generates, CMake only compiles (Klaus,
   2026-12-14: the logic stays readable in C#). `GenerateRegisterMaps` reads the schema
   directories listed in `Steps.RegisterMaps` and writes into `<build tree>/generated/<schema
   dir>`; `Build --preset <p>` = generate + `cmake --preset` + `cmake --build`. CMake's part is
   `rtos_generated(<target> <dir>)` (`cmake/rtos_generated.cmake`): include path, and a stop with
   the builder command when the files are missing or a schema file is newer than the last
   generation. `tools/test.py` runs `Generate` before every `cmake --preset`.
   `apps/net/registers/FcuNet.cs` replaces the hand-written OPC UA nodes and BACnet points of
   `fcu_net`; its OPC UA variables now sit in a region folder (`Objects/FCU/Example/Led`,
   NodeIds unchanged). `net_renode` 63/63 on the H743.
   Still open: English comments in the generated files (changes the FCU's output too).
3. **Web base** (done, first part): `web/` is an npm workspace (`web/package.json`:
   `apps/*`, `packages/*`). The Vite plugin moved to `web/packages/vite-firmware-single-file`
   (`@rto5s/vite-firmware-single-file`, MIT); fcu_net's page is the first app
   (`web/apps/fcu_net`). Builder steps `InstallWebPackages` (`npm ci` when `node_modules` is
   older than `package-lock.json`) and `BuildWebApps` (list `Steps.WebApps`: Vite into
   `generated/<app dir>/index.html.br`, plus `blob.bin` for the network test); CMake only embeds
   that directory (`rtos_generated(<target> <dir> EMBED)`), `brotli.exe` is gone. The page is
   minified now (9.6 KB -> 7.5 KB, 3.0 KB Brotli). `net_renode` 63/63.
   Open: a Lit/TypeScript base app instead of the plain page; sensact and labathome take the
   plugin from rto5s instead of `npm-packages`.
4. **Board profile** (done 2026-12-15): builder steps in
   `tools/builder/rto5s_builder/BoardProfile.cs`.
   - `ReadBoard --port COMx`: `esptool flash-id` and `espefuse summary` into the board archive
     (`<archive>/<id>/board_info.json`, `efuse_summary.json`; id as sensact's,
     `<last 6 hex>_<MAC>`). Archive: `--board-archive`, else `RTOS_BOARD_ARCHIVE`, else
     `<OneDrive>\esp32_boards`.
   - `CalibrateBoard --port COMx --preset esp32s3`: loads `esp32s3_phy_cal` into RAM
     (`tools/esp32s3_ramrun.py`, nothing flashed), which starts the PHY with the full calibration
     and prints its calibration data (`PHYCAL` lines); stored as `esp32s3_phy.json` (the 0x2F4
     bytes the PHY fills - version, MAC, `phy_param`, checksum - and some decoded values for
     people). `--qemu` does the same in Espressif's QEMU.
   - `GenerateBoardProfile` (part of `Generate` when the tree has a board: `--board <id>`, which
     `Compile` passes on as `-DRTOS_BOARD`, or `RTOS_BOARD` in its cache):
     `generated/board/rtos_board_profile.hpp` - id, hostname, MAC, the web account's record (5),
     the PHY calibration data. Without a board `boards/no_profile/rtos_board_profile.hpp` (same
     names, empty) is used. CMake: `rtos_board_profile(<target>)` (`cmake/rtos_generated.cmake`).
   - The firmware (`adapter.hpp`, `phy_enable`): with calibration data whose MAC is the chip's,
     the PHY starts from them (mode "stored data", no calibration); on another chip, or with
     data the PHY rejects (version, checksum), it calibrates and logs a warning. The MAC
     comparison is the adapter's own: the PHY's checksum covers the data, not the chip (its MAC
     is only copied in) - without it another board's valid profile was taken. Regression tests
     in QEMU: `esp32s3_phy_cal_own_qemu` (the emulator's data: start from them),
     `esp32s3_phy_cal_foreign_qemu` (another chip's: calibrates); profiles in
     `tests/esp32s3_profile` (emulator data, not a board's).
   - `esp32s3_wifi_phy_trace_qemu` runs only without a board: with a profile's data the PHY state
     stays equal to libphy's, but the MAC's register accesses during the scan shift with the
     shorter start.
   - On the board (COM11, ESP32-S3 48:27:e2:d2:5d:64, 2026-12-15): the PHY's start takes 31.9 ms
     with the full calibration, 16.4 ms from the profile's data (`esp32s3_phy_cal` with
     `--board d25d64_4827e2d25d64`: 5/5).
   - Not done: leaving the calibration code out of profile builds (the 15 KB): the fallback on
     another chip needs it; a build option for that comes when a product wants the flash.
5. **Generic steps from the FCU builder** (done 2026-12-15; `Provisioning.cs`):
   - `GenerateBuildInfo` (every `Generate`): `generated/build_info/rtos_build_info.hpp` -
     `git describe --tags --always --dirty`, commit, dirty, commit date (no build time: the same
     commit builds the same image). CMake: `rtos_build_info(<target>)`; the web manager shows it
     on its system page.
   - `GenerateBoardCertificate` (with a board): HTTPS and OPC UA certificates for
     `<hostname>.local`, `<hostname>.fritz.box` and the fallback address 192.168.4.1 (the access
     point; no other IPv4: a board gets its address by DHCP; `make_certs.py --ip "" --dns
     --extra-ip`; lists in `Provisioning.cs`). A domain the CA's name constraints do not permit
     is left out with a warning (rtoosCA2 and rtoosOpcUaCA permitted only `.local`; rtoosCA3 and rtoosOpcUaCA2, 2026-12-15, permit `.fritz.box` too),
     signed by the project CA (`RTOS_CA_CERT`, read from the preset when the tree has no cache
     yet), kept in `<archive>/<id>/rto5s_certificates` and issued again only when they expire or
     their names change; `rtos_certificates(... BOARD)` embeds them instead of the development
     certificate (`esp32s3_web_certs`).
   - Web credentials (with a board): the board's one-time password in `board_info.json`
     (`webAdminPassword`, created once and printed for the label), in the profile only as
     PBKDF2-HMAC-SHA256 record (`web_admin_*`, 6000 iterations, salt from board and password).
   - The development certificates of the emulator and test trees (`certs/`, the esp32s3 demo
     certificates) stay as they are: `make_certs.py` at configure; they are test data of those
     trees, not a board's.
   - Labels, DFU, the Renode board and flashing stay in the FCU's builder.

## Decisions (Klaus, 2026-12-14)

- The builder stays C#; .NET 10 and Node become required build tools of rto5s.
- The libraries move to rto5s under MIT; `C:\repos\dotnet_libs` goes once FCU, sensact and
  labathome build from rto5s and rto5s is pushed (the local `firmware_builder_common` had one
  commit not on GitHub; it is in rto5s's history now).
- The Vite plugin moves into rto5s; sensact and labathome take it from there. Both move to rto5s
  completely in the week after 2026-12-14, so the pipeline must serve ESP32-S3 firmware directly.
