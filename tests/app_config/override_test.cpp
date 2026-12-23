// SPDX-License-Identifier: MIT
//
// The application configuration (rtos/app_config.hpp) with an application header: this program has
// its own rto5s_config.hpp (tests/app_config, rtos_app_config() in tests/CMakeLists.txt). The values
// it sets replace the defaults everywhere - in rtos::config, in DefaultConfig and DefaultStackConfig
// and in the classes built from them; every value it leaves out keeps its default.
#include <gtest/gtest.h>

#include "rtos/config.hpp"
#include "rtos/devices/onewire_line.hpp"
#include "rtos/net/dhcp.hpp"
#include "rtos/net/mdns.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/wifi/power_save.hpp"

namespace {

namespace d = rtos::config::defaults;

TEST(AppConfig, ApplicationValuesReplaceTheDefaults) {
    static_assert(rtos::config::net::address_check == rtos::net::AddressCheck::none);
    static_assert(rtos::config::net::tcp_connections == 9);
    static_assert(std::is_same_v<decltype(rtos::config::net::tcp_connections), const std::size_t>);
    static_assert(rtos::config::net::tcp_keepalive);
    static_assert(rtos::config::net::tcp_keepalive_idle_ms == 60'000);
    static_assert(rtos::config::net::ipv6_dad_transmits == 0);
    static_assert(rtos::config::kernel::max_threads == 6);
    static_assert(!rtos::config::kernel::run_statistics);
    static_assert(rtos::config::port::kernel_interrupt_priority == 3);
    static_assert(!rtos::config::port::stack_guard);
    static_assert(rtos::config::wifi::power_save == rtos::wifi::PowerSave::max_modem);
    static_assert(rtos::config::wifi::listen_interval == 5);
    static_assert(rtos::config::spi::dma_min_bytes == 32);
    static_assert(rtos::config::w5500::tx_frames == 4);
    static_assert(rtos::config::w5500::filter == rtos::devices::W5500Filter::own);
    static_assert(rtos::devices::onewire::configured_uart_timing.slot == 100'000);
    static_assert(rtos::devices::onewire::configured_pulse_timing.reset_low == 600'000);
    SUCCEED();
}

TEST(AppConfig, ValuesLeftOutKeepTheirDefaults) {
    static_assert(rtos::config::net::arp_ttl_ms == d::net::arp_ttl_ms);
    static_assert(rtos::config::net::tcp_listeners == d::net::tcp_listeners);
    static_assert(rtos::config::net::tcp_keepalive_interval_ms == d::net::tcp_keepalive_interval_ms);
    static_assert(rtos::config::net::dhcp_retry_initial_ms == d::net::dhcp_retry_initial_ms);
    static_assert(rtos::config::kernel::notify_slots == d::kernel::notify_slots);
    static_assert(rtos::config::port::nvic_priority_bits == d::port::nvic_priority_bits);
    static_assert(rtos::config::port::fault_record == d::port::fault_record);
    static_assert(rtos::config::wifi::power_save_awake_ms == d::wifi::power_save_awake_ms);
    static_assert(rtos::config::w5500::rx_burst == d::w5500::rx_burst);
    static_assert(rtos::config::onewire::uart_reset_baud == d::onewire::uart_reset_baud);
    static_assert(rtos::config::onewire::slot_us == d::onewire::slot_us);
    SUCCEED();
}

TEST(AppConfig, DefaultConfigsCarryTheApplicationValues) {
    static_assert(rtos::DefaultConfig::max_threads == 6);
    static_assert(!rtos::run_statistics_of<rtos::DefaultConfig>());
    struct Partial {};  // a config without run_statistics: the application's value
    static_assert(!rtos::run_statistics_of<Partial>());
    static_assert(rtos::net::DefaultStackConfig::tcp_connections == 9);
    static_assert(rtos::net::DefaultStackConfig::address_check == rtos::net::AddressCheck::none);
    // the Wi-Fi station's power save settings (rtos/wifi/power_save.hpp)
    constexpr rtos::wifi::PowerSaveConfig ps{};
    static_assert(ps.mode == rtos::wifi::PowerSave::max_modem && ps.listen_interval == 5);
    static_assert(ps.announced_listen_interval() == 5);
    SUCCEED();
}

TEST(AppConfig, ClassesBuiltFromTheDefaultsUseThem) {
    using Stack = rtos::net::Stack<rtos::net::PacketPool<32>>;
    static_assert(Stack::TcpLayer::max_connections == 9);
    static_assert(Stack::probe_num == 0);  // AddressCheck::none
    static_assert(Stack::has_ipv6);
    static_assert(Stack::Ipv6Layer::dup_addr_detect_transmits == 0);
    static_assert(rtos::net::DhcpClient<Stack>::retry_initial_ms == d::net::dhcp_retry_initial_ms);
    rtos::net::PacketPool<32> pool;
    Stack stack{pool};
    EXPECT_EQ(stack.interface_count(), 0u);
}

}  // namespace
