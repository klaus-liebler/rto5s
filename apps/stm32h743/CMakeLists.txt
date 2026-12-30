# STM32H743 examples (RTOS_CHIP = stm32h743, preset arm-h743): the kernel self-test on the bare
# chip, the compile check of all its drivers and fcu_net on the FCU revision 3 board.
rtos_add_firmware(h743_selftest SOURCES ../selftest/main.cpp ../selftest/cortex_m_faults.cpp ../selftest/stm32h743/target.cpp
                  LIBRARIES rtos_stm32h743)
target_include_directories(h743_selftest PRIVATE ../selftest ../selftest/stm32h743)

# fcu_net on the Factory Control Unit revision 3 (boards/fcu_rev3) and its network test in Renode
set(RTOS_NET_TEST_ARGS --resc fcu_rev3-net.resc --mcu STM32H743 --mhz 400)
add_subdirectory(../net net)

# the board checks of the hardware end-to-end test (docs/hwtest.md, PC side tools/hwtest)
add_subdirectory(../hwtest hwtest)

# USB device check on the FCU revision 3 (USB2_OTG_FS, CDC-ACM echo) and its Renode test
rtos_add_firmware(h743_usb SOURCES usb_echo.cpp LIBRARIES rtos_board_fcu)

# SPI transfers by DMA with the thread asleep, on a looped SPI1 (apps/spi_dma)
rtos_add_firmware(h743_spi_dma SOURCES ../spi_dma/main.cpp LIBRARIES rtos_board_fcu)
target_include_directories(h743_spi_dma PRIVATE ../spi_dma/stm32h743)

# the PLC's A/B program slots: the last two sectors of bank 2 (docs/plc.md "Program store")
# SSD1306 OLED on I2C1 (PB8/PB9) with the one-button UI on B1 (PC13): for a NUCLEO-H743ZI(2),
# preset nucleo-h743 (docs/display.md "Demo on the NUCLEO-H743ZI")
rtos_add_firmware(h743_display_demo SOURCES ../display_demo/main.cpp LIBRARIES rtos_board_fcu)
target_include_directories(h743_display_demo PRIVATE ../display_demo/stm32h743 ../display_demo ${CMAKE_BINARY_DIR}/generated)
# the same demo on the FCU revision 3 (preset fcu-rev3): ST7789 on the UEXT jack J15 (SPI4), button on
# J31 "Gpio2" (PE3 through the ISO6720), no SSD1306/I2C4 (display_demo/fcu_rev3/target.hpp)
rtos_add_firmware(h743_fcu_display_demo SOURCES ../display_demo/main.cpp LIBRARIES rtos_board_fcu)
target_include_directories(h743_fcu_display_demo PRIVATE ../display_demo/fcu_rev3 ../display_demo ${CMAKE_BINARY_DIR}/generated)

rtos_add_firmware(h743_plcslots SOURCES ../plcslots/main.cpp LIBRARIES rtos_board_fcu FLASH_DATA_START 0x081C0000)

# PLC VM benchmark on a NUCLEO-H743ZI (docs/plc.md "Performance"): the VM as the library builds it
# (-Os), and the same source with -O2 for comparison
rtos_add_firmware(h743_plcbench SOURCES ../plcbench/main.cpp LIBRARIES rtos_plc rtos_board_fcu)
rtos_add_firmware(h743_plcbench_o2 SOURCES ../plcbench/main.cpp ${PROJECT_SOURCE_DIR}/src/plc/vm.cpp LIBRARIES rtos_board_fcu)
set_source_files_properties(${PROJECT_SOURCE_DIR}/src/plc/vm.cpp PROPERTIES COMPILE_OPTIONS -O2)
target_compile_definitions(h743_plcbench PRIVATE PLCBENCH_VARIANT="-Os")
target_compile_definitions(h743_plcbench_o2 PRIVATE PLCBENCH_VARIANT="-O2")

# cycles of one context switch with and without the MPU stack guard, at four placements of the code
# (apps/switchbench), on a NUCLEO-H743ZI
foreach(guard 1 0)
    foreach(pad 0 8 16 24)
        set(fw h743_switchbench_guard${guard}_pad${pad})
        rtos_add_firmware(${fw} SOURCES ../switchbench/main.cpp LIBRARIES rtos_board_fcu CONFIG ../switchbench/config)
        target_compile_definitions(${fw} PRIVATE SWITCHBENCH_STACK_GUARD=${guard} SWITCHBENCH_PAD=${pad})
    endforeach()
endforeach()

# compile check of all chip drivers (instantiated with a 400 MHz clock tree, not linked)
add_library(rtos_h743_drivers_check OBJECT drivers_check.cpp)
target_link_libraries(rtos_h743_drivers_check PRIVATE rtos_stm32h743)

# ---- self-test in the emulators (ctest --preset arm-h743) ------------------------
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(RTOS_RUNNER ${PROJECT_SOURCE_DIR}/emulation/run.py)
if(EXISTS "${RTOS_QEMU}")
    add_test(NAME h743_selftest_qemu
             COMMAND Python3::Interpreter ${RTOS_RUNNER} qemu $<TARGET_FILE:h743_selftest> --platform stm32h743
                     --exe ${RTOS_QEMU})
endif()
if(EXISTS "${RTOS_RENODE}")
    add_test(NAME usb_renode
             COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/emulation/usb_test.py $<TARGET_FILE:h743_usb>
                     --exe ${RTOS_RENODE})
    add_test(NAME h743_spi_dma_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:h743_spi_dma> --platform spi_loop_h743
                     --exe ${RTOS_RENODE} --result "SPI DMA RESULT")
    set_tests_properties(h743_spi_dma_renode PROPERTIES TIMEOUT 120)
    # the program slots against the flash interface model (STM32H7_FLASH.cs: unlock, sector erase)
    add_test(NAME h743_plcslots_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:h743_plcslots> --platform fcu_rev3
                     --exe ${RTOS_RENODE} --result "PLCSLOTS RESULT")
    set_tests_properties(h743_plcslots_renode PROPERTIES TIMEOUT 120)
    # the hardware test firmware's board checks against the FCU revision 3 model (on the board:
    # tools/hwtest). Renode's Cortex-M7 does not keep CCR.IC set (no I-cache model), and the platform has
    # no LAN9253 model (ecat.esc).
    add_test(NAME hwtest_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:fcu_hwtest> --platform fcu_rev3
                     --exe ${RTOS_RENODE} --result "HWTEST RESULT" --allow-unsupported cache --allow-unsupported ecat.esc)
    set_tests_properties(hwtest_renode PROPERTIES TIMEOUT 120)
    # Renode's Cortex-M7 ignores the stack guard's 32-byte region where a lower-numbered region covers
    # the same page (configure_mpu()'s AXI SRAM; without that region it enforces the guard). QEMU does
    # enforce it: h743_selftest_qemu runs the test in full.
    add_test(NAME h743_selftest_renode
             COMMAND Python3::Interpreter ${RTOS_RUNNER} renode $<TARGET_FILE:h743_selftest> --platform stm32h743
                     --exe ${RTOS_RENODE} --allow-unsupported "stack guard")
endif()
