# fcu_hwtest: the board checks of the hardware end-to-end test (docs/hwtest.md) on the FCU
# revision 3 (preset fcu-rev3; the arm-h743 tree builds it for Renode). The PC side is tools/hwtest.
rtos_add_firmware(fcu_hwtest SOURCES ${CMAKE_CURRENT_LIST_DIR}/main.cpp LIBRARIES rtos_board_fcu)
