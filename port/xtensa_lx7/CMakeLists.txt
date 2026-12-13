# Xtensa LX7 core (the ESP32-S3's): special registers, the CPU port (rtos::CpuPort), the vector
# table with the window handlers and the interrupt entries.
add_library(rtos_port_xtensa_lx7 INTERFACE)
target_include_directories(rtos_port_xtensa_lx7 INTERFACE include)
target_link_libraries(rtos_port_xtensa_lx7 INTERFACE rtos_kernel)

# Vector table, interrupt entries, dispatch: added to every firmware image as objects
# (rtos_add_firmware), like the start-up - the vectors refer to them.
add_library(rtos_xtensa_lx7_vectors OBJECT src/vectors.S src/interrupts.S src/port.cpp)
target_link_libraries(rtos_xtensa_lx7_vectors PRIVATE rtos_port_xtensa_lx7)
