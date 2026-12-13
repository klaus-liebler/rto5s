# Toolchain file: upstream GCC 16 for the ESP32-S3 (Xtensa LX7, windowed ABI, single-precision
# FPU), built by tools/xtensa/build-toolchain.sh with Espressif's core overlay of the chip.
# RTOS_XTENSA_ROOT is set by CMakePresets.json.
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR xtensa)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES RTOS_XTENSA_ROOT RTOS_CHIP)

set(RTOS_CHIP "esp32s3" CACHE STRING "Chip of this build tree")
set_property(CACHE RTOS_CHIP PROPERTY STRINGS esp32s3)
if(NOT RTOS_CHIP STREQUAL "esp32s3")
    message(FATAL_ERROR "cmake/xtensa-esp32s3.cmake builds for RTOS_CHIP esp32s3 only (is '${RTOS_CHIP}')")
endif()

set(RTOS_XTENSA_ROOT "C:/opt/gcc16-xtensa-esp32s3" CACHE PATH "Installation of the xtensa-esp32s3-elf toolchain")
set(T "${RTOS_XTENSA_ROOT}/bin/xtensa-esp32s3-elf")
set(CMAKE_C_COMPILER "${T}-gcc.exe")
set(CMAKE_CXX_COMPILER "${T}-g++.exe")
set(CMAKE_ASM_COMPILER "${T}-gcc.exe")
set(CMAKE_OBJCOPY "${T}-objcopy.exe")
set(CMAKE_OBJDUMP "${T}-objdump.exe")
set(CMAKE_NM "${T}-nm.exe")
set(CMAKE_SIZE "${T}-size.exe")

# -mlongcalls: calls through a register (CALLX), the direct CALL reaches only +-512 KB - too short
# between IRAM (0x4037xxxx) and code in flash (0x42xxxxxx). The assembler relaxes them back where
# the target is near.
set(RTOS_CPU_FLAGS "-mlongcalls")
set(CMAKE_C_FLAGS_INIT "${RTOS_CPU_FLAGS} -g3 -ffunction-sections -fdata-sections")
set(CMAKE_CXX_FLAGS_INIT
    "${RTOS_CPU_FLAGS} -g3 -ffunction-sections -fdata-sections -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit")
set(CMAKE_ASM_FLAGS_INIT "${RTOS_CPU_FLAGS} -g")
# Upstream GCC's generic xtensa-*-elf LIB_SPEC links the Xtensa simulator's -lsim -lhandlers-sim
# -lhal, which a bare-metal newlib build does not have (Espressif's fork patches the spec). So no
# default libraries, and the ones the firmware uses are named here.
set(CMAKE_EXE_LINKER_FLAGS_INIT "${RTOS_CPU_FLAGS} -nostartfiles -nostdlib -Wl,--gc-sections -Wl,--no-warn-rwx-segments")
set(CMAKE_C_STANDARD_LIBRARIES "-Wl,--start-group -lc -lm -lgcc -Wl,--end-group")
set(CMAKE_CXX_STANDARD_LIBRARIES "-Wl,--start-group -lstdc++ -lc -lm -lgcc -Wl,--end-group")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
