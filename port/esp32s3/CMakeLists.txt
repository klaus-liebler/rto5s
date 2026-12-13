# Chip support ESP32-S3: headers, start-up, linker script, rtos_add_firmware() with the ROM boot image.
set(RTOS_ESP32S3_LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/esp32s3_ram.ld" CACHE FILEPATH
    "linker script of the ESP32-S3 image")
add_library(rtos_esp32s3 INTERFACE)
target_include_directories(rtos_esp32s3 INTERFACE include)
target_link_libraries(rtos_esp32s3 INTERFACE rtos_port_xtensa_lx7)
target_link_options(rtos_esp32s3 INTERFACE -T${RTOS_ESP32S3_LINKER_SCRIPT})
set_property(TARGET rtos_esp32s3 APPEND PROPERTY INTERFACE_LINK_DEPENDS ${RTOS_ESP32S3_LINKER_SCRIPT})

# rtos_esp32s3_entry, rtos_xtensa_fatal, _sbrk, abort: added to every firmware image as objects.
add_library(rtos_esp32s3_startup OBJECT src/startup.cpp)
target_link_libraries(rtos_esp32s3_startup PRIVATE rtos_esp32s3)

# rtos_add_firmware(<name> SOURCES <src>... LIBRARIES <lib>...)
# Builds <name>.elf, its linker map, the boot image <name>.img (tools/esp_image.py: the ROM loads it
# from flash offset 0) and <name>.flash.bin, a whole 16 MB flash with it for QEMU (the reference module: 16 MB flash, 2 MB PSRAM).
function(rtos_add_firmware name)
    cmake_parse_arguments(FW "" "" "SOURCES;LIBRARIES" ${ARGN})
    add_executable(${name} ${FW_SOURCES} $<TARGET_OBJECTS:rtos_esp32s3_startup> $<TARGET_OBJECTS:rtos_xtensa_lx7_vectors>)
    target_link_libraries(${name} PRIVATE rtos_esp32s3 ${FW_LIBRARIES})
    target_link_options(${name} PRIVATE -Wl,-Map=$<TARGET_FILE_DIR:${name}>/${name}.map)
    set_target_properties(${name} PROPERTIES SUFFIX .elf)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(image_tool ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../tools/esp_image.py)
    add_custom_command(TARGET ${name} POST_BUILD
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:${name}>
        COMMAND ${Python3_EXECUTABLE} -I ${image_tool} $<TARGET_FILE:${name}> $<TARGET_FILE_DIR:${name}>/${name}.img
        COMMAND ${Python3_EXECUTABLE} -I ${image_tool} $<TARGET_FILE:${name}> $<TARGET_FILE_DIR:${name}>/${name}.flash.bin --flash 16MB)
endfunction()
