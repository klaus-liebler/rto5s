// SPDX-License-Identifier: MIT
//
// The application configuration without an application header (rtos/app_config.hpp): rtos_tests has
// no rto5s_config.hpp, so every value is its default. The program with an application header is
// tests/app_config (ctest app_config).
#include <gtest/gtest.h>

#include "rtos/config.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/wifi/power_save.hpp"

namespace {

namespace d = rtos::config::defaults;

TEST(AppConfigDefaults, WithoutApplicationHeaderEveryValueIsTheDefault) {
    static_assert(rtos::config::net::address_check == d::net::address_check);
    static_assert(rtos::config::net::tcp_connections == d::net::tcp_connections);
    static_assert(rtos::config::kernel::max_threads == d::kernel::max_threads);
    static_assert(rtos::config::port::kernel_interrupt_priority == d::port::kernel_interrupt_priority);
    static_assert(rtos::config::port::stack_guard && rtos::config::port::fault_record);
    static_assert(rtos::DefaultConfig::max_threads == d::kernel::max_threads);
    static_assert(rtos::net::DefaultStackConfig::arp_ttl_ms == d::net::arp_ttl_ms);
    static_assert(rtos::wifi::PowerSaveConfig{}.mode == d::wifi::power_save);
    SUCCEED();
}

// The Wi-Fi station's power save follows ESP-IDF's defaults (docs/configuration.md).
TEST(AppConfigDefaults, WifiPowerSaveFollowsEspIdf) {
    static_assert(d::wifi::power_save == rtos::wifi::PowerSave::min_modem);  // WIFI_PS_MIN_MODEM
    static_assert(d::wifi::listen_interval == 3);                          // wifi_sta_config_t default
    static_assert(rtos::wifi::PowerSaveConfig{}.announced_listen_interval() == 10);  // min_modem: as before
    SUCCEED();
}

// The defaults of the options lwIP has too follow lwIP (upstream opt.h, ESP-IDF's Kconfig where
// rto5s takes ESP-IDF's choice); docs/configuration.md lists them.
TEST(AppConfigDefaults, NetworkDefaultsFollowLwip) {
    static_assert(d::net::address_check == rtos::net::AddressCheck::quick);  // ESP-IDF: DHCP_DOES_ARP_CHECK
    static_assert(d::net::arp_ttl_ms == 300'000);                          // ARP_MAXAGE 300 s
    static_assert(d::net::gratuitous_arp_interval_ms == 0);                // only on address and link up
    static_assert(!d::net::tcp_keepalive);                                 // LWIP_TCP_KEEPALIVE 0
    static_assert(d::net::tcp_keepalive_idle_ms == 7'200'000);             // TCP_KEEPIDLE_DEFAULT
    static_assert(d::net::tcp_keepalive_interval_ms == 75'000);            // TCP_KEEPINTVL_DEFAULT
    static_assert(d::net::tcp_keepalive_probes == 9);                      // TCP_KEEPCNT_DEFAULT
    static_assert(d::net::dhcp_retry_initial_ms == 2000);                  // 2, 4, ... s
    static_assert(d::net::dhcp_retry_max_ms == 60'000);                    // ... 60 s
    static_assert(!d::net::dhcp_autoip);                                   // LWIP_DHCP_AUTOIP_COOP 0
    static_assert(d::net::dhcp_autoip_tries == 9);                         // LWIP_DHCP_AUTOIP_COOP_TRIES
    static_assert(!d::net::ipv6);                                          // LWIP_IPV6 0
    static_assert(d::net::ipv6_dad_transmits == 1);                        // LWIP_IPV6_DUP_DETECT_ATTEMPTS
    SUCCEED();
}

}  // namespace
