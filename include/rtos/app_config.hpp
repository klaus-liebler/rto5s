// SPDX-License-Identifier: MIT
//
// Application configuration of rto5s (docs/configuration.md).
//
// An application sets the values it wants to change in its own header `rto5s_config.hpp`, as
// constexpr variables in the namespaces `rto5s_config::<area>`:
//
//     // apps/my_app/config/rto5s_config.hpp
//     #pragma once
//     namespace rto5s_config::net {
//     inline constexpr auto address_check = rtos::net::AddressCheck::none;
//     inline constexpr std::size_t tcp_connections = 8;
//     }
//     namespace rto5s_config::kernel {
//     inline constexpr std::size_t max_threads = 6;
//     }
//
// The header's directory goes on the application's include path (CMake: `rtos_add_firmware(...
// CONFIG <dir>)` or `rtos_app_config(<target> <dir>)`); without it every value keeps its default.
// The header needs no includes of its own: the types of the values (AddressCheck, ...) are declared
// here before it is read.
//
// How a value the application leaves out falls back to the default ("weak" constants, standard
// C++): rto5s declares its defaults in `rtos::config::defaults::<area>` and nominates that namespace
// with a using-directive in `rto5s_config::<area>`. Qualified lookup of `rto5s_config::net::x`
// finds the application's own `x` first; only when the namespace declares none does it look into
// the nominated defaults ([namespace.qual]). rto5s reads the result once, converted to the value's
// type and checked with static_assert, as `rtos::config::<area>::x`.
//
// One configuration per program: every translation unit that reads these values must see the same
// header. rto5s's static libraries (compiled once per build tree, for all applications) therefore
// never include this header - CMake marks their sources with RTOS_LIBRARY_TU, which stops the build
// here; everything that depends on the configuration is header code compiled in the application.
#pragma once

#include <cstddef>
#include <cstdint>

#ifdef RTOS_LIBRARY_TU
#error "rto5s static library sources are shared by all applications of a build tree and must not depend on the application configuration (rtos/app_config.hpp)"
#endif

// ---- types of configuration values (usable in rto5s_config.hpp) ---------------------------------
namespace rtos::net {
/// How Stack::claim_address() checks an address before it uses it (stack.hpp).
enum class AddressCheck : std::uint8_t { none, quick, rfc5227 };
}  // namespace rtos::net
namespace rtos::wifi {
/// Power save of a Wi-Fi station (rtos/wifi/link.hpp, docs/networking.md "Wi-Fi power save"):
/// none = the receiver is always on; min_modem = the radio sleeps between the AP's DTIM beacons;
/// max_modem = it sleeps for up to listen_interval beacons (group frames of the DTIMs in between
/// are missed when the DTIM period does not divide the listen interval).
enum class PowerSave : std::uint8_t { none, min_modem, max_modem };
}  // namespace rtos::wifi
namespace rtos::devices {
/// Which frames the W5500 passes on besides its own unicast and broadcast (rtos/devices/w5500.hpp):
/// own = none; multicast = multicast too (mDNS, IPv6, SSDP: the stack picks its groups);
/// all = every frame on the wire (promiscuous).
enum class W5500Filter : std::uint8_t { own, multicast, all };
}  // namespace rtos::devices

// ---- the application's values ---------------------------------------------------------------------
#if __has_include(<rto5s_config.hpp>)
#include <rto5s_config.hpp>
#endif

// ---- defaults -------------------------------------------------------------------------------------
namespace rtos::config::defaults {

namespace kernel {
/// Application threads (the kernel-owned idle thread is extra).
inline constexpr std::size_t max_threads = 16;
/// Priority levels; 0 is the most urgent, the least urgent one is the idle thread's.
inline constexpr std::size_t priority_levels = 32;
/// Task-notification slots per thread (FreeRTOS: configTASK_NOTIFICATION_ARRAY_ENTRIES).
inline constexpr std::size_t notify_slots = 4;
/// Buckets of the timeout wheel (power of two).
inline constexpr std::size_t timer_wheel_slots = 32;
/// Stack of the idle thread in bytes.
inline constexpr std::size_t idle_stack_bytes = 512;
/// now() at start; a value just below the 32-bit wrap shows wrap-around bugs within seconds.
inline constexpr std::uint32_t initial_tick = 0;
/// Per-thread run_count and run_cycles (a task monitor reads them); false saves the work per switch.
inline constexpr bool run_statistics = true;
}  // namespace kernel

namespace port {
/// Cortex-M: priority bits the NVIC implements (STM32H5/G4/H7/F1/F4: 4, 16 levels).
inline constexpr unsigned nvic_priority_bits = 4;
/// Cortex-M: interrupts with a priority value below this are never masked by the kernel (they
/// must not call the kernel); those from it on may (BASEPRI).
inline constexpr unsigned kernel_interrupt_priority = 5;
/// Cortex-M: the hardware stops a stack overflow. M4/M7: an MPU region at the end of the running
/// thread's stack (up to 64 bytes of each stack); M33: MSPLIM for the interrupt stack (the threads'
/// PSPLIM is always set). No effect on a core without either (Cortex-M3 of the STM32F1).
inline constexpr bool stack_guard = true;
/// Cortex-M: a fault leaves a record for the next start (rtos/port/cortex_m/fault_record.hpp).
inline constexpr bool fault_record = true;
}  // namespace port

namespace net {
/// ARP probing of a new address (RFC 5227) before it is used: quick = two probes, ~0.3 s (the
/// ESP-IDF default, CONFIG_LWIP_DHCP_DOES_ARP_CHECK); rfc5227 = 4-8 s (lwIP's ACD, upstream
/// default with DHCP); none = take it at once.
inline constexpr rtos::net::AddressCheck address_check = rtos::net::AddressCheck::quick;
/// Interfaces the stack can attach.
inline constexpr std::size_t interfaces = 2;
/// ARP cache entries per interface (lwIP ARP_TABLE_SIZE: 10).
inline constexpr std::size_t arp_entries = 8;
/// Lifetime of an ARP cache entry (lwIP ARP_MAXAGE: 300 s).
inline constexpr std::uint32_t arp_ttl_ms = 300'000;
/// RFC 826 merge (learn from any ARP packet) instead of replies to own requests only.
inline constexpr bool arp_trust_unsolicited = false;
/// Gratuitous ARP for every configured address at this interval, 0 = only when the address is
/// taken and when the link comes back (lwIP; ESP-IDF's LWIP_ESP_GRATUITOUS_ARP: 60 s).
inline constexpr std::uint32_t gratuitous_arp_interval_ms = 0;
/// Multicast groups per interface.
inline constexpr std::size_t multicast_groups = 2;
inline constexpr std::size_t udp_sockets = 4;
/// Subscribers of stack events (link, address).
inline constexpr std::size_t event_handlers = 8;
inline constexpr std::size_t tcp_connections = 4;
inline constexpr std::size_t tcp_listeners = 2;
/// Transmit and receive segments per connection (the receive window is tcp_rx_segments x MSS).
inline constexpr std::size_t tcp_tx_segments = 4;
inline constexpr std::size_t tcp_rx_segments = 4;
/// Bulk connections (TcpConnectionBase::set_bulk) sending at the same time; 0 = no limit.
inline constexpr std::size_t tcp_bulk_connections = 0;
inline constexpr std::uint16_t tcp_mss = 1460;
inline constexpr std::uint32_t tcp_time_wait_ms = 2000;
/// FIN_WAIT_2 without the peer's FIN: give up (RST) after this time.
inline constexpr std::uint32_t tcp_fin_wait2_ms = 15'000;
/// TCP keepalive (RFC 1122 4.2.3.6) on every connection; per connection: set_keepalive().
/// lwIP: off (LWIP_TCP_KEEPALIVE 0), idle 2 h, 75 s between probes, 9 probes.
inline constexpr bool tcp_keepalive = false;
inline constexpr std::uint32_t tcp_keepalive_idle_ms = 7'200'000;
inline constexpr std::uint32_t tcp_keepalive_interval_ms = 75'000;
inline constexpr std::uint8_t tcp_keepalive_probes = 9;
/// Pool buffers only the receive path may take (stack.hpp, "Buffer budget").
inline constexpr std::size_t rx_reserve = 8;
/// DHCP retransmission (DISCOVER, REQUEST): first wait, doubled up to the maximum (+-1 s random).
/// lwIP: 2 s doubling to 60 s (RFC 2131 4.1 suggests 4 s up to 64 s).
inline constexpr std::uint32_t dhcp_retry_initial_ms = 2000;
inline constexpr std::uint32_t dhcp_retry_max_ms = 60'000;
/// Link-local address (169.254/16, RFC 3927) when DHCP gets no answer after dhcp_autoip_tries
/// DISCOVERs; DHCP goes on and replaces it when a server answers. lwIP: off
/// (LWIP_DHCP_AUTOIP_COOP 0), 9 tries (LWIP_DHCP_AUTOIP_COOP_TRIES).
inline constexpr bool dhcp_autoip = false;
inline constexpr std::uint8_t dhcp_autoip_tries = 9;
/// IPv6 (ipv6.hpp); false: an IPv4-only stack without any IPv6 code or tables (lwIP: LWIP_IPV6 0).
inline constexpr bool ipv6 = false;
inline constexpr std::size_t ipv6_addresses = 4;     ///< per interface, the link-local one included
inline constexpr std::size_t neighbor_entries = 8;   ///< per interface
inline constexpr std::size_t ipv6_prefixes = 4;      ///< on-link prefixes per interface
inline constexpr std::size_t ipv6_routers = 2;       ///< default routers per interface
inline constexpr std::size_t ipv6_destinations = 4;  ///< destination cache: path MTUs, redirects
inline constexpr std::size_t ipv6_reassembly = 1;    ///< datagrams reassembled at the same time
/// Duplicate address detection (RFC 4862): neighbor solicitations per address, 0 = none
/// (lwIP LWIP_IPV6_DUP_DETECT_ATTEMPTS: 1).
inline constexpr std::uint8_t ipv6_dad_transmits = 1;
/// RFC 4861 learning from every NS and unsolicited NA instead of solicited NAs only.
inline constexpr bool nd_trust_unsolicited = false;
/// TTL of the mDNS host records (RFC 6762 10: 120 s).
inline constexpr std::uint32_t mdns_ttl_s = 120;
}  // namespace net

namespace wifi {
/// Station power save (ESP-IDF's default: WIFI_PS_MIN_MODEM). Only a radio that can switch its
/// receiver off (concept rtos::wifi::PowerRadio) uses it, and only while no access point of the
/// same radio is open.
inline constexpr rtos::wifi::PowerSave power_save = rtos::wifi::PowerSave::min_modem;
/// Beacons between two wake-ups in max_modem, announced to the AP in the association request
/// (ESP-IDF: listen_interval 3).
inline constexpr std::uint8_t listen_interval = 3;
/// The station stays awake (PM 0 at the AP, frames come at once) this long after the last unicast
/// frame it sent or received (Linux mac80211: dynamic_ps_timeout).
inline constexpr std::uint32_t power_save_awake_ms = 100;
/// The radio comes on this long before the expected beacon (target beacon transmission time).
inline constexpr std::uint32_t power_save_wake_lead_ms = 3;
/// How long it waits for the beacon after its expected time before it counts it as missed.
inline constexpr std::uint32_t power_save_beacon_wait_ms = 10;
/// Buffered unicast frames: true = PS-Poll for each (11.2.3.6), false = a Null frame with PM 0
/// (the station is awake until power_save_awake_ms after the last frame).
inline constexpr bool power_save_ps_poll = true;
/// Asleep this long without sending, the station sends a Null frame (PM 1) at the next beacon it
/// listens to, so that the AP does not drop it as idle (ESP-IDF: ESP_WIFI_SLP_DEFAULT_MAX_ACTIVE_TIME).
inline constexpr std::uint32_t power_save_keepalive_ms = 10000;
/// The station's link is lost when nothing (beacon, data frame) came from the access point for this
/// long, or when the access point acknowledged none of its Null frames for this long (ESP-IDF:
/// beacon timeout 6 s, esp_wifi_set_inactive_time). 0: never.
inline constexpr std::uint32_t beacon_timeout_ms = 6000;
}  // namespace wifi

namespace spi {
/// SPI masters with DMA (stm32/spi_dma.hpp, esp32s3/spi.hpp): shorter transfers are polled. A sleep and
/// a wake-up take some microseconds, 64 bytes at 25 MHz take 20.
inline constexpr std::size_t dma_min_bytes = 64;
}  // namespace spi

namespace w5500 {
/// Frames the W5500 takes before the first one is on the wire. They wait in the chip's 16 KB
/// transmit memory, not in pool buffers: 10 of 1514 bytes fit, of shorter ones more.
inline constexpr std::size_t tx_frames = 16;
/// Frames handed to the stack per poll, then the other work of the network thread has its turn
/// (a 100 Mbit/s wire is faster than the SPI: without a limit a flood would never end the poll).
inline constexpr std::size_t rx_burst = 16;
/// Filter of the chip for received frames.
inline constexpr rtos::devices::W5500Filter filter = rtos::devices::W5500Filter::multicast;
}  // namespace w5500

namespace onewire {
// The native 1-Wire masters (rtos/devices/onewire_line.hpp checks the values against the DS18B20's
// limits). On a UART (STM32) the two baud rates of Maxim's application note 214 make all pulses:
inline constexpr std::uint32_t uart_reset_baud = 9600;
inline constexpr std::uint32_t uart_slot_baud = 115'200;
// With a pulse generator (ESP32-S3 RMT) every pulse has its own length in microseconds (application
// note 126; the reset pulse with a margin to the 480 us of the datasheet):
inline constexpr std::uint32_t reset_low_us = 500;
inline constexpr std::uint32_t reset_high_us = 500;
/// Low of a write-1 and a read slot.
inline constexpr std::uint32_t write1_low_us = 6;
/// A read slot whose low is at least this long is a 0.
inline constexpr std::uint32_t sample_us = 13;
inline constexpr std::uint32_t write0_low_us = 60;
inline constexpr std::uint32_t slot_us = 70;
}  // namespace onewire

}  // namespace rtos::config::defaults

// The fallback: a name the application does not declare is looked up in the defaults.
namespace rto5s_config {
namespace kernel {
using namespace rtos::config::defaults::kernel;
}
namespace port {
using namespace rtos::config::defaults::port;
}
namespace net {
using namespace rtos::config::defaults::net;
}
namespace wifi {
using namespace rtos::config::defaults::wifi;
}
namespace spi {
using namespace rtos::config::defaults::spi;
}
namespace w5500 {
using namespace rtos::config::defaults::w5500;
}
namespace onewire {
using namespace rtos::config::defaults::onewire;
}
}  // namespace rto5s_config

// ---- the values rto5s uses: typed and checked ------------------------------------------------------
namespace rtos::config {

namespace kernel {
namespace c = rto5s_config::kernel;
inline constexpr std::size_t max_threads = c::max_threads;
inline constexpr std::size_t priority_levels = c::priority_levels;
inline constexpr std::size_t notify_slots = c::notify_slots;
inline constexpr std::size_t timer_wheel_slots = c::timer_wheel_slots;
inline constexpr std::size_t idle_stack_bytes = c::idle_stack_bytes;
inline constexpr std::uint32_t initial_tick = c::initial_tick;
inline constexpr bool run_statistics = c::run_statistics;
// (the KernelConfig concept checks the ranges for every config, this one included)
}  // namespace kernel

namespace port {
namespace c = rto5s_config::port;
inline constexpr unsigned nvic_priority_bits = c::nvic_priority_bits;
inline constexpr unsigned kernel_interrupt_priority = c::kernel_interrupt_priority;
inline constexpr bool stack_guard = c::stack_guard;
inline constexpr bool fault_record = c::fault_record;
static_assert(nvic_priority_bits >= 2 && nvic_priority_bits <= 8, "rto5s_config::port::nvic_priority_bits: 2..8");
static_assert(kernel_interrupt_priority >= 1 && kernel_interrupt_priority < (1u << nvic_priority_bits),
              "rto5s_config::port::kernel_interrupt_priority: 1 .. 2^nvic_priority_bits - 1");
}  // namespace port

namespace net {
namespace c = rto5s_config::net;
inline constexpr rtos::net::AddressCheck address_check = c::address_check;
inline constexpr std::size_t interfaces = c::interfaces;
inline constexpr std::size_t arp_entries = c::arp_entries;
inline constexpr std::uint32_t arp_ttl_ms = c::arp_ttl_ms;
inline constexpr bool arp_trust_unsolicited = c::arp_trust_unsolicited;
inline constexpr std::uint32_t gratuitous_arp_interval_ms = c::gratuitous_arp_interval_ms;
inline constexpr std::size_t multicast_groups = c::multicast_groups;
inline constexpr std::size_t udp_sockets = c::udp_sockets;
inline constexpr std::size_t event_handlers = c::event_handlers;
inline constexpr std::size_t tcp_connections = c::tcp_connections;
inline constexpr std::size_t tcp_listeners = c::tcp_listeners;
inline constexpr std::size_t tcp_tx_segments = c::tcp_tx_segments;
inline constexpr std::size_t tcp_rx_segments = c::tcp_rx_segments;
inline constexpr std::size_t tcp_bulk_connections = c::tcp_bulk_connections;
inline constexpr std::uint16_t tcp_mss = c::tcp_mss;
inline constexpr std::uint32_t tcp_time_wait_ms = c::tcp_time_wait_ms;
inline constexpr std::uint32_t tcp_fin_wait2_ms = c::tcp_fin_wait2_ms;
inline constexpr bool tcp_keepalive = c::tcp_keepalive;
inline constexpr std::uint32_t tcp_keepalive_idle_ms = c::tcp_keepalive_idle_ms;
inline constexpr std::uint32_t tcp_keepalive_interval_ms = c::tcp_keepalive_interval_ms;
inline constexpr std::uint8_t tcp_keepalive_probes = c::tcp_keepalive_probes;
inline constexpr std::size_t rx_reserve = c::rx_reserve;
inline constexpr std::uint32_t dhcp_retry_initial_ms = c::dhcp_retry_initial_ms;
inline constexpr std::uint32_t dhcp_retry_max_ms = c::dhcp_retry_max_ms;
inline constexpr bool dhcp_autoip = c::dhcp_autoip;
inline constexpr std::uint8_t dhcp_autoip_tries = c::dhcp_autoip_tries;
inline constexpr bool ipv6 = c::ipv6;
inline constexpr std::size_t ipv6_addresses = c::ipv6_addresses;
inline constexpr std::size_t neighbor_entries = c::neighbor_entries;
inline constexpr std::size_t ipv6_prefixes = c::ipv6_prefixes;
inline constexpr std::size_t ipv6_routers = c::ipv6_routers;
inline constexpr std::size_t ipv6_destinations = c::ipv6_destinations;
inline constexpr std::size_t ipv6_reassembly = c::ipv6_reassembly;
inline constexpr std::uint8_t ipv6_dad_transmits = c::ipv6_dad_transmits;
inline constexpr bool nd_trust_unsolicited = c::nd_trust_unsolicited;
inline constexpr std::uint32_t mdns_ttl_s = c::mdns_ttl_s;
static_assert(interfaces >= 1, "rto5s_config::net::interfaces: at least 1");
static_assert(tcp_mss >= 536 && tcp_mss <= 1460, "rto5s_config::net::tcp_mss: 536..1460 (Ethernet)");
static_assert(dhcp_retry_initial_ms >= 1000 && dhcp_retry_initial_ms <= dhcp_retry_max_ms,
              "rto5s_config::net::dhcp_retry_*: 1 s <= initial <= max");
static_assert(!tcp_keepalive || (tcp_keepalive_idle_ms > 0 && tcp_keepalive_interval_ms > 0 && tcp_keepalive_probes > 0),
              "rto5s_config::net::tcp_keepalive_*: idle, interval and probes > 0");
static_assert(dhcp_autoip_tries >= 1, "rto5s_config::net::dhcp_autoip_tries: at least 1");
}  // namespace net

namespace wifi {
namespace c = rto5s_config::wifi;
inline constexpr rtos::wifi::PowerSave power_save = c::power_save;
inline constexpr std::uint8_t listen_interval = c::listen_interval;
inline constexpr std::uint32_t power_save_awake_ms = c::power_save_awake_ms;
inline constexpr std::uint32_t power_save_wake_lead_ms = c::power_save_wake_lead_ms;
inline constexpr std::uint32_t power_save_beacon_wait_ms = c::power_save_beacon_wait_ms;
inline constexpr bool power_save_ps_poll = c::power_save_ps_poll;
inline constexpr std::uint32_t power_save_keepalive_ms = c::power_save_keepalive_ms;
inline constexpr std::uint32_t beacon_timeout_ms = c::beacon_timeout_ms;
static_assert(beacon_timeout_ms == 0 || beacon_timeout_ms >= 3000,
              "rto5s_config::wifi::beacon_timeout_ms: 0 (never) or at least 3000 ms (a scan leaves the channel for 2 s)");
static_assert(listen_interval >= 1, "rto5s_config::wifi::listen_interval: at least 1 beacon");
static_assert(power_save_awake_ms >= 10, "rto5s_config::wifi::power_save_awake_ms: at least 10 ms");
static_assert(power_save_keepalive_ms >= 1000, "rto5s_config::wifi::power_save_keepalive_ms: at least 1000 ms");
static_assert(power_save_wake_lead_ms >= 1 && power_save_wake_lead_ms <= 50,
              "rto5s_config::wifi::power_save_wake_lead_ms: 1..50 ms");
static_assert(power_save_beacon_wait_ms >= 2 && power_save_beacon_wait_ms <= 100,
              "rto5s_config::wifi::power_save_beacon_wait_ms: 2..100 ms");
}  // namespace wifi

namespace spi {
namespace c = rto5s_config::spi;
inline constexpr std::size_t dma_min_bytes = c::dma_min_bytes;
static_assert(dma_min_bytes >= 8 && dma_min_bytes <= 4096, "rto5s_config::spi::dma_min_bytes: 8..4096");
}  // namespace spi

namespace w5500 {
namespace c = rto5s_config::w5500;
inline constexpr std::size_t tx_frames = c::tx_frames;
inline constexpr std::size_t rx_burst = c::rx_burst;
inline constexpr rtos::devices::W5500Filter filter = c::filter;
static_assert(tx_frames >= 1 && tx_frames <= 255, "rto5s_config::w5500::tx_frames: 1..255");
static_assert(rx_burst >= 1, "rto5s_config::w5500::rx_burst: at least 1");
}  // namespace w5500

namespace onewire {
namespace c = rto5s_config::onewire;
inline constexpr std::uint32_t uart_reset_baud = c::uart_reset_baud;
inline constexpr std::uint32_t uart_slot_baud = c::uart_slot_baud;
inline constexpr std::uint32_t reset_low_us = c::reset_low_us;
inline constexpr std::uint32_t reset_high_us = c::reset_high_us;
inline constexpr std::uint32_t write1_low_us = c::write1_low_us;
inline constexpr std::uint32_t sample_us = c::sample_us;
inline constexpr std::uint32_t write0_low_us = c::write0_low_us;
inline constexpr std::uint32_t slot_us = c::slot_us;
// (the limits: rtos/devices/onewire_line.hpp)
}  // namespace onewire

}  // namespace rtos::config
