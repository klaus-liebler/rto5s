rtos_add_firmware(fcu_demo SOURCES demo/main.cpp LIBRARIES rtos_board_fcu)
rtos_add_firmware(fcu_selftest SOURCES selftest/main.cpp selftest/cortex_m_faults.cpp selftest/fcu/target.cpp LIBRARIES rtos_board_fcu)
target_include_directories(fcu_selftest PRIVATE selftest selftest/fcu)
# the same with link-time optimisation, which drops what only assembly or the C library refers to
# (vector table, system calls, stdout hooks) unless it is marked
rtos_add_firmware(fcu_selftest_lto SOURCES selftest/main.cpp selftest/cortex_m_faults.cpp selftest/fcu/target.cpp
                  LIBRARIES rtos_board_fcu LTO)
target_include_directories(fcu_selftest_lto PRIVATE selftest selftest/fcu)
rtos_add_firmware(fcu_bench SOURCES bench/main.cpp LIBRARIES rtos_board_fcu rtos_tls)
# login cost: PBKDF2 cycles per iteration (docs/security.md), run with emulation/run.py --result "AUTHBENCH RESULT"
rtos_add_firmware(fcu_authbench SOURCES authbench/main.cpp LIBRARIES rtos_board_fcu rtos_tls)
# kernel service latencies (DWT_CYCCNT), run with emulation/run.py --result "KBENCH RESULT"
rtos_add_firmware(fcu_kbench SOURCES kbench/main.cpp LIBRARIES rtos_board_fcu CONFIG kbench/config)
rtos_add_firmware(fcu_stepper SOURCES stepper/main.cpp LIBRARIES rtos_board_fcu)
rtos_add_firmware(fcu_sdcard SOURCES sdcard/main.cpp LIBRARIES rtos_board_fcu)
rtos_add_firmware(fcu_hx711 SOURCES hx711/main.cpp LIBRARIES rtos_board_fcu)
rtos_add_firmware(fcu_i2c SOURCES i2c/main.cpp LIBRARIES rtos_board_fcu)
# the native 1-Wire master: search and DS18B20 on UART5 (the F103 and the ESP32-S3 build it too)
rtos_add_firmware(fcu_onewire SOURCES onewire/main.cpp LIBRARIES rtos_board_fcu)
target_include_directories(fcu_onewire PRIVATE onewire/stm32h563)
# SPI transfers by DMA with the thread asleep, on a looped SPI1 (h743_spi_dma, esp32s3_spi_dma too)
rtos_add_firmware(fcu_spi_dma SOURCES spi_dma/main.cpp LIBRARIES rtos_board_fcu)
target_include_directories(fcu_spi_dma PRIVATE spi_dma/stm32h563)
rtos_add_firmware(fcu_exti SOURCES exti/main.cpp LIBRARIES rtos_board_fcu)
# Ethernet with a W5500 on SPI1: DHCP, ping, HTTP (docs/w5500.md); esp32s3_w5500 is the same demo
rtos_add_firmware(fcu_w5500 SOURCES w5500/main.cpp w5500/stm32h563/target.cpp LIBRARIES rtos_board_fcu CONFIG w5500/stm32h563/config)
target_include_directories(fcu_w5500 PRIVATE w5500/stm32h563)
# SSD1306 on I2C1 (PB8/PB9) with the one-button UI on B1 (PC13): NUCLEO-H563ZI, preset nucleo-h563
rtos_add_firmware(fcu_display_demo SOURCES display_demo/main.cpp LIBRARIES rtos_board_fcu)
target_include_directories(fcu_display_demo PRIVATE display_demo/stm32h563 display_demo ${CMAKE_BINARY_DIR}/generated)
# rtos::fs::FlashFs in the last 256 KB of bank 2: the image must stay below it
rtos_add_firmware(fcu_flashfs SOURCES flashfs/main.cpp LIBRARIES rtos_board_fcu FLASH_DATA_START 0x081C0000)
# the PLC's A/B program slots in the same flash region (docs/plc.md "Program store")
rtos_add_firmware(fcu_plcslots SOURCES plcslots/main.cpp LIBRARIES rtos_board_fcu FLASH_DATA_START 0x081C0000)
# compile check of all chip drivers (instantiated with the FCU's clocks, not linked)
add_library(rtos_drivers_check OBJECT drivers_check.cpp)
target_link_libraries(rtos_drivers_check PRIVATE rtos_board_fcu)

add_subdirectory(net)  # fcu_net and net_renode

# ---- self-test in the emulators (ctest --preset arm) ------------------------------
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(RTOS_RUNNER ${PROJECT_SOURCE_DIR}/emulation/run.py)
if(EXISTS "${RTOS_QEMU}")
    add_test(NAME selftest_qemu
             COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE:fcu_selftest> --exe ${RTOS_QEMU})
    add_test(NAME selftest_lto_qemu
             COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE:fcu_selftest_lto> --exe ${RTOS_QEMU})
endif()
if(EXISTS "${RTOS_RENODE}")
    # parallel starts of Renode (emulation/renode_process.py)
    add_test(NAME renode_start
             COMMAND Python3::Interpreter -I ${PROJECT_SOURCE_DIR}/emulation/renode_start_test.py
                     $<TARGET_FILE:fcu_selftest> --exe ${RTOS_RENODE})
    # Renode does not enforce the ARMv8-M stack limit registers (PSPLIM).
    add_test(NAME selftest_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:fcu_selftest> --exe ${RTOS_RENODE}
                     --allow-unsupported "stack limit")
    # Sigmoid stepper ramp measured on the STEP pin (virtual time of every edge).
    add_test(NAME stepper_renode
             COMMAND Python3::Interpreter -I ${PROJECT_SOURCE_DIR}/emulation/stepper_test.py
                     $<TARGET_FILE:fcu_stepper> --exe ${RTOS_RENODE})
    set_tests_properties(stepper_renode PROPERTIES TIMEOUT 600)
    # SD card: driver and protocol against the SDMMC + card model (SDHC and SDSC images).
    add_test(NAME sdcard_renode
             COMMAND Python3::Interpreter -I ${PROJECT_SOURCE_DIR}/emulation/sdcard_test.py
                     $<TARGET_FILE:fcu_sdcard> --exe ${RTOS_RENODE})
    set_tests_properties(sdcard_renode PROPERTIES TIMEOUT 180)
    # FlashFs in the internal flash against the flash interface model (unlock, sector erase).
    add_test(NAME flashfs_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:fcu_flashfs> --exe ${RTOS_RENODE}
                     --result "FLASHFS RESULT")
    set_tests_properties(flashfs_renode PROPERTIES TIMEOUT 120)
    # the PLC's program slots against the same flash interface model
    add_test(NAME plcslots_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:fcu_plcslots> --exe ${RTOS_RENODE}
                     --result "PLCSLOTS RESULT")
    set_tests_properties(plcslots_renode PROPERTIES TIMEOUT 120)
    # HX711 behind the bit-timed SPI model: readings with interrupts during the transfer
    # (PD_SCK on MOSI: a pause with MOSI high > 60 us powers the chip down).
    add_test(NAME hx711_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:fcu_hx711> --exe ${RTOS_RENODE}
                     --result "HX711 RESULT" --timeout 240)
    set_tests_properties(hx711_renode PROPERTIES TIMEOUT 300)
    # SPI by DMA with the thread asleep, MOSI wired to MISO: every size and alignment, timeout, CPU share.
    add_test(NAME spi_dma_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:fcu_spi_dma> --platform spi_loop_h563
                     --exe ${RTOS_RENODE} --result "SPI DMA RESULT")
    set_tests_properties(spi_dma_renode PROPERTIES TIMEOUT 120)
    # The W5500 driver and demo against the chip's model at SPI1, over the TAP adapter: DHCP, ping,
    # HTTP, the cable pulled. Skipped (77) without the adapter, as net_renode, and never next to it:
    # the same host address.
    add_test(NAME w5500_renode
             COMMAND Python3::Interpreter -I ${PROJECT_SOURCE_DIR}/emulation/w5500_test.py
                     $<TARGET_FILE:fcu_w5500> ${RTOS_RENODE})
    set_tests_properties(w5500_renode PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300 RUN_SERIAL TRUE)
    # Interrupt-driven I2C against the INA226 model (bus timing): results, NACK, and that the
    # waiting thread sleeps while the bytes move.
    add_test(NAME i2c_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:fcu_i2c> --exe ${RTOS_RENODE}
                     --result "I2C RESULT")
    set_tests_properties(i2c_renode PROPERTIES TIMEOUT 120)
    # 1-Wire on a USART: the bus model checks every pulse against the DS18B20's limits
    add_test(NAME onewire_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:fcu_onewire> --platform onewire_h563
                     --exe ${RTOS_RENODE} --result "ONEWIRE RESULT" --timeout 120)
    # EXTI: light barrier pulses (shorter than the I/O cycle) and the INA226 conversion-ready
    # ALERT driving the reads.
    add_test(NAME exti_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:fcu_exti> --exe ${RTOS_RENODE}
                     --result "EXTI RESULT")
    set_tests_properties(exti_renode PROPERTIES TIMEOUT 120)
endif()
