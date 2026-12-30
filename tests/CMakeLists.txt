include(FetchContent)
FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP ON)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

add_executable(rtos_tests
    kernel_test.cpp
    app_config_test.cpp
    log_test.cpp
    usb_drd_fs_test.cpp
    usb_otg_fs_test.cpp
    usb_pd_test.cpp
    fusb302_test.cpp
    flash_disk_test.cpp
    flash_fs_test.cpp
    fs_path_test.cpp
    fat_test.cpp
    sd_card_test.cpp
    motion_test.cpp
    serial_frame_test.cpp
    profile_stepper_test.cpp
    timer_stepper_test.cpp
    cortex_m_port_test.cpp
    port_config_test.cpp
    port_config_g4_test.cpp
    port_config_h7_test.cpp
    port_config_f1_test.cpp
    port_config_f4_test.cpp
    port_config_esp32s3_test.cpp
    esp32s3_wifi_mac_test.cpp
    wifi80211_test.cpp
    wifi_wpa_test.cpp
    wifi_link_test.cpp
    wifi_ap_test.cpp
    wifi_dual_test.cpp
    wifi_power_save_test.cpp
    wifi_iq_test.cpp
    block_pool_test.cpp
    sync_test.cpp
    seqlock_test.cpp
    sync_foreign_test.cpp
    foreign_heap_test.cpp
    net_test.cpp
    ipv6_test.cpp
    net_services_test.cpp
    dhcp_dns_test.cpp
    net_slots_test.cpp
    tcp_server_test.cpp
    http_redirect_test.cpp
    dhcp_server_test.cpp
    tls_test.cpp
    auth_test.cpp
    ssh_test.cpp
    ssh_shell_test.cpp
    devices_test.cpp
    w5500_test.cpp
    sensors_test.cpp
    onewire_test.cpp
    onewire_line_test.cpp
    control_test.cpp
    led_test.cpp
    i2c_target_test.cpp
    display_test.cpp
    ui_test.cpp
    http_ws_test.cpp
    websocket_outbox_test.cpp
    fuzz_test.cpp
    https_fairness_test.cpp
    modbus_test.cpp
    json_test.cpp
    mqtt_test.cpp
    nvs_test.cpp
    ethercat_test.cpp
    canopen_test.cpp
    usb_device_test.cpp
    usb_cdc_test.cpp
    usb_webusb_test.cpp
    usb_ncm_test.cpp
    usb_fuzz_test.cpp
    opcua_test.cpp
    opcua_o6_view_test.cpp
    opcua_o6_attributes_test.cpp
    opcua_o6_subscriptions_test.cpp
    opcua_ns0_full_test.cpp
    opcua_compact_nodes_test.cpp
    opcua_codec_test.cpp
    bacnet_codec_test.cpp
    bacnet_device_test.cpp
    bacnet_ip_test.cpp
    terminal_test.cpp
    plc_vm_test.cpp
    plc_corpus_test.cpp
    plc_slot_store_test.cpp
    audio_test.cpp
    update_test.cpp
    web_manager_test.cpp)
rtos_generated(rtos_tests web/protocol)  # ws_protocol.hpp of the web manager (include/rtos/web)
target_link_libraries(rtos_tests PRIVATE rtos_kernel rtos_tls rtos_wifi rtos_opcua rtos_bacnet rtos_plc rtos_audio rtos_update rtos_certs GTest::gtest_main)
# The chip drivers' compile-time configuration (constexpr register values) is tested on the host.
target_include_directories(rtos_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
                           ${PROJECT_SOURCE_DIR}/port/cortex_m/include ${PROJECT_SOURCE_DIR}/port/stm32/include ${PROJECT_SOURCE_DIR}/port/dwc2/include
                           ${PROJECT_SOURCE_DIR}/port/stm32h563/include ${PROJECT_SOURCE_DIR}/port/cortex_m33/include
                           ${PROJECT_SOURCE_DIR}/port/cortex_m4/include
                           ${PROJECT_SOURCE_DIR}/port/stm32g431/include ${PROJECT_SOURCE_DIR}/port/stm32h743/include
                           ${PROJECT_SOURCE_DIR}/port/cortex_m7/include ${PROJECT_SOURCE_DIR}/port/stm32f103/include
                          ${PROJECT_SOURCE_DIR}/port/stm32f407/include ${PROJECT_SOURCE_DIR}/port/esp32s3/include
                          ${PROJECT_SOURCE_DIR}/port/esp32s3/wifi/include)
# the STM32G431 pin database is filtered for one package (port/stm32g431/CMakeLists.txt)
target_compile_definitions(rtos_tests PRIVATE RTOS_STM32G431_PACKAGE=UFQFPN48 RTOS_STM32H743_PACKAGE=LQFP100 RTOS_STM32H563_PACKAGE=LQFP100)
# the differential tests' images and traces (docs/plc.md)
target_compile_definitions(rtos_tests PRIVATE PLC_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/plc_corpus"
                           JSON_SUITE="${CMAKE_CURRENT_SOURCE_DIR}/json_suite.tsv")
# the audio tests' sound files (#embed)
set_source_files_properties(audio_test.cpp PROPERTIES COMPILE_OPTIONS "--embed-dir=${CMAKE_CURRENT_SOURCE_DIR}/audio")
target_compile_options(rtos_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
if(RTOS_HOST_SANITIZERS STREQUAL "trap")
    # UBSan in trap mode needs no runtime library; static linking makes the test
    # executable independent of the toolchain's DLLs.
    target_compile_options(rtos_tests PRIVATE -fsanitize=undefined -fsanitize-trap=undefined)
    target_link_options(rtos_tests PRIVATE -static)
endif()  # address: set for the whole build (CMakeLists.txt)

include(GoogleTest)
gtest_discover_tests(rtos_tests)

# The application configuration with an application header (rtos/app_config.hpp): its own program,
# since the header applies to every translation unit of a program (tests/app_config).
add_executable(app_config_test app_config/override_test.cpp)
target_link_libraries(app_config_test PRIVATE rtos_kernel GTest::gtest_main)
rtos_app_config(app_config_test app_config)
target_compile_options(app_config_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME app_config COMMAND app_config_test --gtest_brief=1)

# Programs with too few places in the stack or a service that is not in the NetRuntime's list must not
# compile, and the error must say why (tests/net_slots/reject.cpp; the compiler only checks, no output).
set(net_slots_sources ${CMAKE_CURRENT_SOURCE_DIR}/net_slots/reject.cpp)
set(net_slots_command ${CMAKE_CXX_COMPILER} -std=c++26 -fcontracts -fsyntax-only -Wall -Wextra -Werror
    -I${PROJECT_SOURCE_DIR}/include ${net_slots_sources})
add_test(NAME net_slots_accepts COMMAND ${net_slots_command} -DCASE=0)
function(net_slots_rejects name case message)
    add_test(NAME net_slots_${name} COMMAND ${net_slots_command} -DCASE=${case})
    set_tests_properties(net_slots_${name} PROPERTIES PASS_REGULAR_EXPRESSION "error: [^\n]*${message}")
endfunction()
net_slots_rejects(tcp_listeners 1 "the services need 2 TCP listeners \\(modbus 1, server 1\\), the stack has 1: raise tcp_listeners")
net_slots_rejects(udp_sockets 2 "the services need 4 UDP sockets \\(dhcp 1, dns 2, mdns 1\\), the stack has 3: raise udp_sockets")
net_slots_rejects(event_handlers 3 "the services need 2 event handlers \\(dhcp 1, mdns 1\\), the stack has 1: raise event_handlers")
net_slots_rejects(unlisted_start 4 "no service \"opcua\" in the NetRuntime's list \\(modbus, server, dhcp, dns, mdns\\)")
net_slots_rejects(undeclared_server 5 "must declare it in a public NetParts")
net_slots_rejects(wrong_parts 6 "this part is not in the service's NetParts")
net_slots_rejects(same_name 7 "two services in the NetRuntime's list have the same name")
net_slots_rejects(more_starts 8 "more starts than listed")
net_slots_rejects(start_past_runtime 9 "NetGrant")
net_slots_rejects(ignored_result 10 "ignoring return value")

# rtos::fs::Fat against a PC's FAT: dosfstools and mtools check what fat_tool writes, fat_tool reads
# what they write (tools/fat_compat.py). They are in the rto5s-fuzz image (presets linux-asan); on
# Windows the test reports "skipped".
add_executable(fat_tool fat_compat/fat_tool.cpp)
target_link_libraries(fat_tool PRIVATE rtos_kernel)
target_compile_options(fat_tool PRIVATE -Wall -Wextra -Wpedantic -Werror)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME fat_compat COMMAND Python3::Interpreter -I ${PROJECT_SOURCE_DIR}/tools/fat_compat.py $<TARGET_FILE:fat_tool>)
    set_tests_properties(fat_compat PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
endif()# ssh_test.cpp and ssh_shell_test.cpp include wolfSSH's headers (see cmake/wolfssh.cmake)
if(RTOS_WOLFSSH_HOST_FLAGS)
    set_source_files_properties(ssh_test.cpp ssh_shell_test.cpp PROPERTIES COMPILE_OPTIONS "${RTOS_WOLFSSH_HOST_FLAGS}")
endif()

# The implementation under test for the BACnet VTS scripts (emulation/conformance/vts/vts.py,
# third_party/vts): the network stack with BACnet/IP and a test device in virtual time.
add_executable(bacnet_vts_iut vts/bacnet_vts_iut.cpp)
target_link_libraries(bacnet_vts_iut PRIVATE rtos_kernel rtos_bacnet GTest::gtest)
target_compile_options(bacnet_vts_iut PRIVATE -Wall -Wextra -Werror)
if(Python3_Interpreter_FOUND)
    add_test(NAME bacnet_vts COMMAND Python3::Interpreter -I ${PROJECT_SOURCE_DIR}/emulation/conformance/vts/vts.py
             --iut-exe $<TARGET_FILE:bacnet_vts_iut> --catalog ${PROJECT_SOURCE_DIR}/tests/vts/catalog.tsv)
    set_tests_properties(bacnet_vts PROPERTIES TIMEOUT 600)
endif()

# The implementation under test for independent CANopen masters (emulation/conformance/canopen):
# the CANopen slave over a test dictionary, in virtual time, as a CAN bus over stdin/stdout.
add_executable(canopen_iut canopen_interop/canopen_iut.cpp)
target_link_libraries(canopen_iut PRIVATE rtos_kernel)
target_compile_options(canopen_iut PRIVATE -Wall -Wextra -Werror)
if(Python3_Interpreter_FOUND)
    # python-canopen as the master (skipped without it: pip install canopen)
    add_test(NAME canopen_python COMMAND Python3::Interpreter -I
             ${PROJECT_SOURCE_DIR}/emulation/conformance/canopen/python_canopen_interop.py --iut-exe $<TARGET_FILE:canopen_iut>)
    # lely-core's coctl as the master, over vcan in the rto5s-canopen container (skipped without Docker or the image)
    add_test(NAME canopen_lely COMMAND Python3::Interpreter -I ${PROJECT_SOURCE_DIR}/emulation/conformance/canopen/lely_interop.py)
    set_tests_properties(canopen_python canopen_lely PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
endif()
