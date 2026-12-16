# Web manager, Wi-Fi manager and updates

rto5s provides the framework and the components. The application composes them. This holds for the
web app parts, the backend components, the BestBinaryBuffers protocols and the builder steps. Demo
apps show the composition: `apps/esp32s3/webmanager.cpp` is the one for this document. The large
applications are composed the same way: the factory-in-a-box firmware (FCU), labathome and sensact.

## Components

| Component | Where | What it does |
|---|---|---|
| WebSocket protocols | `web/protocol/*.cs`, builder `GenerateWsProtocols` | BestBinaryBuffers schemas, generated into `ws_protocol.hpp` (firmware) and `ws-protocol.ts` (web apps) |
| `rtos::web::Manager` | `include/rtos/web/manager.hpp` | Routes WebSocket frames to the plugins. No heap, no virtual calls |
| `rtos::web::WifiManager` | `wifi_manager.hpp` | Set-up access point, scan, join, fallback to the access point, credentials. Independent of chip and driver (concept `WifiControl`) |
| `rtos::web::DualWifiControl` | `wifi_dual_control.hpp` | `WifiControl` for the own upper MAC: `rtos::wifi::Dual` and the station's DHCP client |
| `rtos::web::NvsCredentialStore` | `nvs_credentials.hpp` | The credentials as one NVS value |
| `rtos::web::SystemPlugin` | `system_plugin.hpp` | Firmware, chip, flash layout with the slot states, restart, confirmation |
| `rtos::web::UpdateUpload` | `update_upload.hpp` | `POST /upload/update`: streams an update file into the slots |
| `rtos::wifi::Dual` | `include/rtos/wifi/dual.hpp` | Station (`Link`) and access point (`AccessPoint`) on one radio, like ESP-IDF's APSTA |
| `rtos::wifi::AccessPoint` | `access_point.hpp`, `authenticator.hpp` | WPA2-PSK access point as a `NetDriver` |
| `rtos::update` | `include/rtos/update` | Update file, firmware slots (A/B, boot record), package slots, streaming receiver |
| ESP32-S3 boot selector | `apps/esp32s3/boot_selector.cpp`, `port/esp32s3/.../boot.hpp` | 8 KB RAM-only image at offset 0. It selects the slot; the firmware maps XIP from its slot |
| Web app | `web/apps/webmanager` | Wi-Fi page and system page with upload. Built by the builder into `index.html.br` |
| Update files | builder `MakeUpdate` (`tools/builder/rto5s_builder/UpdateFile.cs`) | Writes the container from a firmware image and/or data sections |

## The demo app

`esp32s3_webmanager` (`<build>/apps/esp32s3/esp32s3_webmanager.slots.bin`, esptool at 0x0):

- First start, with no credentials: the access point `rto5s-xxxxxx` opens with the passphrase `rto5s-setup`. The page is at https://192.168.4.1/, and its certificate also names that address.
- The Wi-Fi page joins a network while the access point stays open. The access point moves to the station's channel. After a successful join, the access point closes a minute later.
- The system page shows the layout (`boot::layout_8mb`): boot, records, nvs, app0/app1, pkg0/pkg1. It also offers restart and confirmation of a pending firmware.
- An update file uploaded there writes the inactive slot. After the restart the new firmware runs as *pending*. Without a confirmation the next start returns to the old one.

Make an update file:

```
dotnet run --project tools/builder/rto5s_builder -- MakeUpdate --out app.rto5supd \
    --product rto5s-webmanager --chip esp32s3 --version 0.1.1 \
    --firmware build/esp32s3/apps/esp32s3/esp32s3_webmanager.img
```

## Sensact: station firmware and station package, generalised

Sensact needs two things, and both are now general:

1. **A base firmware per station type and a package per station** (web UI, station configuration). The update file is the container for both. A firmware section goes into the firmware slots. The application's section types (0x0001..0x00EF) go into the package slots. The format and layout are those of sensact's `station_package.hh`; only the magic is a parameter (`sensact_magic` "SNSCTPKG"), so existing sensact tools keep working.
2. **Packages bound to the firmware they were built for.** A package carries the compat id of its firmware. `PackageSlots::mount()` takes only a package whose id matches the running firmware's. A *bundle* (firmware plus package in one file) is power-fail safe: the new package waits for the new firmware.

Other applications use the same mechanism without sensact's types: labathome for experiment descriptions, the FCU for its register map and its web app. That is why it lives in rto5s, and not in sensact.

### One sensact code base from the STM32F103 to the ESP32-S3

This works when the code base is split along rto5s's own line: the application logic depends only on concepts, and every station type composes what its chip has.

- **The station logic** (sensact's applications: blinds, lights, PWM, inputs) is chip-independent C++26 against concepts: an output, an input, a bus, a clock. It is compiled and host-tested once.
- **The node configuration** comes from the builder: per station a generated header (which applications, which pins, which bus addresses) and, on chips with flash to spare, a package with the same content. The F103 compiles its configuration in (64 KB flash, no package slots: `Pkg = void`). The ESP32-S3 can change its configuration with a package update and no new firmware.
- **The transport** differs per chip, behind one concept: CAN (bxCAN on the F103, TWAI on the S3) between stations, Wi-Fi with the web manager only where there is a radio. The update receiver takes a stream, so a CAN transfer can feed the same `Receiver` as the HTTPS upload. Small stations can be updated over the bus.
- **The features scale by composition, not by `#ifdef`.** A station type is one `apps/sensact/<type>.cpp` that composes its plugins. A feature that a chip cannot carry (TLS, web app, packages) is simply not composed. `SystemPlugin<Port, Fw, void>` and `Receiver<Fw, void>` already show the pattern.

The open points are the builder's compat id (a hash of what firmware and package share, replacing the product name used now) and a CAN transport for the receiver. A boot selector for the STM32 chips is also open; the update core is already chip-independent.
