# Chip support ESP32-S3: headers, start-up, linker script, rtos_add_firmware() with the ROM boot image.
set(RTOS_ESP32S3_LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/esp32s3.ld" CACHE FILEPATH
    "linker script of the ESP32-S3 image")
add_library(rtos_esp32s3 INTERFACE)
target_include_directories(rtos_esp32s3 INTERFACE include)
target_link_libraries(rtos_esp32s3 INTERFACE rtos_port_xtensa_lx7)

# rtos_esp32s3_entry, rtos_xtensa_fatal, _sbrk, abort: added to every firmware image as objects.
add_library(rtos_esp32s3_startup OBJECT src/startup.cpp)
target_link_libraries(rtos_esp32s3_startup PRIVATE rtos_esp32s3)

# rtos_add_firmware(<name> SOURCES <src>... LIBRARIES <lib>... [LINKER_SCRIPT <file>])
# LINKER_SCRIPT: default RTOS_ESP32S3_LINKER_SCRIPT; Wi-Fi firmware: RTOS_ESP32S3_WIFI_LINKER_SCRIPT.
# Builds <name>.elf, its linker map, the boot image <name>.img (tools/esp_image.py: the ROM loads it
# from flash offset 0) and <name>.flash.bin, a whole 16 MB flash with it for QEMU (the reference module: 16 MB flash, 2 MB PSRAM).
function(rtos_add_firmware name)
    cmake_parse_arguments(FW "" "LINKER_SCRIPT" "SOURCES;LIBRARIES" ${ARGN})
    if(NOT FW_LINKER_SCRIPT)
        set(FW_LINKER_SCRIPT ${RTOS_ESP32S3_LINKER_SCRIPT})
    endif()
    add_executable(${name} ${FW_SOURCES} $<TARGET_OBJECTS:rtos_esp32s3_startup> $<TARGET_OBJECTS:rtos_xtensa_lx7_vectors>)
    target_link_libraries(${name} PRIVATE rtos_esp32s3 ${FW_LIBRARIES})
    target_link_options(${name} PRIVATE -T${FW_LINKER_SCRIPT})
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
    add_library(rtos_esp32s3_wifi STATIC wifi/src/stubs.cpp wifi/src/regulatory.cpp)
    target_include_directories(rtos_esp32s3_wifi PUBLIC wifi/include)
    target_link_libraries(rtos_esp32s3_wifi PUBLIC rtos_esp32s3)
    target_link_directories(rtos_esp32s3_wifi INTERFACE ${idf}/esp_wifi/lib/esp32s3 ${idf}/esp_phy/lib/esp32s3
                            ${idf}/esp_coex/lib/esp32s3)
    # After the objects, in one group: the libraries and the adapter's stubs refer to each other.
    target_link_libraries(rtos_esp32s3_wifi INTERFACE -Wl,--start-group net80211 pp core phy coexist
                          $<TARGET_FILE:rtos_esp32s3_wifi> -Wl,--end-group)
    target_link_options(rtos_esp32s3_wifi INTERFACE -Wl,--wrap=free)  # stubs.cpp
endif()
