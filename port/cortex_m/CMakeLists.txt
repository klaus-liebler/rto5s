# The Cortex-M core shared by the ports (registers, cycle counter, CoreServices), the
# freestanding start-up code and rtos_add_firmware() for every chip.
add_library(rtos_port_cortex_m INTERFACE)
target_include_directories(rtos_port_cortex_m INTERFACE include)
target_link_libraries(rtos_port_cortex_m INTERFACE rtos_kernel)

# Reset_Handler, _sbrk, abort: added to every firmware image as objects (like the vector table).
add_library(rtos_cortex_m_startup OBJECT src/startup.cpp)
target_link_libraries(rtos_cortex_m_startup PRIVATE rtos_port_cortex_m)

# rtos_add_firmware(<name> SOURCES <src>... LIBRARIES <lib>... [FLASH_DATA_START <address>] [CONFIG <dir>] [LTO])
# CONFIG: the directory of the program's rto5s_config.hpp (docs/configuration.md).
# LTO: link-time optimisation for the program's sources, the start-up and the vector table (a project
# that sets CMAKE_INTERPROCEDURAL_OPTIMIZATION has it everywhere and does not need this).
# Builds <name>.elf plus <name>.bin and a linker map for the chip of this build tree (its package
# sets RTOS_CHIP_VECTORS, the OBJECT library with its vector table; the linker script comes with
# the chip library). FLASH_DATA_START keeps the flash from that address to the end free for data
# (FlashFs, settings): the link fails if the image reaches it.
function(rtos_add_firmware name)
    cmake_parse_arguments(FW "LTO" "FLASH_DATA_START;CONFIG" "SOURCES;LIBRARIES" ${ARGN})
    if(NOT RTOS_CHIP_VECTORS)
        message(FATAL_ERROR "rtos_add_firmware: no chip package in this build (RTOS_CHIP_VECTORS)")
    endif()
    if(FW_LTO)
        set(base)
        foreach(objects rtos_cortex_m_startup ${RTOS_CHIP_VECTORS})
            get_target_property(sources ${objects} SOURCES)
            get_target_property(dir ${objects} SOURCE_DIR)
            foreach(source ${sources})
                cmake_path(ABSOLUTE_PATH source BASE_DIRECTORY ${dir})
                list(APPEND base ${source})
            endforeach()
        endforeach()
    else()
        set(base $<TARGET_OBJECTS:rtos_cortex_m_startup> $<TARGET_OBJECTS:${RTOS_CHIP_VECTORS}>)
    endif()
    add_executable(${name} ${FW_SOURCES} ${base})
    target_link_libraries(${name} PRIVATE ${FW_LIBRARIES})
    if(FW_LTO)
        set_target_properties(${name} PROPERTIES INTERPROCEDURAL_OPTIMIZATION ON)
    endif()
    if(FW_CONFIG)  # <dir>/rto5s_config.hpp: the program's configuration (rtos/app_config.hpp)
        rtos_app_config(${name} ${FW_CONFIG})
    endif()
    if(FW_FLASH_DATA_START)
        target_link_options(${name} PRIVATE -Wl,--defsym=rtos_flash_data_start=${FW_FLASH_DATA_START})
    endif()
    target_link_options(${name} PRIVATE -Wl,-Map=$<TARGET_FILE_DIR:${name}>/${name}.map)
    set_target_properties(${name} PROPERTIES SUFFIX .elf)
    # every interrupt handler in the vector table (a misspelled one would link silently and leave
    # its interrupt to Default_Handler: tools/check_vectors.py)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_custom_command(TARGET ${name} POST_BUILD
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../tools/check_vectors.py ${CMAKE_NM} ${CMAKE_OBJCOPY}
                $<TARGET_FILE:${name}> $<TARGET_FILE_DIR:${name}>/${name}.map
        # DMA sections are zeroed, not loaded: no start value other than 0 there, and no zeroed
        # segment with a load address in the flash (tools/check_noload.py)
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../tools/check_noload.py ${CMAKE_OBJDUMP}
                $<TARGET_FILE_DIR:${name}>/${name}.map ${CMAKE_BINARY_DIR} $<TARGET_FILE:${name}>
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:${name}>
        COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:${name}> $<TARGET_FILE_DIR:${name}>/${name}.bin)
endfunction()
