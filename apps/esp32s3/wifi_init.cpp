// SPDX-License-Identifier: MIT
//
// ESP32-S3 Wi-Fi bring-up (docs/esp32s3.md, stage 4): Espressif's Wi-Fi libraries initialised on
// the rto5s adapter (port/esp32s3/wifi). Prints the station MAC, the result of
// esp_wifi_init_internal and what the libraries took from their heap, and ends with one line
//
//     SELFTEST RESULT: PASS (n/n)      or      SELFTEST RESULT: FAIL (k/n)
//
// No radio yet: the PHY is not initialised (phy_enable logs and returns), so this stops before
// esp_wifi_start().
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#if defined(RTOS_WIFI_SSID)
#include "rtos/net/dhcp.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/port/esp32s3/wifi/station.hpp"
#endif
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 12;
};
using Kernel = rtos::Kernel<rtos::port::xtensa::XtensaPort, Config>;

/// Wi-Fi threads take rto5s priorities 4..15 (FreeRTOS 24..13 and below); the application's own
/// threads decide where they stand relative to them.
struct WifiConfig {
    static constexpr std::size_t heap_bytes = 96 * 1024;
    static constexpr std::uint8_t base_priority = 4;
    static constexpr std::uint8_t lowest_priority = 15;
    static constexpr unsigned log_level = 3;  // errors, warnings, info
    static constexpr unsigned max_tx_power_dbm = 20;  // ESP-IDF's default
};

constexpr s3::clock::ClockTree clocks{};

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)
RTOS_ESP32S3_WIFI_BIND(kernel, WifiConfig)

namespace {

using Adapter = rtos_esp32s3_wifi_adapter;

unsigned passed = 0;
unsigned failed = 0;

void report(std::string_view name, bool ok) {
    con::write(ok ? "[wifi] PASS " : "[wifi] FAIL ");
    con::write_dec(passed + failed + 1);
    con::write(" ");
    con::write(name);
    con::write("\n");
    (ok ? passed : failed)++;
}

void print_mac(const std::uint8_t* m) {
    for (int i = 0; i < 6; ++i) {
        constexpr char hex[] = "0123456789abcdef";
        if (i != 0) {
            con::put(':');
        }
        con::put(hex[m[i] >> 4]);
        con::put(hex[m[i] & 15]);
    }
}

unsigned events = 0;
volatile bool connected = false;
volatile unsigned disconnects = 0;
void forward_to_station(std::int32_t id) noexcept;
void on_event(const char* base, std::int32_t id, const void* data, std::size_t) {
    ++events;
    forward_to_station(id);
    con::write("[wifi] event ");
    con::write(base);
    con::write(" ");
    con::write_dec(static_cast<std::uint32_t>(id));
    if (id == wifi::wifi_event_sta_connected) {
        const auto* e = static_cast<const wifi::StaConnectedHead*>(data);
        con::write(" connected to ");
        print_mac(e->bssid);
        con::write(" ch ");
        con::write_dec(e->channel);
        con::write(" authmode ");
        con::write_dec(static_cast<std::uint32_t>(e->authmode));
        connected = true;
    } else if (id == wifi::wifi_event_sta_disconnected) {
        const auto* e = static_cast<const wifi::StaDisconnected*>(data);
        con::write(" disconnected, reason ");
        con::write_dec(e->reason);
        connected = false;
        disconnects = disconnects + 1;
    }
    con::write("\n");
}

/// esp32s3_wifi_scan (the board, not QEMU: no radio model): start the station, which enables and
/// calibrates the PHY, and list the access points in range.
[[maybe_unused]] void scan() {
    int r = wifi::esp_wifi_set_mode(wifi::wifi_mode_sta);
    report("esp_wifi_set_mode(STA)", r == 0);
    const std::uint32_t t0 = rtos::port::esp32s3::systimer::now32();
    r = wifi::esp_wifi_start();
    const std::uint32_t start_ms = (rtos::port::esp32s3::systimer::now32() - t0) / 16'000;
    con::write("[wifi] esp_wifi_start = ");
    con::write_dec(static_cast<std::uint32_t>(r));
    con::write(" after ");
    con::write_dec(start_ms);
    con::write(" ms\n");
    report("esp_wifi_start returns ESP_OK (PHY calibrated)", r == 0);
    kernel.sleep(100);
    r = wifi::esp_wifi_scan_start(nullptr, true);
    report("blocking scan", r == 0);
    std::uint16_t count = 0;
    (void)wifi::esp_wifi_scan_get_ap_num(&count);
    con::write("[wifi] ");
    con::write_dec(count);
    con::write(" access points\n");
    alignas(8) std::array<std::byte, wifi::ap_record_capacity> record;
    for (std::uint16_t i = 0; i < count && wifi::esp_wifi_scan_get_ap_record(record.data()) == 0; ++i) {
        const auto* ap = reinterpret_cast<const wifi::ApRecordHead*>(record.data());
        con::write("[wifi]   ");
        print_mac(ap->bssid);
        con::write("  ch ");
        con::write_dec(ap->primary);
        con::write("  rssi -");
        con::write_dec(static_cast<std::uint32_t>(-ap->rssi));
        con::write("  ");
        con::write(std::string_view(reinterpret_cast<const char*>(ap->ssid)));
        con::write("\n");
    }
    report("at least one access point in range", count > 0);
}

Kernel::Thread main_thread;
constexpr std::size_t slot_wake = 0;

#if defined(RTOS_WIFI_SSID)
namespace net = rtos::net;
using Pool = net::PacketPool<24>;
using Stack = net::Stack<Pool>;
using Station = wifi::Station<Pool>;
Pool packet_pool;
Station* station = nullptr;  // created with the MAC from eFuse
alignas(Station) std::array<std::byte, sizeof(Station)> station_storage;
Stack stack{packet_pool};
volatile bool dhcp_bound = false;
net::Ipv4Address leased{};
void on_bound(void*, const net::DhcpLease& lease, bool) noexcept {
    leased = lease.config.address;
    dhcp_bound = true;
}
const net::DhcpClient<Stack>::Handler dhcp_handler{nullptr, &on_bound, nullptr, nullptr};
net::DhcpClient<Stack> dhcp{stack, 0, "rto5s-esp32s3", dhcp_handler};
net::NetRuntime runtime{stack, net::service<"dhcp">(dhcp)};

void forward_to_station(std::int32_t id) noexcept {
    if (station != nullptr) {
        station->on_event(id);
    }
}

void print_ip(net::Ipv4Address a) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        con::write_dec((a.value >> shift) & 0xFF);
        if (shift != 0) {
            con::put('.');
        }
    }
}

/// IP over the station: the driver attached to rto5s' stack, a DHCP lease, then the stack serves
/// (ICMP echo) for RTOS_WIFI_SERVE_MS so the bench can ping it.
void network(const std::uint8_t* mac) {
    station = ::new (station_storage.data())
        Station(packet_pool, net::MacAddress::from(mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]));
    report("station driver registered (esp_wifi_internal_reg_rxcb)",
           station->start([](void*) noexcept { kernel.notify(main_thread, slot_wake, 1); }, nullptr));
    station->on_event(connected ? wifi::wifi_event_sta_connected : wifi::wifi_event_sta_disconnected);
    const net::InterfaceId id = stack.attach(*station);
    report("station attached to the stack", id == 0);
    stack.set_random([](void*) noexcept { return g_wifi_osi_funcs._random(); }, nullptr);
    report("DHCP client started", runtime.start<"dhcp">());
    const rtos::Tick t0 = kernel.now();
    const rtos::Tick end = t0 + RTOS_WIFI_SERVE_MS;
    bool reported = false;
    while (static_cast<std::int32_t>(end - kernel.now()) > 0) {
        const std::uint32_t wake = runtime.run_once(kernel.now());
        (void)kernel.notify_wait(slot_wake, runtime.sleep_ms(wake, kernel.now()));
        if (dhcp_bound && !reported) {
            reported = true;
            con::write("[wifi] dhcp: bound ");
            print_ip(leased);
            con::write(" after ");
            con::write_dec(kernel.now() - t0);
            con::write(" ms, serving until the end\n");
        }
        if (!dhcp_bound && kernel.now() - t0 > 20'000) {
            break;
        }
    }
    report("DHCP lease from the access point's network", dhcp_bound);
    const auto st = station->stats();
    con::write("[wifi] frames rx ");
    con::write_dec(st.rx_frames);
    con::write(" tx ");
    con::write_dec(st.tx_frames);
    con::write(", rx dropped ");
    con::write_dec(st.rx_dropped);
    con::write(", pool empty ");
    con::write_dec(st.rx_pool_empty);
    con::write(", tx busy ");
    con::write_dec(st.tx_busy);
    con::write(", tx dropped ");
    con::write_dec(st.tx_dropped);
    con::write("\n");
    report("frames in both directions", st.rx_frames > 0 && st.tx_frames > 0);

    // The network thread stops receiving: the driver's ring fills, the libraries must keep RX
    // buffers for beacons (station.hpp), or the access point is lost after the beacon timeout.
    const unsigned before = disconnects;
    kernel.sleep(45'000);
    con::write("[wifi] ring full: ");
    con::write_dec(station->stats().rx_dropped - st.rx_dropped);
    con::write(" frames dropped while the network thread slept\n");
    report("link survives a stalled network thread (45 s)", connected && disconnects == before);
}
static_assert(Station::rx_slots_leave_buffers(wifi::default_init_config(nullptr, {}).dynamic_rx_buf_num));
#else
void forward_to_station(std::int32_t) noexcept {}
#endif

#if defined(RTOS_WIFI_SSID)
/// esp32s3_wifi_connect (the board): join the access point RTOS_WIFI_SSID with WPA2-Personal.
/// SSID and passphrase are build-tree cache variables (RTOS_WIFI_SSID/RTOS_WIFI_PASSWORD), never
/// in the repository.
void connect() {
    wifi::StaConfig config{};
    constexpr std::string_view ssid = RTOS_WIFI_SSID;
    constexpr std::string_view password = RTOS_WIFI_PASSWORD;
    static_assert(ssid.size() <= sizeof(config.ssid) && password.size() < sizeof(config.password));
    ssid.copy(reinterpret_cast<char*>(config.ssid), ssid.size());
    password.copy(reinterpret_cast<char*>(config.password), password.size());
    report("esp_wifi_set_config(STA)", wifi::esp_wifi_set_config(wifi::wifi_if_sta, &config) == 0);
    const std::uint32_t t0 = rtos::port::esp32s3::systimer::now32();
    report("esp_wifi_connect", wifi::esp_wifi_connect() == 0);
    // A station that was reset while associated finds the access point still holding its old,
    // PMF-protected association: the AP refuses the new one for a comeback time, then drops the
    // old one including its authentication and deauthenticates the retry (reason 9), and the
    // libraries report STA_DISCONNECTED. As in ESP-IDF's examples, the application connects again
    // (from its own thread: esp_wifi_connect waits for the Wi-Fi task).
    unsigned seen = disconnects;
    for (int attempt = 1; attempt <= 3 && !connected; ++attempt) {
        for (int i = 0; i < 300 && !connected && disconnects == seen; ++i) {
            kernel.sleep(100);
        }
        if (!connected && disconnects != seen) {
            seen = disconnects;
            con::write("[wifi] connecting again\n");
            kernel.sleep(1000);
            (void)wifi::esp_wifi_connect();
        }
    }
    const std::uint32_t ms = (rtos::port::esp32s3::systimer::now32() - t0) / 16'000;
    con::write("[wifi] connect took ");
    con::write_dec(ms);
    con::write(" ms\n");
    report("associated and 4-way handshake done (STA_CONNECTED)", connected);
    const unsigned at_connect = disconnects;
    kernel.sleep(5000);  // the connection holds (group key handshake, beacons)
    report("still connected after 5 s", connected && disconnects == at_connect);
}
#endif

alignas(16) std::array<std::byte, 16384> main_stack;

void main_entry(void*) {
    Adapter::start(kernel);
    Adapter::set_event_handler(&on_event);

    std::uint8_t mac[6];
    const bool mac_ok = g_wifi_osi_funcs._read_mac(mac, 0) == 0;
    con::write("[wifi] station MAC ");
    print_mac(mac);
    con::write("\n");
    const bool programmed = (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0;
    report("station MAC from eFuse (programmed, unicast)", mac_ok && programmed && (mac[0] & 1) == 0);

    const wifi::wpa_crypto_funcs_t crypto{.size = sizeof(wifi::wpa_crypto_funcs_t), .version = wifi::crypto_version};
    const wifi::wifi_init_config_t config = wifi::default_init_config(&g_wifi_osi_funcs, crypto);
    const int result = wifi::esp_wifi_init_internal(&config);
    con::write("[wifi] esp_wifi_init_internal = ");
    con::write_dec(static_cast<std::uint32_t>(result));
    con::write("\n");
    report("esp_wifi_init_internal returns ESP_OK", result == 0);
    (void)wifi::esp_wifi_internal_set_log_level(static_cast<int>(WifiConfig::log_level));
    report("esp_supplicant_init returns ESP_OK", wifi::esp_supplicant_init() == 0);

    kernel.sleep(100);  // the Wi-Fi task starts and settles
#if RTOS_WIFI_SCAN
    scan();
#endif
#if defined(RTOS_WIFI_SSID)
    connect();
    network(mac);
#endif
    const auto heap = Adapter::heap_stats();
    con::write("[wifi] heap: ");
    con::write_dec(static_cast<std::uint32_t>(heap.used));
    con::write(" bytes in ");
    con::write_dec(static_cast<std::uint32_t>(heap.allocations));
    con::write(" blocks, high water ");
    con::write_dec(static_cast<std::uint32_t>(heap.high_water));
    con::write(" of ");
    con::write_dec(static_cast<std::uint32_t>(heap.capacity));
    con::write(", ");
    con::write_dec(static_cast<std::uint32_t>(heap.failures));
    con::write(" failed\n");
    report("the libraries' heap was large enough", heap.failures == 0);

    con::write(failed == 0 ? "SELFTEST RESULT: PASS (" : "SELFTEST RESULT: FAIL (");
    con::write_dec(passed);
    con::write("/");
    con::write_dec(passed + failed);
    con::write(")\n");
    con::flush();
}

}  // namespace

int main() {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    con::write("\nrto5s Wi-Fi bring-up - ESP32-S3\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(main_thread, {.name = "main", .entry = &main_entry, .stack = main_stack, .priority = 20});
    kernel.start();
}
