# Board support: Factory Control Unit (STM32H563VIT6).
add_library(rtos_board_fcu STATIC src/fcu.cpp)
target_include_directories(rtos_board_fcu PUBLIC include)
target_link_libraries(rtos_board_fcu PUBLIC rtos_stm32h563)
# Hardware revision: 1 = first boards (pin map of the CubeMX project), 2 = current PCB
# (pcb_factory_control_unit; USB-PD by a CH224K, the MCU's UCPD unused), 0 = the NUCLEO-H563ZI
# test rig (the same chip on ST's Nucleo-144 board: its LAN8742A on other RMII pins, no SD slot).
# Only what board/fcu.hpp knows differs here (LED, Ethernet pins, UCPD dead-battery pull-downs);
# the product's own I/O pins are the product's business.
set(RTOS_FCU_REVISION 2 CACHE STRING "Factory Control Unit hardware revision (0 = NUCLEO-H563ZI, 1 or 2; 3 is the STM32H743: boards/fcu_rev3)")
set_property(CACHE RTOS_FCU_REVISION PROPERTY STRINGS 0 1 2)
if(NOT RTOS_FCU_REVISION MATCHES "^[012]$")
    message(FATAL_ERROR "RTOS_FCU_REVISION must be 0, 1 or 2 (is ${RTOS_FCU_REVISION})")
endif()
target_compile_definitions(rtos_board_fcu PUBLIC RTOS_FCU_REVISION=${RTOS_FCU_REVISION})
