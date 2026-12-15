# Chip support ESP32-S3: headers, start-up, linker script, rtos_add_firmware() with the ROM boot image.
set(RTOS_ESP32S3_LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/esp32s3.ld" CACHE FILEPATH
    "linker script of the ESP32-S3 image")
set(RTOS_ESP32S3_RAM_LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/esp32s3_ram.ld" CACHE FILEPATH
    "linker script of a RAM-only ESP32-S3 image (esptool load-ram)")
add_library(rtos_esp32s3 INTERFACE)
target_include_directories(rtos_esp32s3 INTERFACE include)
target_link_libraries(rtos_esp32s3 INTERFACE rtos_port_xtensa_lx7 rtos_port_dwc2)

# rtos_esp32s3_entry, rtos_xtensa_fatal, _sbrk, abort: added to every firmware image as objects.
add_library(rtos_esp32s3_startup OBJECT src/startup.cpp)
target_link_libraries(rtos_esp32s3_startup PRIVATE rtos_esp32s3)

# SPI flash for data (spi_flash.hpp): the function that runs with the caches suspended, in IRAM.
add_library(rtos_esp32s3_spi_flash STATIC src/spi_flash.cpp)
target_link_libraries(rtos_esp32s3_spi_flash PUBLIC rtos_esp32s3)

# wolfCrypt on the SHA and AES units (wolfcrypt_accel.hpp). wolfSSL's settings.h warns (#warning)
# on Xtensa about its small Curve25519 code: not this file's concern.
add_library(rtos_esp32s3_wolfcrypt STATIC src/wolfcrypt_accel.cpp)
target_link_libraries(rtos_esp32s3_wolfcrypt PUBLIC rtos_esp32s3 rtos_wolfssl)
target_compile_options(rtos_esp32s3_wolfcrypt PRIVATE -Wno-cpp)

# PSRAM (psram.hpp): the bring-up that runs with the caches suspended, in IRAM.
add_library(rtos_esp32s3_psram STATIC src/psram.cpp)
target_link_libraries(rtos_esp32s3_psram PUBLIC rtos_esp32s3)

# rtos_add_firmware(<name> SOURCES <src>... LIBRARIES <lib>... [RAM] [LINKER_SCRIPT <file>])
# LINKER_SCRIPT: default RTOS_ESP32S3_LINKER_SCRIPT; Wi-Fi firmware: RTOS_ESP32S3_WIFI_LINKER_SCRIPT.
# RAM: everything in SRAM (RTOS_ESP32S3_RAM_LINKER_SCRIPT); <name>.img then runs without flashing,
# `esptool --no-stub load-ram <name>.img` (and from flash like any other image).
# Builds <name>.elf, its linker map, the boot image <name>.img (tools/esp_image.py: the ROM loads it
# from flash offset 0) and <name>.flash.bin, a whole 16 MB flash with it for QEMU (the reference module: 16 MB flash, 2 MB PSRAM).
function(rtos_add_firmware name)
    cmake_parse_arguments(FW "RAM" "LINKER_SCRIPT;CONFIG" "SOURCES;LIBRARIES" ${ARGN})
    if(FW_RAM)
        set(FW_LINKER_SCRIPT ${RTOS_ESP32S3_RAM_LINKER_SCRIPT})
    elseif(NOT FW_LINKER_SCRIPT)
        set(FW_LINKER_SCRIPT ${RTOS_ESP32S3_LINKER_SCRIPT})
    endif()
    add_executable(${name} ${FW_SOURCES} $<TARGET_OBJECTS:rtos_esp32s3_startup> $<TARGET_OBJECTS:rtos_xtensa_lx7_vectors>)
    target_link_libraries(${name} PRIVATE rtos_esp32s3 ${FW_LIBRARIES})
    if(FW_CONFIG)  # <dir>/rto5s_config.hpp: the program's configuration (rtos/app_config.hpp)
        rtos_app_config(${name} ${FW_CONFIG})
    endif()
    target_link_options(${name} PRIVATE -T${FW_LINKER_SCRIPT})
    # program headers exactly at their sections: with ld's default 4 KB page alignment a segment
    # may start up to a page before its first section, and the ROM loads those bytes too - in SRAM1
    # that seen through the other bus is the end of the code (tools/esp_image.py checks for overlap)
    target_link_options(${name} PRIVATE -Wl,-z,max-page-size=16 -Wl,-z,common-page-size=16)
    set_property(TARGET ${name} APPEND PROPERTY LINK_DEPENDS ${FW_LINKER_SCRIPT})
    target_link_options(${name} PRIVATE -Wl,-Map=$<TARGET_FILE_DIR:${name}>/${name}.map)
    set_target_properties(${name} PROPERTIES SUFFIX .elf)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(image_tool ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../tools/esp_image.py)
    add_custom_command(TARGET ${name} POST_BUILD
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:${name}>
        COMMAND ${Python3_EXECUTABLE} -I ${image_tool} $<TARGET_FILE:${name}> $<TARGET_FILE_DIR:${name}>/${name}.img
        COMMAND ${Python3_EXECUTABLE} -I ${image_tool} $<TARGET_FILE:${name}> $<TARGET_FILE_DIR:${name}>/${name}.flash.bin --flash 16MB)
endfunction()

# ---- ULP-RISC-V programs (rtos/port/esp32s3/ulp.hpp) -----------------------------------------
# The coprocessor's programs are C, built with GCC 16 for riscv32-unknown-elf (tools/riscv/
# build-toolchain.sh, RTOS_RISCV_ROOT in the esp32s3 preset), RV32IM without the C extension: the
# QEMU model's interpreter runs RV32IM (emulation/qemu-esp32/patches/0032). No C library and no
# libgcc: what the program needs beyond RV32IM fails to link.
#   rtos_esp32s3_ulp_program(<name> SOURCES <file.c>...)
# builds <name>.ulp.elf and an INTERFACE library <name> with the generated header
# rtos_ulp_<name>.hpp (tools/ulp_embed.py: namespace rtos_ulp::<name>, the image and the addresses
# of its global variables). Link a firmware against <name> to use it.
set(RTOS_RISCV_ROOT "" CACHE PATH "GCC 16 for riscv32-unknown-elf (the ULP-RISC-V's programs)")
function(rtos_esp32s3_ulp_program name)
    cmake_parse_arguments(ULP "" "" "SOURCES" ${ARGN})
    set(cc ${RTOS_RISCV_ROOT}/bin/riscv32-unknown-elf-gcc${CMAKE_HOST_EXECUTABLE_SUFFIX})
    set(objcopy ${RTOS_RISCV_ROOT}/bin/riscv32-unknown-elf-objcopy${CMAKE_HOST_EXECUTABLE_SUFFIX})
    if(NOT EXISTS ${cc})
        message(FATAL_ERROR "ULP program ${name}: no ${cc} (RTOS_RISCV_ROOT; build it with tools/riscv/build-toolchain.sh)")
    endif()
    set(dir ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ulp)
    set(out ${CMAKE_CURRENT_BINARY_DIR}/${name})
    set(sources)
    foreach(src ${ULP_SOURCES})
        list(APPEND sources ${CMAKE_CURRENT_SOURCE_DIR}/${src})
    endforeach()
    list(APPEND sources ${dir}/start.S ${dir}/runtime.c)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    # --no-warn-rwx-segments: code, data and stack share the 4 KB of RTC slow memory, one segment
    add_custom_command(OUTPUT ${out}/rtos_ulp_${name}.hpp ${out}/${name}.ulp.elf
        COMMAND ${CMAKE_COMMAND} -E make_directory ${out}
        COMMAND ${cc} -march=rv32im_zicsr -mabi=ilp32 -Os -std=c23 -Wall -Wextra -Werror -ffreestanding
                -nostdlib -ffunction-sections -fdata-sections -I${dir}/include -T${dir}/ulp.ld
                -Wl,--gc-sections -Wl,--no-warn-rwx-segments -Wl,-Map=${out}/${name}.ulp.map -o ${out}/${name}.ulp.elf ${sources}
        COMMAND ${objcopy} -O binary ${out}/${name}.ulp.elf ${out}/${name}.ulp.bin
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../tools/ulp_embed.py
                ${out}/${name}.ulp.elf ${out}/${name}.ulp.bin ${out}/rtos_ulp_${name}.hpp ${name}
        DEPENDS ${sources} ${dir}/ulp.ld ${dir}/include/rtos_ulp.h ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../tools/ulp_embed.py
        COMMENT "ULP-RISC-V program ${name}")
    add_custom_target(${name}_build DEPENDS ${out}/rtos_ulp_${name}.hpp)
    add_library(${name} INTERFACE)
    target_include_directories(${name} INTERFACE ${out})
    add_dependencies(${name} ${name}_build)
endfunction()

# ---- Wi-Fi (docs/esp32s3.md, stage 4): Espressif's Wi-Fi libraries on the rto5s adapter ---------
# The libraries (binary, Apache-2.0) and the ROM's linker script come from an ESP-IDF checkout:
# RTOS_ESP_IDF (preset esp32s3). Without it there is no rtos_esp32s3_wifi.
set(RTOS_ESP_IDF "" CACHE PATH "ESP-IDF checkout (v6.0) with the ESP32-S3 Wi-Fi libraries")
if(RTOS_ESP_IDF)
    set(idf ${RTOS_ESP_IDF}/components)
    # The ROM's function addresses, the libraries call many of them (net80211/pp functions in ROM),
    # appended to the chip's linker script: ONE script per link. Workaround (CLAUDE.md): GNU ld 2.47
    # on Windows hosts stops with "linker script file ... appears multiple times" as soon as a -T
    # script and a second script take part (ldfile.c compares inode numbers, which are 0 there).
    # Remove when two scripts link (the check in CLAUDE.md's table).
    set(RTOS_ESP32S3_WIFI_LINKER_SCRIPT ${CMAKE_CURRENT_BINARY_DIR}/esp32s3_wifi.ld)
    set(RTOS_ESP32S3_WIFI_LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT} PARENT_SCOPE)
    file(READ ${RTOS_ESP32S3_LINKER_SCRIPT} chip_script)
    file(READ ${idf}/esp_rom/esp32s3/ld/esp32s3.rom.ld rom_symbols)
    file(WRITE ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT}.tmp
         "/* GENERATED: ${RTOS_ESP32S3_LINKER_SCRIPT}\n   + ESP-IDF esp_rom/esp32s3/ld/esp32s3.rom.ld */\n${chip_script}\n${rom_symbols}")
    file(COPY_FILE ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT}.tmp ${RTOS_ESP32S3_WIFI_LINKER_SCRIPT} ONLY_IF_DIFFERENT)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${RTOS_ESP32S3_LINKER_SCRIPT}
                 ${idf}/esp_rom/esp32s3/ld/esp32s3.rom.ld)
    # ... and the same for a RAM-only image (esptool load-ram): the board calibration esp32s3_phy_cal
    set(RTOS_ESP32S3_WIFI_RAM_LINKER_SCRIPT ${CMAKE_CURRENT_BINARY_DIR}/esp32s3_wifi_ram.ld)
    set(RTOS_ESP32S3_WIFI_RAM_LINKER_SCRIPT ${RTOS_ESP32S3_WIFI_RAM_LINKER_SCRIPT} PARENT_SCOPE)
    file(READ ${RTOS_ESP32S3_RAM_LINKER_SCRIPT} ram_script)
    file(WRITE ${RTOS_ESP32S3_WIFI_RAM_LINKER_SCRIPT}.tmp
         "/* GENERATED: ${RTOS_ESP32S3_RAM_LINKER_SCRIPT}\n   + ESP-IDF esp_rom/esp32s3/ld/esp32s3.rom.ld */\n${ram_script}\n${rom_symbols}")
    file(COPY_FILE ${RTOS_ESP32S3_WIFI_RAM_LINKER_SCRIPT}.tmp ${RTOS_ESP32S3_WIFI_RAM_LINKER_SCRIPT} ONLY_IF_DIFFERENT)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${RTOS_ESP32S3_RAM_LINKER_SCRIPT})
    # The radio without the MAC libraries (docs/esp32s3-wifi-open.md, phase 3): the adapter, its
    # stubs and the own PHY (phase 4: no libphy). No heap: without libnet80211/libpp nothing
    # allocates, and without the wraps free() stays newlib's (libstdc++'s operator delete would
    # otherwise keep the libraries' heap in the image).
    add_library(rtos_esp32s3_wifi_radio STATIC wifi/src/stubs.cpp wifi/src/regulatory.cpp)
    target_include_directories(rtos_esp32s3_wifi_radio PUBLIC wifi/include)
    rtos_board_profile(rtos_esp32s3_wifi_radio)  # PHY calibration data of RTOS_BOARD (adapter.hpp)
    target_link_libraries(rtos_esp32s3_wifi_radio PUBLIC rtos_esp32s3)
    # Phase 4: the PHY is rto5s's own code (wifi/src/phy_*.cpp; wifi/phy/replaced.txt lists the
    # libphy functions and data it replaces). Espressif's libphy is linked only by the
    # references below (trace check, differential test, board A/B).
    add_library(rtos_esp32s3_phy OBJECT wifi/src/phy_feature.cpp wifi/src/phy_rf.cpp
                wifi/src/phy_reg.cpp wifi/src/phy_channel.cpp
                wifi/src/phy_init.cpp wifi/src/phy_gain.cpp
                wifi/src/phy_pwdet.cpp wifi/src/phy_tx_cal.cpp
                wifi/src/phy_rx_cal.cpp wifi/src/phy_pwctrl.cpp wifi/src/phy_tsens.cpp
                wifi/src/phy_tx_gain.cpp wifi/src/phy_rfpll.cpp wifi/src/phy_hw_freq.cpp
                wifi/src/phy_i2c.cpp wifi/src/phy_track.cpp
                wifi/src/phy_reg.cpp wifi/src/phy_api.cpp
    wifi/src/phy_storage.cpp wifi/src/phy_pbus.cpp wifi/src/phy_analog_cal.cpp)
    target_link_libraries(rtos_esp32s3_phy PRIVATE rtos_esp32s3)
    target_include_directories(rtos_esp32s3_phy PRIVATE wifi/include)
    target_sources(rtos_esp32s3_wifi_radio INTERFACE $<TARGET_OBJECTS:rtos_esp32s3_phy>)
    target_link_libraries(rtos_esp32s3_wifi_radio INTERFACE $<TARGET_FILE:rtos_esp32s3_wifi_radio>)
    # The phase-4 differential test (apps/esp32s3/wifi_phy_diff.cpp): libphy's object files of
    # the compared functions once more, their functions renamed to ref_<name> (wifi/phy/diff_ref.txt),
    # their data weak (wifi/phy/diff_weak.txt: they use the own instances).
    set(phy_diff_objects phy_tx_gain.o phy_init.o phy_analog_cal.o phy_rx_cal.o)
    set(phy_diff_dir ${CMAKE_CURRENT_BINARY_DIR}/phy/diff)
    set(phy_diff_outputs)
    foreach(object IN LISTS phy_diff_objects)
        list(APPEND phy_diff_outputs ${phy_diff_dir}/ref_${object})
        add_custom_command(OUTPUT ${phy_diff_dir}/ref_${object}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${phy_diff_dir}
            COMMAND ${CMAKE_AR} x ${idf}/esp_phy/lib/esp32s3/libphy.a ${object} --output ${phy_diff_dir}
            COMMAND ${CMAKE_OBJCOPY} --redefine-syms=${CMAKE_CURRENT_SOURCE_DIR}/wifi/phy/diff_ref.txt
                    --weaken-symbols=${CMAKE_CURRENT_SOURCE_DIR}/wifi/phy/diff_weak.txt
                    ${phy_diff_dir}/${object} ${phy_diff_dir}/ref_${object}
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/wifi/phy/diff_ref.txt ${CMAKE_CURRENT_SOURCE_DIR}/wifi/phy/diff_weak.txt
                    ${idf}/esp_phy/lib/esp32s3/libphy.a
            COMMENT "libphy's ${object} with its functions as ref_<name>")
    endforeach()
    add_custom_target(rtos_esp32s3_phy_diff_objects DEPENDS ${phy_diff_outputs})
    add_library(rtos_esp32s3_phy_ref INTERFACE)
    add_dependencies(rtos_esp32s3_phy_ref rtos_esp32s3_phy_diff_objects)
    target_link_libraries(rtos_esp32s3_phy_ref INTERFACE ${phy_diff_outputs} rtos_esp32s3_wifi_radio)
    # The same with Espressif's libphy unchanged: the reference of the phase-4 trace check.
    add_library(rtos_esp32s3_wifi_radio_libphy STATIC wifi/src/stubs.cpp wifi/src/regulatory.cpp)
    target_include_directories(rtos_esp32s3_wifi_radio_libphy PUBLIC wifi/include)
    rtos_board_profile(rtos_esp32s3_wifi_radio_libphy)
    target_link_libraries(rtos_esp32s3_wifi_radio_libphy PUBLIC rtos_esp32s3)
    target_link_libraries(rtos_esp32s3_wifi_radio_libphy INTERFACE -Wl,--start-group
                          ${idf}/esp_phy/lib/esp32s3/libphy.a $<TARGET_FILE:rtos_esp32s3_wifi_radio_libphy>
                          -Wl,--end-group)
    # Espressif's whole Wi-Fi stack on the adapter.
    add_library(rtos_esp32s3_wifi INTERFACE)
    target_link_libraries(rtos_esp32s3_wifi INTERFACE rtos_esp32s3_wifi_radio)
    target_link_directories(rtos_esp32s3_wifi INTERFACE ${idf}/esp_wifi/lib/esp32s3 ${idf}/esp_coex/lib/esp32s3)
    # After the objects, in one group: the libraries and the adapter's stubs refer to each other.
    target_link_libraries(rtos_esp32s3_wifi INTERFACE -Wl,--start-group net80211 pp core coexist
                          $<TARGET_FILE:rtos_esp32s3_wifi_radio> $<TARGET_FILE:rtos_esp32s3_wpa_supplicant>
                          -Wl,--end-group)
    # the heap functions of the libraries and the supplicant: the adapter's heap (stubs.cpp,
    # supplicant_os.cpp); newlib's own allocations (printf) keep its always empty heap
    target_link_options(rtos_esp32s3_wifi INTERFACE -Wl,--wrap=free -Wl,--wrap=malloc -Wl,--wrap=calloc
                        -Wl,--wrap=realloc)

    # ESP-IDF's WPA supplicant (BSD, components/wpa_supplicant), compiled as it is for the
    # configuration of wifi/supplicant/compat/sdkconfig.h: station, WPA/WPA2-Personal with PMF,
    # hostap's internal crypto. Its OS: the Wi-Fi OS table, supplicant_os.cpp, the compat headers.
    set(wpa ${idf}/wpa_supplicant)
    set(wpa_sources
        port/eloop.c
        src/common/wpa_common.c src/common/ieee802_11_common.c
        src/utils/bitfield.c src/utils/common.c src/utils/wpabuf.c src/utils/wpa_debug.c
        src/rsn_supp/wpa.c src/rsn_supp/wpa_ie.c src/rsn_supp/pmksa_cache.c
        src/crypto/sha256-kdf.c src/crypto/sha256-prf.c src/crypto/sha1-prf.c src/crypto/crypto_ops.c
        src/crypto/ccmp.c src/crypto/rc4.c src/crypto/aes-ctr.c src/crypto/aes-cbc.c src/crypto/aes-ccm.c
        src/crypto/aes-internal-dec.c src/crypto/aes-internal-enc.c src/crypto/aes-internal.c
        src/crypto/aes-omac1.c src/crypto/aes-unwrap.c src/crypto/aes-wrap.c src/crypto/crypto_internal.c
        src/crypto/md5-internal.c src/crypto/md5.c src/crypto/sha1-internal.c src/crypto/sha1-pbkdf2.c
        src/crypto/sha1.c src/crypto/sha256-internal.c src/crypto/sha256.c
        esp_supplicant/src/esp_wpa_main.c esp_supplicant/src/esp_wpas_glue.c esp_supplicant/src/esp_common.c
        esp_supplicant/src/esp_wpa3.c esp_supplicant/src/esp_owe.c)
    list(TRANSFORM wpa_sources PREPEND ${wpa}/)
    add_library(rtos_esp32s3_wpa_supplicant STATIC ${wpa_sources} wifi/src/supplicant_os.cpp)
    target_include_directories(rtos_esp32s3_wpa_supplicant PRIVATE wifi/include
        wifi/supplicant/compat ${wpa}/include ${wpa}/port/include ${wpa}/esp_supplicant/include ${wpa}/src
        ${wpa}/src/utils ${wpa}/esp_supplicant/src ${wpa}/src/crypto ${wpa}/esp_supplicant/include/esp_private
        ${idf}/esp_wifi/include ${idf}/esp_wifi/include/local ${idf}/esp_wifi/wifi_apps/roaming_app/include
        ${idf}/esp_event/include ${idf}/esp_common/include ${idf}/esp_system/include ${idf}/esp_hw_support/include
        ${idf}/soc/esp32s3/include ${idf}/soc/esp32s3/register ${idf}/esp_rom/include
        ${idf}/esp_rom/esp32s3/include ${idf}/esp_rom/esp32s3/include/esp32s3 ${idf}/log/include
        ${idf}/esp_timer/include ${idf}/esp_netif/include)
    target_compile_definitions(rtos_esp32s3_wpa_supplicant PRIVATE ESP_PLATFORM __ets__ ESP_SUPPLICANT
        ESPRESSIF_USE CONFIG_ECC CONFIG_IEEE80211W CONFIG_SHA256 CONFIG_NO_RADIUS CONFIG_CRYPTO_INTERNAL
        IEEE8021X_EAPOL)
    # third-party C as ESP-IDF builds it (C17)
    set_source_files_properties(${wpa_sources} PROPERTIES COMPILE_OPTIONS "-std=gnu17;-Wno-strict-aliasing")
    target_link_libraries(rtos_esp32s3_wpa_supplicant PRIVATE rtos_esp32s3)
    add_dependencies(rtos_esp32s3_wifi rtos_esp32s3_wpa_supplicant)
endif()
