# Configuration

rto5s is configured at compile time by the application: one header, `rto5s_config.hpp`, in the
application's own source tree. It sets constexpr values in the namespaces `rto5s_config::<area>`;
every value it leaves out keeps rto5s's default. No code generator, no macros, no Kconfig: the header
is plain C++ and the compiler checks every value.

## How to use it

The header sets only what differs from the defaults:

```cpp
// apps/my_app/config/rto5s_config.hpp
#pragma once

namespace rto5s_config::kernel {
inline constexpr std::size_t max_threads = 6;
}

namespace rto5s_config::net {
inline constexpr auto address_check = rtos::net::AddressCheck::none;
inline constexpr std::size_t tcp_connections = 8;
inline constexpr bool tcp_keepalive = true;
}
```

Its directory is the program's configuration directory in CMake:

```cmake
rtos_add_firmware(my_app SOURCES main.cpp LIBRARIES rtos_board_fcu rtos_tls CONFIG config)
# a host program or any other target:
rtos_app_config(my_tool config)
```

The header needs no includes. The types of the values (`rtos::net::AddressCheck`, `std::size_t`, ...)
are declared before rto5s reads it. A value of another type is converted: `int` for a `std::size_t`
is fine, a `bool` for an `AddressCheck` does not compile. rto5s checks the ranges with
`static_assert` (`kernel_interrupt_priority` below 2^`nvic_priority_bits`, `tcp_mss` 536..1460, the
kernel values through the `KernelConfig` concept).

The code uses the configuration through the defaults: `rtos::Kernel<Port>` (its `DefaultConfig`),
`rtos::net::Stack<Pool>` (its `DefaultStackConfig`), and the services built on the stack (DHCP, mDNS).
A program with two kernels or two stacks of different sizes, or a test, can still pass its own config
struct (`Stack<Pool, MyConfig>`, usually derived from `DefaultStackConfig`).

Several firmware variants from one source each get their own directory, for example
`apps/net_tap/config/product` and `apps/net_tap/config/conformance`, or `apps/kbench/config` and
`apps/kbench/config/lean`.

## How it works

`include/rtos/app_config.hpp` declares the value types, includes `<rto5s_config.hpp>` when the
include path has one (`__has_include`), and declares the defaults in
`rtos::config::defaults::<area>`. In each `rto5s_config::<area>` a using-directive nominates the
defaults:

```cpp
namespace rto5s_config::net { using namespace rtos::config::defaults::net; }
```

Qualified lookup of `rto5s_config::net::tcp_connections` finds the application's own declaration first;
only when the namespace declares none does it look into the nominated namespace (C++
[namespace.qual]). So the defaults behave like weak symbols, but at compile time. rto5s reads each
value once, converted to its type and checked, as `rtos::config::<area>::<name>`.

**One configuration per program.** Every translation unit that reads the values must see the same
header, or two of them would compile the same class differently. rto5s's static and object libraries
(`rtos_tls`, `rtos_opcua`, the port and board libraries, ...) are compiled once per build tree for all
of its programs, so their sources never depend on the configuration. CMake marks them with
`RTOS_LIBRARY_TU`, and `rtos/app_config.hpp` stops the build if one of them includes it. Everything
that depends on the configuration is header code, compiled in the application's own sources. The
Cortex-M port libraries therefore export only C functions (`rtos_port_start_first_thread`). Their
`port.hpp`, which reads the interrupt priorities, is compiled in the application.

A misspelled name in the header is not an error: it declares a new variable that nobody reads.
Compare the names with the table below.

## The values

### `rto5s_config::kernel`

| Value | Default | Meaning |
|---|---|---|
| `max_threads` | 16 | application threads (the idle thread is extra) |
| `priority_levels` | 32 | 0 is the most urgent; the lowest level is the idle thread's |
| `notify_slots` | 4 | task-notification slots per thread |
| `timer_wheel_slots` | 32 | buckets of the timeout wheel (power of two) |
| `idle_stack_bytes` | 512 | stack of the idle thread |
| `initial_tick` | 0 | `now()` at start (just below the 32-bit wrap: wrap-around bugs show at once) |
| `run_statistics` | true | per-thread run count and cycles (task monitor); false saves the work per switch |

### `rto5s_config::port` (Cortex-M)

| Value | Default | Meaning |
|---|---|---|
| `nvic_priority_bits` | 4 | priority bits of the NVIC (STM32H5, G4, H7, F1, F4: 4) |
| `kernel_interrupt_priority` | 5 | ISRs with a priority value below it are never masked by the kernel and must not call it |
| `stack_guard` | true | the hardware stops a stack overflow: Cortex-M4/M7 an MPU region at the end of the running thread's stack (up to 64 bytes of each stack), Cortex-M33 MSPLIM for the interrupt stack (the threads' PSPLIM is always set); no effect on the Cortex-M3 of the STM32F1 ([kernel](kernel.md#stack-overflow)) |
| `fault_record` | true | a fault leaves a record for the next start ([kernel](kernel.md#after-a-fault)) |

Both switched off, the image is the same, byte for byte, as before they existed (compared for 22
firmware images on the STM32H563, H743 and F103). Switched on, both together take 570 to 990 bytes of
flash and 72 to 80 bytes of RAM, plus the guard in each stack on the M4/M7; `stack_guard` adds five
instructions to a context switch on the M4/M7 - 9 cycles (22.5 ns at 400 MHz) on the STM32H743,
[measured](../performance_comparisons/RESULTS.md#cost-of-the-stack-guard) - and none on the M33;
`fault_record` adds none on any core.

### `rto5s_config::net`

Where lwIP has the same setting, the default follows lwIP: upstream `opt.h`, or ESP-IDF's Kconfig
where rto5s takes ESP-IDF's choice. The column names the lwIP option.

| Value | Default | lwIP | Meaning |
|---|---|---|---|
| `address_check` | `quick` | ESP-IDF `LWIP_DHCP_DOES_ARP_CHECK` (default; upstream lwIP: ACD with DHCP, `rfc5227`) | ARP probe before a new address is used: `quick` two probes, ~0.3 s; `rfc5227` 4-8 s; `none` at once |
| `interfaces` | 2 | | interfaces the stack can attach |
| `arp_entries` | 8 | `ARP_TABLE_SIZE` 10 | ARP cache entries per interface |
| `arp_ttl_ms` | 300 000 | `ARP_MAXAGE` 300 s | lifetime of an ARP entry |
| `arp_trust_unsolicited` | false | (lwIP merges) | RFC 826 merge instead of replies to own requests only ([security](security.md)) |
| `gratuitous_arp_interval_ms` | 0 | ESP-IDF `LWIP_ESP_GRATUITOUS_ARP`: 60 s | periodic gratuitous ARP; 0: only when an address is taken and when its link comes back (as lwIP does) |
| `multicast_groups` | 2 | | multicast groups per interface |
| `udp_sockets` | 4 | | UDP ports bound at a time; the services of the runtime are counted, too few is a compile error ([networking](networking.md#the-list-of-services)) |
| `event_handlers` | 8 | | subscribers of link and address events; checked like `udp_sockets` |
| `tcp_connections` | 4 | `MEMP_NUM_TCP_PCB` 5 | TCP connections (TIME_WAIT included) |
| `tcp_listeners` | 2 | | listening ports (HTTPS takes two: its redirect from port 80); checked like `udp_sockets` |
| `tcp_tx_segments`, `tcp_rx_segments` | 4, 4 | `TCP_WND` 4 x MSS | segments in flight / queued per connection; the receive window is `tcp_rx_segments` x MSS |
| `tcp_bulk_connections` | 0 | | bulk connections sending at a time ([fairness](networking.md)); 0 = no limit |
| `tcp_mss` | 1460 | `TCP_MSS` 536 (ESP-IDF 1440) | our MSS (Ethernet) |
| `tcp_time_wait_ms` | 2000 | 2 x `TCP_MSL` | TIME_WAIT; slots in TIME_WAIT are reused first anyway |
| `tcp_fin_wait2_ms` | 15 000 | | FIN_WAIT_2 without the peer's FIN: reset after this time |
| `tcp_keepalive` | false | `LWIP_TCP_KEEPALIVE` 0 | keepalive on every new connection; per connection `set_keepalive()` |
| `tcp_keepalive_idle_ms` | 7 200 000 | `TCP_KEEPIDLE_DEFAULT` | silence before the first probe |
| `tcp_keepalive_interval_ms` | 75 000 | `TCP_KEEPINTVL_DEFAULT` | between probes |
| `tcp_keepalive_probes` | 9 | `TCP_KEEPCNT_DEFAULT` | unanswered probes before the connection is closed (`Timeout`) |
| `rx_reserve` | 8 | | pool buffers only the receive path may take |
| `dhcp_retry_initial_ms`, `dhcp_retry_max_ms` | 2000, 60 000 | `DHCP_REQUEST_BACKOFF_SEQUENCE`: 2, 4, 8, 16, 32, 60 s | DHCP retransmission, doubled up to the maximum, ±1 s |
| `dhcp_autoip` | false | `LWIP_DHCP_AUTOIP_COOP` 0 | link-local address (169.254/16, RFC 3927) while no DHCP server answers |
| `dhcp_autoip_tries` | 9 | `LWIP_DHCP_AUTOIP_COOP_TRIES` 9 | DISCOVERs before the link-local address |
| `ipv6` | false | `LWIP_IPV6` 0 (ESP-IDF 1) | the IPv6 stack ([IPv6](ipv6.md)); false: no IPv6 code or tables |
| `ipv6_addresses`, `neighbor_entries`, `ipv6_prefixes`, `ipv6_routers`, `ipv6_destinations`, `ipv6_reassembly` | 4, 8, 4, 2, 4, 1 | | IPv6 tables per interface |
| `ipv6_dad_transmits` | 1 | `LWIP_IPV6_DUP_DETECT_ATTEMPTS` 1 | duplicate address detection: NS per address; 0 = none, the address is usable at once |
| `nd_trust_unsolicited` | false | | RFC 4861 learning from every NS and unsolicited NA |
| `mdns_ttl_s` | 120 | | TTL of the mDNS host records (RFC 6762) |

What the application decides at run time stays an API, as in lwIP: a static address
(`Stack::set_config`), the DHCP host name, the mDNS host name (`MdnsResponder`), and the lease of the
last run (`DhcpClient::start(previous)`: INIT-REBOOT for the old address, like ESP-IDF's
`LWIP_DHCP_RESTORE_LAST_IP`; the application keeps the lease where it likes, in RTC memory or NVS).
Values that differ per device (address, certificate, password) come from the board profile, never
from the configuration header.

### `rto5s_config::wifi`

The power save of a Wi-Fi station (`rtos::wifi::Link`; docs/esp32s3-wifi-open.md, "Power save").
It applies only with a radio that can switch its receiver off (`rtos::wifi::PowerRadio`, on the
ESP32-S3 `rtos::port::esp32s3::wifi::Radio`) and only while no access point runs on the same radio.
The column names ESP-IDF's counterpart.

| Value | Default | ESP-IDF | Meaning |
|---|---|---|---|
| `power_save` | `min_modem` | `esp_wifi_set_ps`: `WIFI_PS_MIN_MODEM` | `none`: receiver always on; `min_modem`: asleep between DTIM beacons; `max_modem`: asleep for up to `listen_interval` beacons |
| `listen_interval` | 3 | `wifi_sta_config_t::listen_interval` 3 | `max_modem`: beacons per wake-up, announced to the AP (other modes announce 10) |
| `power_save_awake_ms` | 100 | | awake (PM 0) after the last unicast frame sent or received |
| `power_save_wake_lead_ms` | 3 | | receiver on this long before the expected beacon |
| `power_save_beacon_wait_ms` | 10 | | wait for the beacon after its expected time, then count it as missed |
| `power_save_ps_poll` | true | | buffered unicast frames: a PS-Poll per frame; false: a Null frame with PM 0 |
| `beacon_timeout_ms` | 6000 | `esp_wifi_set_inactive_time` 6 s | the station's link is lost when nothing came from the AP, or no Null frame was acknowledged, for this long (0: never, else at least 3000); applies without power save as well |

### `rto5s_config::spi`

SPI masters with DMA: `SpiDmaMaster` on the STM32H5/H7, `SpiMaster` with a `dma_channel` on the ESP32-S3
([Devices](devices.md#spi-polling-or-dma-with-the-thread-asleep)). The drivers do not read this value
themselves: the application passes it as their template argument.

| Value | Default | Meaning |
|---|---|---|
| `dma_min_bytes` | 64 | shorter transfers are polled: a sleep and a wake-up cost more than the bytes take |

### `rto5s_config::w5500`

Defaults of the W5500 driver's template argument (`rtos::devices::W5500Config`, [W5500](w5500.md)).

| Value | Default | Meaning |
|---|---|---|
| `tx_frames` | 16 | frames that wait in the chip's transmit memory (16 KB) |
| `rx_burst` | 16 | frames handed to the stack per poll |
| `filter` | `multicast` | `own`, `multicast` or `all`: which frames the chip passes on besides its own and broadcast |

### `rto5s_config::onewire`

Pulses of the native 1-Wire masters ([Devices](devices.md#1-wire-without-a-bridge-chip)). Values outside
the DS18B20's limits stop the build (`rtos/devices/onewire_line.hpp`).

| Value | Default | Meaning |
|---|---|---|
| `uart_reset_baud` | 9600 | STM32: baud rate of the reset pulse (Maxim application note 214) |
| `uart_slot_baud` | 115200 | STM32: baud rate of the slots |
| `reset_low_us`, `reset_high_us` | 500, 500 | ESP32-S3: reset pulse, time for the presence pulse |
| `write1_low_us` | 6 | ESP32-S3: low of a write-1 and a read slot |
| `sample_us` | 13 | ESP32-S3: a read slot that is low for at least this long is a 0 |
| `write0_low_us` | 60 | ESP32-S3: low of a write-0 slot |
| `slot_us` | 70 | ESP32-S3: slot including the recovery time |

## What is not configured here

- **The board and the chip:** `RTOS_CHIP`, the chip package (`RTOS_STM32H563_PACKAGE`, ...),
  `RTOS_FCU_REVISION`, `RTOS_FCU_REV3_ON_NUCLEO` are properties of the hardware. The board package
  sets them in CMake, not the application.
- **What the build compiles:** `RTOS_SSH` decides whether wolfSSH and wolfSSL's Ed25519/SHA-512 are
  compiled at all, for every program of the tree (`rtos_wolfssl` is compiled once).
- **Emulation values of a preset:** the `RTOS_NET_*` cache variables of `fcu_net` (SNTP server, MQTT
  broker, static fallback address) differ between the `arm` and the `board` preset of the same
  sources; they stay preset cache variables (CLAUDE.md).
- **Application variants:** macros that choose between programs built from one source
  (`RTOS_WEATHER`, `FCU_NET_WS_ECHO`, `DISPLAY_DEMO_OLED`, ...) belong to the application, not to rto5s.
- **Peripherals:** a driver's configuration is its template argument (`UartConfig`, `rcc::ClockTree`, ...),
  computed and checked at compile time (CLAUDE.md, "Compile-time configuration").

## Tests

| Test | Checks |
|---|---|
| `AppConfigDefaults.*` (`tests/app_config_test.cpp`, rtos_tests) | without a header every value is its default; the network defaults follow lwIP |
| `app_config` (ctest, `tests/app_config/`) | a program with its own header: set values replace the defaults in `rtos::config`, `DefaultConfig`, `DefaultStackConfig` and the classes built from them, values left out keep their defaults, another value type is converted |
| `TcpTest.Keepalive*` (`net_test.cpp`) | keepalive off by default, probes after the idle time, close after the last unanswered probe, an answer restarts the idle time |
| `QuickClaimTest.SetConfigAndLinkUpAnnounceTheAddress`, `PeriodicGarpTest.*` (`net_test.cpp`) | gratuitous ARP on a new address and on link-up, periodically only when configured |
| `DhcpTest.DiscoverIsRetransmittedWithBackoff`, `DhcpTest.PreviousLease*`, `DhcpTest.NoLinkLocalAddressByDefault`, `DhcpAutoIpTest.*` (`dhcp_dns_test.cpp`) | lwIP's retransmission times, INIT-REBOOT with the last lease, the link-local fallback and its conflict handling |
