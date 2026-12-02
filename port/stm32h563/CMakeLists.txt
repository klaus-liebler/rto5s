# Chip support: headers, CPU port and linker script.
# RTOS_STM32H563_PACKAGE: the package of the board's chip (gpio::Package, pin_functions.hpp):
# LQFP100 (STM32H563VIT6, FCU revisions 1/2) or LQFP144 (STM32H563ZIT6, NUCLEO-H563ZI).
set(RTOS_STM32H563_PACKAGE "LQFP100" CACHE STRING "STM32H563 package (LQFP100: STM32H563VIT6, LQFP144: STM32H563ZIT6)")
set(rtos_h563_packages LQFP100 LQFP144)
set_property(CACHE RTOS_STM32H563_PACKAGE PROPERTY STRINGS ${rtos_h563_packages})
if(NOT RTOS_STM32H563_PACKAGE IN_LIST rtos_h563_packages)
    message(FATAL_ERROR "RTOS_STM32H563_PACKAGE must be one of ${rtos_h563_packages} (is ${RTOS_STM32H563_PACKAGE})")
endif()
add_library(rtos_stm32h563 INTERFACE)
target_include_directories(rtos_stm32h563 INTERFACE include)
target_link_libraries(rtos_stm32h563 INTERFACE rtos_port_cm33 rtos_stm32)
target_compile_definitions(rtos_stm32h563 INTERFACE RTOS_STM32H563_PACKAGE=${RTOS_STM32H563_PACKAGE})
target_link_options(rtos_stm32h563 INTERFACE -T${CMAKE_CURRENT_SOURCE_DIR}/stm32h563xi.ld)
set_property(TARGET rtos_stm32h563 APPEND PROPERTY INTERFACE_LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/stm32h563xi.ld)

# Vector table. Added to every firmware image as objects (rtos_add_firmware): nothing
# references it, so it would never be pulled out of an archive.
add_library(rtos_stm32h563_vectors OBJECT src/vectors.cpp)
target_link_libraries(rtos_stm32h563_vectors PRIVATE rtos_stm32h563)
set(RTOS_CHIP_VECTORS rtos_stm32h563_vectors CACHE INTERNAL "vector table of the chip of this build")
