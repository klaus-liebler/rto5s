# The network stack on a Linux TAP device (main.cpp): the target of the IPv6 conformance and
# robustness suites (docs/ipv6.md). net_tap: the product configuration (NDP hardened like ARP);
# net_tap_conformance: RFC 4861 learning from every NS and unsolicited NA.
foreach(variant IN ITEMS net_tap net_tap_conformance)
    add_executable(${variant} main.cpp)
    target_link_libraries(${variant} PRIVATE rtos_kernel)
    target_compile_options(${variant} PRIVATE -Wall -Wextra -Werror)
endforeach()
rtos_app_config(net_tap config/product)
rtos_app_config(net_tap_conformance config/conformance)
