# ESP32-S3 examples (RTOS_CHIP = esp32s3, preset esp32s3): the boot self-test of the start-up and
# the kernel self-test on the Xtensa port.
rtos_add_firmware(esp32s3_boot_test SOURCES boot_test.cpp LIBRARIES rtos_esp32s3)
# the ULP-RISC-V program of its test_ulp
rtos_esp32s3_ulp_program(ulp_selftest SOURCES ../selftest/esp32s3/ulp_selftest.c)
rtos_add_firmware(esp32s3_selftest SOURCES ../selftest/main.cpp ../selftest/esp32s3/target.cpp LIBRARIES rtos_esp32s3 rtos_esp32s3_spi_flash
                  rtos_esp32s3_psram ulp_selftest)
# wolfCrypt's cost on the LX7 (TLS handshake, record ciphers): for the board, cycles from CCOUNT;
# RAM-only (esptool --no-stub load-ram)
# I2C target (EEPROM emulation) on the board, I2C0 -> I2C1 on jumpered pads: RAM-only
rtos_add_firmware(esp32s3_i2c_target RAM SOURCES i2c_target.cpp LIBRARIES rtos_esp32s3 rtos_kernel)
# USB OTG (CDC-ACM echo) on the native USB port, checked from the PC with tools/usb_echo_check.py: RAM-only
rtos_add_firmware(esp32s3_usb_echo RAM SOURCES usb_echo.cpp LIBRARIES rtos_esp32s3 rtos_kernel)
# ... the same as a flash image for QEMU, whose DWC2 model brings its own scripted USB host
rtos_add_firmware(esp32s3_usb_echo_qemu SOURCES usb_echo.cpp LIBRARIES rtos_esp32s3 rtos_kernel)
# USB console and network on the native USB port: CDC-ACM console and CDC-NCM (DHCP server, mDNS,
# HTTPS, SSH shell; usb_net.cpp). Certificate (192.168.7.1, esp32s3.local) and SSH keys in the build
# tree: development keys never go into version control.
rtos_certificates(esp32s3_usb_certs DIR ${CMAKE_BINARY_DIR}/certs-esp32s3-usb HOST esp32s3.local IP 192.168.7.1)
rtos_add_firmware(esp32s3_usb_net SOURCES usb_net.cpp LIBRARIES rtos_esp32s3 rtos_kernel rtos_tls rtos_esp32s3_wolfcrypt esp32s3_usb_certs
                  CONFIG config/usb_net)
# Ethernet with a W5500 on SPI2: DHCP, ping, HTTP (docs/w5500.md); the same demo as fcu_w5500
rtos_add_firmware(esp32s3_w5500 SOURCES ../w5500/main.cpp ../w5500/esp32s3/target.cpp LIBRARIES rtos_esp32s3 rtos_kernel
                  CONFIG ../w5500/esp32s3/config)
target_include_directories(esp32s3_w5500 PRIVATE ../w5500/esp32s3)
# the native 1-Wire master on the RMT: search and DS18B20 (apps/onewire)
rtos_add_firmware(esp32s3_onewire SOURCES ../onewire/main.cpp LIBRARIES rtos_esp32s3 rtos_kernel)
target_include_directories(esp32s3_onewire PRIVATE ../onewire/esp32s3)
# SPI transfers by GDMA with the thread asleep, on a looped pad (apps/spi_dma)
rtos_add_firmware(esp32s3_spi_dma SOURCES ../spi_dma/main.cpp LIBRARIES rtos_esp32s3 rtos_kernel)
target_include_directories(esp32s3_spi_dma PRIVATE ../spi_dma/esp32s3)
# USB-Serial-JTAG echo, checked from the PC with tools/usb_echo_check.py (303a:1001): RAM-only
rtos_add_firmware(esp32s3_usj_echo RAM SOURCES usj_echo.cpp LIBRARIES rtos_esp32s3)
# ... and as a flash image for QEMU, whose model's serial port emulation/run.py drives (--usj-echo)
rtos_add_firmware(esp32s3_usj_echo_qemu SOURCES usj_echo.cpp LIBRARIES rtos_esp32s3)
rtos_add_firmware(esp32s3_crypto_bench RAM SOURCES crypto_bench.cpp LIBRARIES rtos_esp32s3 rtos_tls rtos_esp32s3_wolfcrypt)
# wolfSSL's settings.h warns (#warning) on Xtensa that it falls back to its small, constant-time
# Curve25519/Ed25519 code; that is what the benchmark measures
target_compile_options(esp32s3_crypto_bench PRIVATE -Wno-cpp)
target_include_directories(esp32s3_selftest PRIVATE ../selftest ../selftest/esp32s3)

# A/B firmware slots (rtos/port/esp32s3/boot.hpp): the boot selector at flash offset 0 (RAM-only,
# at the top of SRAM1) and a firmware that walks through update, rollback and confirmation in QEMU;
# <name>.slots.bin: the selector at 0, the firmware in both slots (tools/esp_flash_compose.py)
rtos_add_firmware(esp32s3_boot_selector SOURCES boot_selector.cpp LIBRARIES rtos_esp32s3_spi_flash
                  LINKER_SCRIPT ${PROJECT_SOURCE_DIR}/port/esp32s3/esp32s3_boot.ld)
rtos_add_firmware(esp32s3_boot_slots_test SOURCES boot_slots_test.cpp LIBRARIES rtos_esp32s3_spi_flash)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
function(rtos_esp32s3_slots_image firmware)
    set(out ${CMAKE_CURRENT_BINARY_DIR}/${firmware}.slots.bin)
    add_custom_command(OUTPUT ${out}
        COMMAND Python3::Interpreter -I ${PROJECT_SOURCE_DIR}/tools/esp_flash_compose.py ${out}
                0x0=$<TARGET_FILE_DIR:esp32s3_boot_selector>/esp32s3_boot_selector.img
                0x20000=$<TARGET_FILE_DIR:${firmware}>/${firmware}.img
                0x1A0000=$<TARGET_FILE_DIR:${firmware}>/${firmware}.img ${ARGN}
        DEPENDS ${firmware} esp32s3_boot_selector ${PROJECT_SOURCE_DIR}/tools/esp_flash_compose.py
        COMMENT "${firmware}.slots.bin: boot selector and ${firmware} in both slots")
    add_custom_target(${firmware}_slots ALL DEPENDS ${out})
endfunction()
rtos_esp32s3_slots_image(esp32s3_boot_slots_test --size 16MB)

# ---- self-test in the emulator (ctest --preset esp32s3) -----------------------------------
# QEMU only: Espressif's QEMU fork (machine esp32s3) runs the chip's ROM, which loads the image.
# There is no Renode platform for the ESP32-S3 (docs/esp32s3.md).
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(RTOS_RUNNER ${PROJECT_SOURCE_DIR}/emulation/run.py)
if(EXISTS "${RTOS_QEMU_ESP32}")
    add_test(NAME esp32s3_boot_test_qemu
             COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_boot_test>/esp32s3_boot_test.flash.bin
                     --platform esp32s3 --exe ${RTOS_QEMU_ESP32})
    add_test(NAME esp32s3_boot_slots_qemu
             COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_boot_slots_test>/esp32s3_boot_slots_test.slots.bin
                     --platform esp32s3 --exe ${RTOS_QEMU_ESP32})
    add_test(NAME esp32s3_selftest_qemu
             COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_selftest>/esp32s3_selftest.flash.bin
                     --platform esp32s3 --exe ${RTOS_QEMU_ESP32})
    # the USB OTG device (dwc2/usb_device.hpp) against the scripted host of the QEMU model:
    # enumeration, SET_CONFIGURATION, a CDC-ACM echo of two packets
    add_test(NAME esp32s3_usb_qemu
             COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_usb_echo_qemu>/esp32s3_usb_echo_qemu.flash.bin
                     --platform esp32s3 --exe ${RTOS_QEMU_ESP32} --result "USB RESULT" --timeout 60)
    # the USB console and network (usb_net.cpp) against the model's composite-device script: the
    # console's help over CDC-ACM, an ARP request and its reply over CDC-NCM
    add_test(NAME esp32s3_usb_net_qemu
             COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_usb_net>/esp32s3_usb_net.flash.bin
                     --platform esp32s3 --exe ${RTOS_QEMU_ESP32} --result "USB RESULT" --timeout 90)
    # USB-Serial-JTAG: run.py is the host on the model's serial port, the echo steps of
    # tools/usb_echo_check.py (79 bytes, a full 64-byte packet, 4000 bytes)
    add_test(NAME esp32s3_usj_qemu
             COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_usj_echo_qemu>/esp32s3_usj_echo_qemu.flash.bin
                     --platform esp32s3 --exe ${RTOS_QEMU_ESP32} --usj-echo --result "USJ ECHO RESULT" --timeout 90)
    # 1-Wire on the RMT: the bus model checks every pulse against the DS18B20's limits
    add_test(NAME esp32s3_onewire_qemu
             COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_onewire>/esp32s3_onewire.flash.bin
                     --platform esp32s3 --exe ${RTOS_QEMU_ESP32} --onewire 4 --result "ONEWIRE RESULT" --timeout 90)
    add_test(NAME esp32s3_spi_dma_qemu
             COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_spi_dma>/esp32s3_spi_dma.flash.bin
                     --platform esp32s3 --exe ${RTOS_QEMU_ESP32} --result "SPI DMA RESULT" --timeout 90)
endif()

# ---- Wi-Fi bring-up (stage 4): needs the ESP-IDF libraries (RTOS_ESP_IDF) -------------------
if(TARGET rtos_esp32s3_wifi)
    rtos_add_firmware(esp32s3_wifi_init SOURCES wifi_init.cpp LIBRARIES rtos_esp32s3_wifi
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
    # the same with the station started and a scan: for the board (QEMU has no radio)
    rtos_add_firmware(esp32s3_wifi_scan SOURCES wifi_init.cpp LIBRARIES rtos_esp32s3_wifi
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
    target_compile_definitions(esp32s3_wifi_scan PRIVATE RTOS_WIFI_SCAN=1)
    # register probe for replacing the libraries (docs/esp32s3-wifi-open.md, phase 0): register
    # dumps, interrupt status, TX/RX descriptors; on the board, and in QEMU without a radio
    rtos_add_firmware(esp32s3_wifi_probe SOURCES wifi_probe.cpp LIBRARIES rtos_esp32s3_wifi
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
    # phase 1: the libraries start the radio, rto5s's own driver sends and receives
    rtos_add_firmware(esp32s3_wifi_datapath SOURCES wifi_datapath.cpp LIBRARIES rtos_esp32s3_wifi
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
    # phase 2: a scan of the own upper MAC (include/rtos/wifi) on the own data path
    rtos_add_firmware(esp32s3_wifi_own_scan SOURCES wifi_own_scan.cpp LIBRARIES rtos_esp32s3_wifi
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
    # phase 3: the radio without the MAC libraries (own MAC set-up, libphy only)
    rtos_add_firmware(esp32s3_wifi_radio SOURCES wifi_radio.cpp LIBRARIES rtos_esp32s3_wifi_radio rtos_wifi
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
    # phase 4: the own PHY functions that only compute, against libphy's on random inputs
    rtos_add_firmware(esp32s3_wifi_phy_diff SOURCES wifi_phy_diff.cpp LIBRARIES rtos_esp32s3_phy_ref rtos_wifi
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
    # the board calibration of the board profile (docs/build-pipeline.md): a RAM image, the builder
    # loads it with esptool load-ram (CalibrateBoard) and stores its output in the board archive
    rtos_add_firmware(esp32s3_phy_cal SOURCES phy_cal.cpp LIBRARIES rtos_esp32s3_wifi_radio
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_RAM_LINKER_SCRIPT})
    # ... and with test board profiles from the QEMU calibration (tests/esp32s3_profile; the
    # target's own include path comes before the library's profile): the emulator's chip (the
    # PHY starts from the data) and another chip (it calibrates)
    foreach(profile own foreign)
        rtos_add_firmware(esp32s3_phy_cal_${profile} SOURCES phy_cal.cpp LIBRARIES rtos_esp32s3_wifi_radio
                          LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_RAM_LINKER_SCRIPT})
        target_include_directories(esp32s3_phy_cal_${profile} PRIVATE ${PROJECT_SOURCE_DIR}/tests/esp32s3_profile/${profile})
    endforeach()
    # ... and with Espressif's libphy unchanged: the reference of the phase-4 trace check
    rtos_add_firmware(esp32s3_wifi_radio_libphy SOURCES wifi_radio.cpp LIBRARIES rtos_esp32s3_wifi_radio_libphy rtos_wifi
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
    # ... and a WPA2 connection to an access point of the bench: only with the network given as
    # cache variables of the build tree (never in the repository)
    set(RTOS_WIFI_SSID "" CACHE STRING "ESP32-S3 board test: SSID for esp32s3_wifi_connect")
    set(RTOS_WIFI_PASSWORD "" CACHE STRING "ESP32-S3 board test: WPA2 passphrase")
    set(RTOS_WIFI_SERVE_MS 30000 CACHE STRING "esp32s3_wifi_connect: how long the stack serves (ping) after DHCP")
    # SSID and passphrase as a header in the build tree (wifi_bench/wifi_bench.h): a definition on
    # the command line breaks at a space in either
    set(bench_ssid "${RTOS_WIFI_SSID}")
    set(bench_password "${RTOS_WIFI_PASSWORD}")
    foreach(v bench_ssid bench_password)
        string(REPLACE "\\" "\\\\" ${v} "${${v}}")
        string(REPLACE "\"" "\\\"" ${v} "${${v}}")
    endforeach()
    file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/wifi_bench/wifi_bench.h
         CONTENT "#define RTOS_WIFI_SSID \"${bench_ssid}\"\n#define RTOS_WIFI_PASSWORD \"${bench_password}\"\n")
    set(RTOS_WIFI_BENCH_HEADER ${CMAKE_CURRENT_BINARY_DIR}/wifi_bench/wifi_bench.h)
    if(RTOS_WIFI_SSID)
        rtos_add_firmware(esp32s3_wifi_connect SOURCES wifi_init.cpp LIBRARIES rtos_esp32s3_wifi
                          LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
        target_compile_definitions(esp32s3_wifi_connect PRIVATE RTOS_WIFI_SCAN=1 RTOS_WIFI_SERVE_MS=${RTOS_WIFI_SERVE_MS})
        target_compile_options(esp32s3_wifi_connect PRIVATE -include ${RTOS_WIFI_BENCH_HEADER})
        # phase 2: joining that access point with the own upper MAC (board only)
        rtos_add_firmware(esp32s3_wifi_join SOURCES wifi_join.cpp LIBRARIES rtos_esp32s3_wifi rtos_wifi
                          LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
        target_include_directories(esp32s3_wifi_join PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/wifi_bench)
        # IP over the own upper MAC: the station as the stack's driver, DHCP, ping (board only)
        rtos_add_firmware(esp32s3_wifi_net SOURCES wifi_net.cpp LIBRARIES rtos_esp32s3_wifi_radio rtos_wifi
                          LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
        target_include_directories(esp32s3_wifi_net PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/wifi_bench)
        target_compile_definitions(esp32s3_wifi_net PRIVATE RTOS_WIFI_SERVE_MS=${RTOS_WIFI_SERVE_MS})
        rtos_add_firmware(esp32s3_wifi_net_libphy SOURCES wifi_net.cpp LIBRARIES rtos_esp32s3_wifi_radio_libphy rtos_wifi
                          LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
        target_include_directories(esp32s3_wifi_net_libphy PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/wifi_bench)
        target_compile_definitions(esp32s3_wifi_net_libphy PRIVATE RTOS_WIFI_SERVE_MS=${RTOS_WIFI_SERVE_MS})
        # the smallest web device without Espressif's libraries: wifi_net plus HTTPS and a test page
        rtos_add_firmware(esp32s3_wifi_https SOURCES wifi_net.cpp
                          LIBRARIES rtos_esp32s3_wifi_radio rtos_wifi rtos_tls rtos_esp32s3_wolfcrypt esp32s3_web_certs
                          LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
        target_include_directories(esp32s3_wifi_https PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/wifi_bench)
        target_compile_definitions(esp32s3_wifi_https PRIVATE RTOS_WIFI_HTTPS=1 RTOS_WIFI_SERVE_MS=${RTOS_WIFI_SERVE_MS})
    endif()
    # the web device: Wi-Fi, DHCP, mDNS esp32s3.local, HTTPS (built in every tree; without
    # RTOS_WIFI_SSID it reports that and stops). Its certificate (ECDSA P-256, the project CA) lives
    # in the build tree: development keys never go into version control.
    rtos_certificates(esp32s3_web_certs DIR ${CMAKE_BINARY_DIR}/certs-esp32s3 HOST esp32s3.local BOARD)
    rtos_add_firmware(esp32s3_wifi_web SOURCES wifi_web.cpp
                      LIBRARIES rtos_esp32s3_wifi rtos_tls rtos_esp32s3_wolfcrypt esp32s3_web_certs
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT} CONFIG config/wifi_web)
    target_compile_options(esp32s3_wifi_web PRIVATE -include ${RTOS_WIFI_BENCH_HEADER})
    # the same as a weather station: a BME280 on I2C0 (SCL GPIO4, SDA GPIO5), /api/weather, /api/history
    rtos_add_firmware(esp32s3_weather SOURCES wifi_web.cpp
                      LIBRARIES rtos_esp32s3_wifi rtos_tls rtos_esp32s3_wolfcrypt esp32s3_web_certs
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT} CONFIG config/wifi_web)
    target_compile_definitions(esp32s3_weather PRIVATE RTOS_WEATHER=1)
    target_compile_options(esp32s3_weather PRIVATE -include ${RTOS_WIFI_BENCH_HEADER})
    # Wi-Fi reception diagnosis (board): survey of every channel, then one network in focus -
    # reception rates, RX errors, noise, rates, unicast probes both ways. RTOS_WIFI_DIAG_SSID picks
    # the network in focus (else the strongest).
    set(RTOS_WIFI_DIAG_SSID "" CACHE STRING "esp32s3_wifi_diag: the network to focus on (empty: the strongest)")
    # ..._libphy: the same over Espressif's libphy instead of the own PHY (the comparison)
    foreach(variant "" _libphy)
        rtos_add_firmware(esp32s3_wifi_diag${variant} SOURCES wifi_diag.cpp
                          LIBRARIES rtos_esp32s3_wifi_radio${variant} rtos_wifi
                          LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
        if(RTOS_WIFI_DIAG_SSID)
            target_compile_definitions(esp32s3_wifi_diag${variant} PRIVATE "RTOS_WIFI_DIAG_SSID=\"${RTOS_WIFI_DIAG_SSID}\"")
        endif()
    endforeach()
    target_compile_definitions(esp32s3_wifi_diag_libphy PRIVATE RTOS_WIFI_DIAG_LIBPHY=1)
    # demo app: the web manager (apps/esp32s3/webmanager.cpp) - the own upper MAC as station and
    # access point, HTTPS with the web app web/apps/webmanager, Wi-Fi manager, system page, update
    # upload into A/B slots; <name>.slots.bin: with the boot selector, for esptool at 0x0. The
    # certificate also names 192.168.4.1, the address of its access point.
    rtos_certificates(esp32s3_webmanager_certs DIR ${CMAKE_BINARY_DIR}/certs-esp32s3-webmanager
                      HOST esp32s3.local IP 192.168.4.1)
    foreach(target esp32s3_webmanager esp32s3_webmanager_bench)
        rtos_add_firmware(${target} SOURCES webmanager.cpp
                          LIBRARIES rtos_esp32s3_wifi_radio rtos_wifi rtos_tls rtos_esp32s3_wolfcrypt
                                    rtos_esp32s3_spi_flash rtos_update esp32s3_webmanager_certs
                          LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT} CONFIG config/webmanager)
        rtos_generated(${target} web/protocol)
        rtos_generated(${target} web/apps/webmanager EMBED)
        rtos_build_info(${target})  # firmware version and date on the system page
        rtos_esp32s3_slots_image(${target})
    endforeach()
    # role-switch test: access point and station on console command, frames and states on the
    # console (tools/wifi_cycle.py drives it and joins from the PC)
    rtos_add_firmware(esp32s3_wifi_cycle SOURCES wifi_cycle.cpp LIBRARIES rtos_esp32s3_wifi_radio rtos_wifi
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT})
    rtos_generated(esp32s3_wifi_cycle web/protocol)  # DualWifiControl's types come with the web manager's
    # demo app: the on-board I/O (apps/esp32s3/io_demo.cpp) - RGB LED (rtos::led on the RMT), BOOT
    # button, temperature sensor on the web page web/apps/esp32s3_io and over OPC UA (registers/*.cs);
    # the web manager's Wi-Fi, system and update pages. With a board (RTOS_BOARD): its certificates.
    rtos_certificates(esp32s3_io_certs DIR ${CMAKE_BINARY_DIR}/certs-esp32s3-io
                      HOST esp32s3.local IP 192.168.4.1 OPCUA_URI urn:rto5s:esp32s3 BOARD)
    rtos_add_firmware(esp32s3_io SOURCES io_demo.cpp
                      LIBRARIES rtos_esp32s3_wifi_radio rtos_wifi rtos_tls rtos_opcua rtos_esp32s3_wolfcrypt
                                rtos_esp32s3_spi_flash rtos_update esp32s3_io_certs
                      LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT} CONFIG config/io_demo)
    target_include_directories(esp32s3_io PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/wifi_bench)
    rtos_generated(esp32s3_io web/protocol)
    rtos_generated(esp32s3_io web/apps/esp32s3_io EMBED)
    rtos_generated(esp32s3_io apps/esp32s3/registers)
    rtos_build_info(esp32s3_io)
    rtos_esp32s3_slots_image(esp32s3_io)
    # ... with the bench network of the build tree stored at the first start (board test)
    target_compile_definitions(esp32s3_webmanager_bench PRIVATE RTOS_WEBMANAGER_BENCH=1)
    target_include_directories(esp32s3_webmanager_bench PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/wifi_bench)
    if(EXISTS "${RTOS_QEMU_ESP32}")
        add_test(NAME esp32s3_wifi_init_qemu
                 COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_wifi_init>/esp32s3_wifi_init.flash.bin
                         --platform esp32s3 --exe ${RTOS_QEMU_ESP32})
        # the libraries' PHY and MAC start-up, a scan, monitor mode and 20 probe requests in the
        # QEMU radio model (patch 0037: the status bits the start-up waits for, TX into a pcap
        # file, RX of a simulated access point's beacon from one)
        add_test(NAME esp32s3_wifi_beacon_pcap
                 COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tools/wifi_frames.py beacons
                         ${CMAKE_CURRENT_BINARY_DIR}/wifi_beacon.pcap)
        set_tests_properties(esp32s3_wifi_beacon_pcap PROPERTIES FIXTURES_SETUP esp32s3_wifi_frames)
        add_test(NAME esp32s3_wifi_probe_qemu
                 COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_wifi_probe>/esp32s3_wifi_probe.flash.bin
                         --platform esp32s3 --exe ${RTOS_QEMU_ESP32} --timeout 150)
        set_tests_properties(esp32s3_wifi_probe_qemu PROPERTIES
            FIXTURES_REQUIRED esp32s3_wifi_frames
            ENVIRONMENT "ESP32S3_WIFI_RX_PCAP=${CMAKE_CURRENT_BINARY_DIR}/wifi_beacon.pcap;ESP32S3_WIFI_TX_PCAP=${CMAKE_CURRENT_BINARY_DIR}/wifi_probe_tx.pcap")
        # the own data path (datapath.hpp) after the libraries' start-up, against the same model
        add_test(NAME esp32s3_wifi_datapath_qemu
                 COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_wifi_datapath>/esp32s3_wifi_datapath.flash.bin
                         --platform esp32s3 --exe ${RTOS_QEMU_ESP32} --timeout 150)
        set_tests_properties(esp32s3_wifi_datapath_qemu PROPERTIES
            FIXTURES_REQUIRED esp32s3_wifi_frames
            ENVIRONMENT "ESP32S3_WIFI_RX_PCAP=${CMAKE_CURRENT_BINARY_DIR}/wifi_beacon.pcap;ESP32S3_WIFI_TX_PCAP=${CMAKE_CURRENT_BINARY_DIR}/wifi_datapath_tx.pcap")
        # the own scan against the same model
        add_test(NAME esp32s3_wifi_own_scan_qemu
                 COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_wifi_own_scan>/esp32s3_wifi_own_scan.flash.bin
                         --platform esp32s3 --exe ${RTOS_QEMU_ESP32} --timeout 150)
        set_tests_properties(esp32s3_wifi_own_scan_qemu PROPERTIES
            FIXTURES_REQUIRED esp32s3_wifi_frames
            ENVIRONMENT "ESP32S3_WIFI_RX_PCAP=${CMAKE_CURRENT_BINARY_DIR}/wifi_beacon.pcap;ESP32S3_WIFI_TX_PCAP=${CMAKE_CURRENT_BINARY_DIR}/wifi_own_scan_tx.pcap")
        # the radio without the MAC libraries against the same model (with the MAC's reset values
        # measured on the board, among them the stale RX list in MAC 0x088)
        foreach(variant phy_cal phy_cal_own phy_cal_foreign)
            add_test(NAME esp32s3_${variant}_qemu
                     COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_${variant}>/esp32s3_${variant}.flash.bin
                             --platform esp32s3 --exe ${RTOS_QEMU_ESP32} --timeout 120)
        endforeach()
        add_test(NAME esp32s3_wifi_radio_qemu
                 COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_wifi_radio>/esp32s3_wifi_radio.flash.bin
                         --platform esp32s3 --exe ${RTOS_QEMU_ESP32} --timeout 150)
        set_tests_properties(esp32s3_wifi_radio_qemu PROPERTIES
            FIXTURES_REQUIRED esp32s3_wifi_frames
            ENVIRONMENT "ESP32S3_WIFI_RX_PCAP=${CMAKE_CURRENT_BINARY_DIR}/wifi_beacon.pcap;ESP32S3_WIFI_TX_PCAP=${CMAKE_CURRENT_BINARY_DIR}/wifi_radio_tx.pcap")
        # phase 4: the own PHY functions (port/esp32s3/wifi/phy/replaced.txt) access the radio's
        # registers exactly as libphy's (the same reads and writes in the same order); the PHY's
        # register blocks FE2, AGC, NRX and BB start with a pattern instead of zeros and the power
        # detector's SAR results vary (bit 5), so that a different read-modify-write mask or
        # computation shows (FE filled stops libphy's start-up)
        # phase 4: the own computations equal libphy's on random inputs (branches the start-up of
        # the trace check never takes: other init data, regulatory limits, positive digital gains)
        add_test(NAME esp32s3_wifi_phy_diff_qemu
                 COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE_DIR:esp32s3_wifi_phy_diff>/esp32s3_wifi_phy_diff.flash.bin
                         --platform esp32s3 --exe ${RTOS_QEMU_ESP32} --timeout 150)
        # without a board profile only: it compares the start with the full calibration (with a
        # profile's data the PHY state stays equal, but the MAC's register accesses during the scan
        # shift with the shorter start, QEMU 2026-12-15)
        if(RTOS_BOARD STREQUAL "")
            add_test(NAME esp32s3_wifi_phy_trace_qemu
                     COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tools/wifi_phy_trace_check.py
                             $<TARGET_FILE_DIR:esp32s3_wifi_radio_libphy>/esp32s3_wifi_radio_libphy.flash.bin
                             $<TARGET_FILE_DIR:esp32s3_wifi_radio>/esp32s3_wifi_radio.flash.bin
                             ${RTOS_QEMU_ESP32} ${CMAKE_CURRENT_BINARY_DIR}/phy_trace)
            set_tests_properties(esp32s3_wifi_phy_trace_qemu PROPERTIES
                FIXTURES_REQUIRED esp32s3_wifi_frames
                ENVIRONMENT "ESP32S3_WIFI_RX_PCAP=${CMAKE_CURRENT_BINARY_DIR}/wifi_beacon.pcap;ESP32S3_RADIO_FILL=61")
        endif()
    endif()
endif()
