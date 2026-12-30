cmake_minimum_required(VERSION 3.28)

# Two build flavours from one tree, both GCC 16 (see CMakePresets.json):
#   cmake --preset host  -> GoogleTest unit tests
#   cmake --preset arm   -> STM32H563 image
#
# As a subproject of a product (add_subdirectory, see docs/integration.md) rto5s provides
# its libraries (rtos_kernel, rtos_tls, rtos_opcua, rtos_bacnet, rtos_plc, rtos_wolfssl, the chip and board
# packages, rtos_add_firmware, rtos_certificates) and, with RTOS_BUILD_EXAMPLES, its own
# example firmware and tests.
project(rto5s LANGUAGES C CXX)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(rtos_top_level ON)
else()
    set(rtos_top_level OFF)
endif()
option(RTOS_BUILD_EXAMPLES "Build the rto5s example firmware (apps/) and host tests (tests/)" ${rtos_top_level})
# SSH (wolfSSH, net/ssh.hpp, the log terminal) and what only it needs in wolfSSL: Ed25519 and
# SHA-512 (~70 KB flash). A product without the log terminal switches it off.
option(RTOS_SSH "SSH server support (wolfSSH; wolfSSL with Ed25519 and SHA-512)" ON)
if(RTOS_BUILD_EXAMPLES AND NOT RTOS_SSH)
    message(FATAL_ERROR "RTOS_SSH=OFF: the rto5s examples and tests use the SSH log terminal")
endif()

if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
    message(FATAL_ERROR "rto5s requires GCC 16 or newer (found ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION})")
endif()

# Host builds only. trap: UBSan in trap mode (no runtime library: the MinGW host tests);
# address: AddressSanitizer + UBSan with reports, for every library of the build - Linux only
# (MinGW has no ASan), the presets linux-asan and linux-afl (docs/fuzzing.md);
# none: the coverage presets (UBSan's checks would count as branches).
set(RTOS_HOST_SANITIZERS "trap" CACHE STRING "Host sanitizers: trap | address | none")
set_property(CACHE RTOS_HOST_SANITIZERS PROPERTY STRINGS trap address none)
if(NOT CMAKE_CROSSCOMPILING AND RTOS_HOST_SANITIZERS STREQUAL "address")
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()
# AFL++ harnesses for the parsers (tests/fuzz, preset linux-afl)
option(RTOS_FUZZ "Build the AFL++ fuzzing harnesses (tests/fuzz)" OFF)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# C++26 contracts. Evaluation semantic: enforce (host: reports via the default
# handler) | quick_enforce (target: trap, no library code) | observe | ignore.
set(RTOS_CONTRACT_SEMANTIC "enforce" CACHE STRING "C++26 contract evaluation semantic")
# GCC 16.2 bug: noexcept + pre()/post() + -fno-exceptions ICEs or miscompiles once
# anything with a destructor is involved (RAII locals, by-value parameters).
# Workaround (in the code, see CLAUDE.md): noexcept functions state their
# preconditions with contract_assert() at the top of the body instead of pre().
# At link time -fcontracts pulls in libstdc++exp (default violation handler).

# ---- portable kernel (header-only) ------------------------------------------
# Every user of the headers needs the contract flags: they are part of the target.
add_library(rtos_kernel INTERFACE)
target_include_directories(rtos_kernel INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(rtos_kernel INTERFACE $<$<COMPILE_LANGUAGE:CXX>:-fcontracts>
                                             $<$<COMPILE_LANGUAGE:CXX>:-fcontract-evaluation-semantic=${RTOS_CONTRACT_SEMANTIC}>)
target_link_options(rtos_kernel INTERFACE -fcontracts)

include(cmake/rtos_generated.cmake)  # files from the builder (docs/build-pipeline.md)

# ---- third party ------------------------------------------------------------
include(cmake/wolfssl.cmake)
if(RTOS_SSH)
    include(cmake/wolfssh.cmake)
endif()

# ---- certificates (tools/make_certs.py, checked at every configure) -------------
# RTOS_CA_CERT / RTOS_CA_KEY: the CA (tools/make_ca.py) that signs the device certificates;
# empty or missing: a local test CA in the certificate directory is used instead.
set(RTOS_CA_CERT "$ENV{RTOS_CA_CERT}" CACHE FILEPATH "CA certificate (PEM) for the device certificates")
set(RTOS_CA_KEY "$ENV{RTOS_CA_KEY}" CACHE FILEPATH "CA private key (PEM); only read by openssl")
find_program(RTOS_OPENSSL openssl PATHS ${RTOS_GCC_ROOT}/bin NO_DEFAULT_PATH REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(RTOS_TOOLS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/tools)
# RTOS_OPCUA_CA_CERT / RTOS_OPCUA_CA_KEY: the OPC UA CA (tools/make_ca.py --rsa, RSA-2048) that signs
# the OPC UA application certificates with sha256WithRSAEncryption - the OPC Foundation's .NET stack
# requires that for Basic256Sha256, and rtoosCA (pathlen 0) can have no RSA intermediate. Empty or
# missing: a local test OPC UA CA in the certificate directory.
set(RTOS_OPCUA_CA_CERT "$ENV{RTOS_OPCUA_CA_CERT}" CACHE FILEPATH "OPC UA CA certificate (PEM, RSA)")
set(RTOS_OPCUA_CA_KEY "$ENV{RTOS_OPCUA_CA_KEY}" CACHE FILEPATH "OPC UA CA private key (PEM); only read by openssl")

# rtos_certificates(<target> DIR <dir> [HOST <name.local>] [IP <a.b.c.d>] [IP6 <address>...] [OPCUA_URI <uri>] [BOARD])
# Creates/refreshes the HTTPS (ECDSA P-256) and OPC UA (RSA-2048) certificates of a device in
# <dir> (development only: the keys are not encrypted - keep <dir> out of version control)
# and an INTERFACE target <target> whose users can #embed "server.der", "server.key.der",
# "opcua.der", "opcua.key.der", "opcua_chain.der" (sent after the OPC UA certificate) and "ca.der".
# BOARD: in a build tree with a board (RTOS_BOARD) the board's certificates instead, for
# <hostname>.local, which the builder issued (GenerateBoardCertificate, generated/board/certs).
function(rtos_certificates target)
    cmake_parse_arguments(C "BOARD" "DIR;HOST;IP;OPCUA_URI" "IP6" ${ARGN})
    if(C_BOARD AND NOT RTOS_BOARD STREQUAL "")
        set(board_certs ${CMAKE_BINARY_DIR}/generated/board/certs)
        if(NOT EXISTS ${board_certs}/server.der)
            message(FATAL_ERROR "${target}: no certificate of board ${RTOS_BOARD} - run: dotnet run --project tools/builder/rto5s_builder -- Generate --preset <preset> --binary-dir ${CMAKE_BINARY_DIR} --board ${RTOS_BOARD}")
        endif()
        add_library(${target} INTERFACE)
        target_compile_options(${target} INTERFACE --embed-dir=${board_certs})
        return()
    endif()
    set(args)
    if(RTOS_CA_CERT AND EXISTS "${RTOS_CA_CERT}" AND EXISTS "${RTOS_CA_KEY}")
        list(APPEND args --ca-cert "${RTOS_CA_CERT}" --ca-key "${RTOS_CA_KEY}")
    elseif(RTOS_CA_CERT)
        message(WARNING "RTOS_CA_CERT/RTOS_CA_KEY not found: using a local test CA in ${C_DIR}")
    endif()
    if(C_HOST)
        list(APPEND args --host ${C_HOST})
    endif()
    if(C_IP)
        list(APPEND args --ip ${C_IP})
    endif()
    foreach(a IN LISTS C_IP6)
        list(APPEND args --ip6 ${a})
    endforeach()
    if(C_OPCUA_URI)
        list(APPEND args --opcua-uri ${C_OPCUA_URI})
    endif()
    if(RTOS_OPCUA_CA_CERT AND EXISTS "${RTOS_OPCUA_CA_CERT}" AND EXISTS "${RTOS_OPCUA_CA_KEY}")
        list(APPEND args --opcua-ca-cert "${RTOS_OPCUA_CA_CERT}" --opcua-ca-key "${RTOS_OPCUA_CA_KEY}")
    elseif(RTOS_OPCUA_CA_CERT)
        message(WARNING "RTOS_OPCUA_CA_CERT/RTOS_OPCUA_CA_KEY not found: using a local test OPC UA CA in ${C_DIR}")
    endif()
    execute_process(COMMAND ${Python3_EXECUTABLE} -I ${RTOS_TOOLS_DIR}/make_certs.py ${RTOS_OPENSSL} ${C_DIR} ${args}
                    COMMAND_ERROR_IS_FATAL ANY)
    add_library(${target} INTERFACE)
    target_compile_options(${target} INTERFACE --embed-dir=${C_DIR})
endfunction()

# ---- application configuration (rtos/app_config.hpp, docs/configuration.md) ----------------
# rtos_app_config(<target> <dir>): <dir>/rto5s_config.hpp is the configuration of the program
# <target> (rtos_add_firmware(... CONFIG <dir>) calls it). Without it the defaults apply.
function(rtos_app_config target dir)
    cmake_path(ABSOLUTE_PATH dir BASE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} NORMALIZE OUTPUT_VARIABLE dir)
    if(NOT EXISTS ${dir}/rto5s_config.hpp)
        message(FATAL_ERROR "rtos_app_config(${target}): ${dir}/rto5s_config.hpp does not exist")
    endif()
    target_include_directories(${target} PRIVATE ${dir})
endfunction()

add_library(rtos_tls STATIC src/net/tls.cpp src/net/tls_memory.cpp src/net/websocket.cpp src/auth/pbkdf2.cpp)
target_link_libraries(rtos_tls PUBLIC rtos_kernel rtos_wolfssl)
if(RTOS_SSH)
    target_sources(rtos_tls PRIVATE src/net/ssh.cpp)
    target_link_libraries(rtos_tls PUBLIC rtos_wolfssh)
    if(RTOS_WOLFSSH_HOST_FLAGS)  # see cmake/wolfssh.cmake
        set_source_files_properties(src/net/ssh.cpp PROPERTIES COMPILE_OPTIONS "${RTOS_WOLFSSH_HOST_FLAGS}")
    endif()
endif()

# ---- Wi-Fi upper MAC: WPA2 primitives on wolfCrypt (include/rtos/wifi, docs/esp32s3-wifi-open.md) ---
add_library(rtos_wifi STATIC src/wifi/wpa_crypto.cpp src/wifi/ccmp.cpp)
target_link_libraries(rtos_wifi PUBLIC rtos_kernel rtos_wolfssl)

# ---- Audio: MP3 decoding on minimp3 (third_party/minimp3, CC0; include/rtos/audio) ------------
add_library(rtos_audio STATIC src/audio/mp3.cpp)
target_include_directories(rtos_audio PRIVATE ${PROJECT_SOURCE_DIR}/third_party/minimp3)
target_link_libraries(rtos_audio PUBLIC rtos_kernel)

# ---- Updates: update files, firmware and package slots (include/rtos/update) --------------------
add_library(rtos_update STATIC src/update/sha256.cpp)
target_link_libraries(rtos_update PUBLIC rtos_kernel rtos_wolfssl)

# ---- OPC UA (the FCU's opcua_native library; crypto: wolfCrypt RSA-2048) ----------
add_library(rtos_opcua STATIC
    src/opcua/application.cpp src/opcua/clock.cpp src/opcua/codec.cpp src/opcua/connection.cpp src/opcua/secure_channel.cpp
    src/opcua/security_crypto.cpp src/opcua/service_header.cpp src/opcua/service_structs.cpp
    src/opcua/services.cpp src/opcua/session.cpp src/opcua/subscriptions.cpp src/opcua/tcp_message.cpp
    src/opcua/variant.cpp)
target_link_libraries(rtos_opcua PUBLIC rtos_kernel rtos_wolfssl)

# ---- BACnet: the application layer of a BACnet device (docs/bacnet.md); B/IP is header-only ---
add_library(rtos_bacnet STATIC
    src/bacnet/device.cpp src/bacnet/points.cpp src/bacnet/properties.cpp src/bacnet/cov.cpp
    src/bacnet/events.cpp src/bacnet/trend.cpp)
target_link_libraries(rtos_bacnet PUBLIC rtos_kernel)

# ---- PLC: the bytecode VM for IEC 61131-3 programs (docs/plc.md) ------------------
add_library(rtos_plc STATIC src/plc/vm.cpp)
target_link_libraries(rtos_plc PUBLIC rtos_kernel)

# the example device of the rto5s examples and tests: fcu.local
if(RTOS_BUILD_EXAMPLES)
    # the Linux presets (no rtoosCA there) keep their own test CA in the build tree, so they never
    # re-issue the rtoosCA-signed certificates of certs/
    set(RTOS_CERT_DIR ${PROJECT_SOURCE_DIR}/certs CACHE PATH "Certificate directory of the example device")
    rtos_certificates(rtos_certs DIR ${RTOS_CERT_DIR})
endif()

if(CMAKE_CROSSCOMPILING)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Wall> $<$<COMPILE_LANGUAGE:CXX>:-Wextra>
                        $<$<COMPILE_LANGUAGE:CXX>:-Werror>)
    # One chip per build tree (RTOS_CHIP, cmake/arm-none-eabi.cmake, cmake/xtensa-esp32s3.cmake)
    if(CMAKE_SYSTEM_PROCESSOR STREQUAL "arm")
        add_subdirectory(port/cortex_m)
        add_subdirectory(port/stm32)
    endif()
    if(RTOS_CHIP STREQUAL "esp32s3")
        enable_language(ASM)
        add_subdirectory(port/xtensa_lx7)
        add_subdirectory(port/dwc2)
        add_subdirectory(port/esp32s3)
        if(RTOS_BUILD_EXAMPLES)
            enable_testing()
            add_subdirectory(apps/esp32s3)
        endif()
    elseif(RTOS_CHIP STREQUAL "stm32g431")
        add_subdirectory(port/cortex_m4)
        add_subdirectory(port/stm32g431)
        if(RTOS_BUILD_EXAMPLES)
            enable_testing()
            add_subdirectory(apps/stm32g431)
        endif()
    elseif(RTOS_CHIP STREQUAL "stm32f103")
        add_subdirectory(port/cortex_m4)  # the ARMv7-M context switch (Cortex-M3 too: no FP frame)
        add_subdirectory(port/cortex_m3)
        add_subdirectory(port/stm32f103)
        if(RTOS_BUILD_EXAMPLES)
            enable_testing()
            add_subdirectory(apps/stm32f103)
        endif()
    elseif(RTOS_CHIP STREQUAL "stm32f407")
        add_subdirectory(port/cortex_m4)
        add_subdirectory(port/stm32f407)
        if(RTOS_BUILD_EXAMPLES)
            enable_testing()
            add_subdirectory(apps/stm32f407)
        endif()
    elseif(RTOS_CHIP STREQUAL "stm32h743")
        add_subdirectory(port/cortex_m4)  # the ARMv7-M context switch (Cortex-M4 and M7)
        add_subdirectory(port/cortex_m7)
        add_subdirectory(port/dwc2)
        add_subdirectory(port/stm32h743)
        add_subdirectory(boards/fcu_rev3)
        if(RTOS_BUILD_EXAMPLES)
            enable_testing()
            add_subdirectory(apps/stm32h743)
        endif()
        # the kernel comparisons on the Cortex-M7 (performance_comparisons/README.md)
        option(RTOS_PERFCMP "Build the comparison programs in performance_comparisons" OFF)
        if(RTOS_PERFCMP)
            add_subdirectory(performance_comparisons)
        endif()
    else()
        add_subdirectory(port/cortex_m33)
        add_subdirectory(port/stm32h563)
        add_subdirectory(boards/fcu)
        if(RTOS_BUILD_EXAMPLES)
            enable_testing()
            add_subdirectory(apps)
        endif()
        # rto5s against FreeRTOS, open62541, ... (performance_comparisons/README.md)
        option(RTOS_PERFCMP "Build the comparison programs in performance_comparisons" OFF)
        if(RTOS_PERFCMP)
            add_subdirectory(performance_comparisons)
        endif()
    endif()
elseif(RTOS_BUILD_EXAMPLES)
    enable_testing()
    add_subdirectory(tests)
    if(RTOS_FUZZ)
        add_subdirectory(tests/fuzz)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_subdirectory(apps/net_tap)  # the IPv6 conformance target (docs/ipv6.md)
    endif()
endif()

# rto5s's static and object libraries are compiled once per build tree, for every program in it:
# their sources must not depend on a program's configuration. RTOS_LIBRARY_TU makes
# rtos/app_config.hpp stop the build there. The compile checks of the drivers (*_drivers_check) are in
# no program: they may use the defaults.
function(rtos_mark_library_sources dir)
    get_property(targets DIRECTORY ${dir} PROPERTY BUILDSYSTEM_TARGETS)
    foreach(t IN LISTS targets)
        get_target_property(type ${t} TYPE)
        if(t MATCHES "^rtos_" AND NOT t MATCHES "drivers_check$" AND
           (type STREQUAL "STATIC_LIBRARY" OR type STREQUAL "OBJECT_LIBRARY"))
            target_compile_definitions(${t} PRIVATE RTOS_LIBRARY_TU)
        endif()
    endforeach()
    get_property(subdirs DIRECTORY ${dir} PROPERTY SUBDIRECTORIES)
    foreach(d IN LISTS subdirs)
        rtos_mark_library_sources(${d})
    endforeach()
endfunction()
rtos_mark_library_sources(${CMAKE_CURRENT_SOURCE_DIR})
