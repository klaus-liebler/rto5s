// SPDX-License-Identifier: MIT
//
// ESP32-S3 web device over Wi-Fi (docs/esp32s3.md): Espressif's Wi-Fi libraries on the rto5s
// adapter, the station as the stack's NetDriver (wifi::Station), and rto5s' network services in
// one network thread (NetRuntime):
//
//   Wi-Fi   WPA2-Personal station; connects again after every loss of the access point
//   DHCP    address, router and DNS from the access point's network
//   mDNS    esp32s3.local
//   HTTPS   https://esp32s3.local/ : a status page (TLS 1.3, ECDSA P-256 certificate of the
//           project CA), /api/status as JSON
//
// SSID and passphrase are the build tree's cache variables RTOS_WIFI_SSID/RTOS_WIFI_PASSWORD
// (apps/esp32s3/CMakeLists.txt), never in the repository.
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <string_view>

#include "rtos/net/dhcp.hpp"
#include "rtos/net/https_server.hpp"
#include "rtos/net/mdns.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/net/tls.hpp"
#include "rtos/net/tls_memory.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/esp32s3/wifi/station.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;
namespace net = rtos::net;

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 12;
};
using Kernel = rtos::Kernel<rtos::port::xtensa::XtensaPort, Config>;

/// Wi-Fi threads take rto5s priorities 4..15; the network thread runs below them (16).
struct WifiConfig {
    static constexpr std::size_t heap_bytes = 96 * 1024;
    static constexpr std::uint8_t base_priority = 4;
    static constexpr std::uint8_t lowest_priority = 15;
    static constexpr unsigned log_level = 2;  // errors and warnings
    static constexpr unsigned max_tx_power_dbm = 20;
};

constexpr s3::clock::ClockTree clocks{};

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)
RTOS_ESP32S3_WIFI_BIND(kernel, WifiConfig)

extern "C" int esp_wifi_sta_get_rssi(int* rssi);

namespace {

using Adapter = rtos_esp32s3_wifi_adapter;

// ---- compiled-in assets (C++26 #embed) ----------------------------------------------------
constexpr unsigned char server_certificate[] = {
#embed "server.der"
};
constexpr unsigned char server_private_key[] = {
#embed "server.key.der"
};

template <std::size_t N>
std::span<const std::byte> as_span(const unsigned char (&a)[N]) {
    return {reinterpret_cast<const std::byte*>(a), N};
}
template <std::size_t N>
constexpr std::span<const std::byte> text_span(const char (&s)[N]) {
    return {reinterpret_cast<const std::byte*>(s), N - 1};
}

constexpr char index_html[] = R"html(<!doctype html>
<html lang="de"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>rto5s ESP32-S3</title>
<style>body{font-family:system-ui,sans-serif;margin:2em;max-width:36em}
td{padding:.2em 1em .2em 0}td:first-child{color:#666}</style></head>
<body><h1>rto5s auf dem ESP32-S3</h1>
<p>WLAN-Station mit Espressifs Bibliotheken auf dem rto5s-Adapter, IP-Stack und HTTPS von rto5s.</p>
<table id="t"></table>
<script>
const names={uptime_s:"Laufzeit (s)",ip:"IP-Adresse",mac:"MAC",rssi_dbm:"Signal (dBm)",
reconnects:"Neu verbunden",rx_frames:"Rahmen empfangen",tx_frames:"Rahmen gesendet",
wifi_heap_peak:"WLAN-Heap Spitze (B)",tls_pool_peak:"TLS-Pool Spitze (B)",handshakes:"TLS-Handshakes"};
async function update(){try{const s=await (await fetch("/api/status")).json();
document.getElementById("t").innerHTML=Object.keys(names).map(k=>
"<tr><td>"+names[k]+"</td><td>"+s[k]+"</td></tr>").join("");}catch(e){}}
update();setInterval(update,2000);
</script></body></html>
)html";

// ---- network ---------------------------------------------------------------------------
using Pool = net::PacketPool<32>;
struct NetConfig : net::DefaultStackConfig {
    static constexpr std::size_t interfaces = 1;
};
using Stack = net::Stack<Pool, NetConfig>;
using Station = wifi::Station<Pool>;
static_assert(Station::rx_slots_leave_buffers(wifi::default_init_config(nullptr, {}).dynamic_rx_buf_num));
constexpr std::size_t max_https_sessions = 4;
using Server = net::HttpsServer<Stack, max_https_sessions>;

Pool packet_pool;
alignas(Station) std::array<std::byte, sizeof(Station)> station_storage;
Station* station = nullptr;  // built with the MAC from eFuse
Stack stack{packet_pool};
constexpr net::InterfaceId wifi_if = 0;

// wolfSSL's static pool: the bucket sizes of apps/net (the largest requests of a TLS 1.3 server
// session, measured there), counts for 4 sessions and 2 concurrent handshakes.
constexpr std::array<std::uint32_t, 8> tls_bucket_sizes{64, 128, 256, 512, 1024, 2176, 5632, 16704};
constexpr std::array<std::uint32_t, 8> tls_bucket_counts{40, 16, 24, 6, 4, 10, 3, 1};
alignas(16) std::array<std::byte, 88 * 1024> tls_memory;
net::TlsServerContext tls_context;

const std::array<net::HttpResource, 1> resources{{
    {"/", "text/html; charset=utf-8", "", text_span(index_html)},
}};
const Server::WebSocketHandler no_websocket{};
Server server{stack, tls_context, resources, "/ws", no_websocket};

net::MdnsResponder<Stack> mdns{stack, "esp32s3"};

net::Ipv4Address leased{};
void on_bound(void*, const net::DhcpLease& lease, bool renewed) noexcept;
void on_lost(void*) noexcept { con::write("[net] dhcp: lease lost\n"); }
const net::DhcpClient<Stack>::Handler dhcp_handler{nullptr, &on_bound, &on_lost, nullptr};
net::DhcpClient<Stack> dhcp{stack, wifi_if, "esp32s3", dhcp_handler};

net::NetRuntime<Stack> runtime{stack};
Kernel::Thread net_thread;
alignas(16) std::array<std::byte, 24 * 1024> net_stack;
constexpr std::size_t slot_wake = 0;

void wake_network(void* = nullptr) noexcept { kernel.notify(net_thread, slot_wake, 1); }

// ---- console helpers -------------------------------------------------------------------
void print_ip(net::Ipv4Address a) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        con::write_dec((a.value >> shift) & 0xFF);
        if (shift != 0) {
            con::put('.');
        }
    }
}

void on_bound(void*, const net::DhcpLease& lease, bool renewed) noexcept {
    leased = lease.config.address;
    con::write(renewed ? "[net] dhcp: renewed " : "[net] dhcp: bound ");
    print_ip(leased);
    con::write(", https://esp32s3.local/\n");
}

// ---- Wi-Fi link: connect, and connect again after every loss -----------------------------
/// A service of the network thread: the Wi-Fi task reports connect/disconnect as events; a lost
/// access point (out of range, a reset station whose PMF association the AP still held, reason
/// 9/203/205) is connected again after a pause that doubles up to 30 s.
class WifiLink {
public:
    void on_event(std::int32_t id) noexcept {
        if (id == wifi::wifi_event_sta_connected) {
            connected_ = true;
        } else if (id == wifi::wifi_event_sta_disconnected) {
            connected_ = false;
            lost_ = true;
        }
    }

    void begin() noexcept { (void)wifi::esp_wifi_connect(); }

    void service() noexcept {
        const std::uint32_t now = stack.now_ms();
        if (connected_) {
            backoff_ms_ = 1000;
            due_ = 0;
            return;
        }
        if (lost_) {
            lost_ = false;
            due_ = now + backoff_ms_;
            if (due_ == 0) {
                due_ = 1;
            }
            backoff_ms_ = backoff_ms_ * 2 > 30'000 ? 30'000 : backoff_ms_ * 2;
        }
        if (due_ != 0 && rtos::reached(now, due_)) {
            due_ = 0;
            ++reconnects_;
            con::write("[wifi] connecting again\n");
            (void)wifi::esp_wifi_connect();
        }
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept { return due_; }
    [[nodiscard]] bool connected() const noexcept { return connected_; }
    [[nodiscard]] std::uint32_t reconnects() const noexcept { return reconnects_; }

private:
    volatile bool connected_ = false;
    volatile bool lost_ = false;
    std::uint32_t due_ = 0;
    std::uint32_t backoff_ms_ = 1000;
    std::uint32_t reconnects_ = 0;
};
WifiLink link;

void on_wifi_event(const char*, std::int32_t id, const void*, std::size_t) {
    if (station != nullptr) {
        station->on_event(id);
    }
    link.on_event(id);
    if (id == wifi::wifi_event_sta_connected) {
        con::write("[wifi] connected\n");
    } else if (id == wifi::wifi_event_sta_disconnected) {
        con::write("[wifi] disconnected\n");
    }
    wake_network();
}

// ---- /api/status ---------------------------------------------------------------------
class Json {
public:
    explicit Json(Server::ApiResponse& r) noexcept : r_(r) { r_.write("{"); }
    void number(std::string_view key, std::int64_t v) noexcept {
        std::array<char, 24> buf{};
        const auto end = std::to_chars(buf.data(), buf.data() + buf.size(), v).ptr;
        field(key);
        r_.write(std::string_view(buf.data(), static_cast<std::size_t>(end - buf.data())));
    }
    void text(std::string_view key, std::string_view v) noexcept {
        field(key);
        r_.write("\"");
        r_.write(v);
        r_.write("\"");
    }
    void end() noexcept { r_.write("}"); }

private:
    void field(std::string_view key) noexcept {
        r_.write(first_ ? "\"" : ",\"");
        first_ = false;
        r_.write(key);
        r_.write("\":");
    }
    Server::ApiResponse& r_;
    bool first_ = true;
};

Server::ApiResult api_begin(void*, const Server::ApiRequest& request, Server::ApiResponse& response) noexcept {
    if (request.method != "GET" || request.path != "/api/status") {
        response.status = "404 Not Found";
        response.write("{}");
        return Server::ApiResult::Done;
    }
    std::array<char, 16> ip{};
    std::size_t n = 0;
    for (int shift = 24; shift >= 0; shift -= 8) {
        n = static_cast<std::size_t>(std::to_chars(ip.data() + n, ip.data() + ip.size(), (leased.value >> shift) & 0xFF).ptr -
                                     ip.data());
        if (shift != 0) {
            ip[n++] = '.';
        }
    }
    std::array<char, 17> mac{};
    constexpr char hex[] = "0123456789abcdef";
    const net::MacAddress m = station->mac();
    for (std::size_t i = 0; i < 6; ++i) {
        const auto b = std::to_integer<unsigned>(m.octets[i]);
        mac[i * 3] = hex[b >> 4];
        mac[i * 3 + 1] = hex[b & 15];
        if (i != 5) {
            mac[i * 3 + 2] = ':';
        }
    }
    int rssi = 0;
    if (!link.connected() || esp_wifi_sta_get_rssi(&rssi) != 0) {
        rssi = 0;
    }
    const auto st = station->stats();
    Json j(response);
    j.number("uptime_s", kernel.now() / 1000);
    j.text("ip", std::string_view(ip.data(), n));
    j.text("mac", std::string_view(mac.data(), mac.size()));
    j.number("rssi_dbm", rssi);
    j.number("reconnects", link.reconnects());
    j.number("rx_frames", st.rx_frames);
    j.number("tx_frames", st.tx_frames);
    j.number("wifi_heap_peak", static_cast<std::int64_t>(Adapter::heap_stats().high_water));
    j.number("tls_pool_peak", net::tls_pool_stats().peak_bytes);
    j.number("handshakes", net::TlsServerContext::stats().handshakes);
    j.end();
    return Server::ApiResult::Done;
}
const Server::ApiHandler api_handler{.context = nullptr, .prefix = "/api/", .begin = &api_begin};

bool rng_fill(std::span<std::byte> out) noexcept {
    // the hardware RNG; with the radio on its source is true RF noise (TRM, Random Number Generator)
    return g_wifi_osi_funcs._get_random(reinterpret_cast<std::uint8_t*>(out.data()), out.size()) == 0;
}

// ---- start-up ------------------------------------------------------------------------
bool start_wifi(std::uint8_t (&mac)[6]) {
    if (g_wifi_osi_funcs._read_mac(mac, 0) != 0) {
        con::write("[wifi] no MAC in eFuse\n");
        return false;
    }
    const wifi::wpa_crypto_funcs_t crypto{.size = sizeof(wifi::wpa_crypto_funcs_t), .version = wifi::crypto_version};
    const wifi::wifi_init_config_t config = wifi::default_init_config(&g_wifi_osi_funcs, crypto);
    if (wifi::esp_wifi_init_internal(&config) != 0) {
        con::write("[wifi] esp_wifi_init_internal failed\n");
        return false;
    }
    (void)wifi::esp_wifi_internal_set_log_level(static_cast<int>(WifiConfig::log_level));
    if (wifi::esp_supplicant_init() != 0 || wifi::esp_wifi_set_mode(wifi::wifi_mode_sta) != 0) {
        con::write("[wifi] supplicant or station mode failed\n");
        return false;
    }
    wifi::StaConfig sta{};
    constexpr std::string_view ssid = RTOS_WIFI_SSID;
    if constexpr (ssid.empty()) {
        con::write("[wifi] no network configured (cache variable RTOS_WIFI_SSID of the build tree)\n");
        return false;
    }
    constexpr std::string_view password = RTOS_WIFI_PASSWORD;
    static_assert(ssid.size() <= sizeof(sta.ssid) && password.size() < sizeof(sta.password));
    ssid.copy(reinterpret_cast<char*>(sta.ssid), ssid.size());
    password.copy(reinterpret_cast<char*>(sta.password), password.size());
    if (wifi::esp_wifi_set_config(wifi::wifi_if_sta, &sta) != 0 || wifi::esp_wifi_start() != 0) {
        con::write("[wifi] configuration or start failed\n");
        return false;
    }
    return true;
}

void net_main(void*) {
    Adapter::start(kernel);
    Adapter::set_event_handler(&on_wifi_event);
    std::uint8_t mac[6];
    if (!start_wifi(mac)) {
        return;
    }
    station = ::new (station_storage.data())
        Station(packet_pool, net::MacAddress::from(mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]));
    if (!station->start(&wake_network, nullptr)) {
        con::write("[wifi] RX callback refused\n");
        return;
    }
    const net::InterfaceId id = stack.attach(*station);
    contract_assert(id == wifi_if);
    stack.set_random([](void*) noexcept { return static_cast<std::uint32_t>(g_wifi_osi_funcs._random()); }, nullptr);

    if (!net::TlsServerContext::initialize_library(
            &rng_fill, []() noexcept -> std::uint32_t { return kernel.now() / 1000; },
            []() noexcept { return s3::systimer::now32(); })) {
        con::write("[tls] library init failed\n");
        return;
    }
    net::tls_pool_tracking_start();
    if (const auto r = tls_context.init(tls_memory, {as_span(server_certificate), as_span(server_private_key)},
                                        static_cast<int>(max_https_sessions), {tls_bucket_sizes, tls_bucket_counts});
        r != net::TlsInitResult::Ok) {
        con::write("[tls] context init failed\n");
        return;
    }

    link.begin();
    (void)dhcp.start();
    (void)mdns.start();
    server.set_api(api_handler);
    (void)server.start(443);
    runtime.add(link, "wifi");
    runtime.add(dhcp, "dhcp");
    runtime.add(mdns, "mdns");
    runtime.add(server, "https");
    con::write("[net] services up: dhcp, mdns esp32s3.local, https\n");
    for (;;) {
        const std::uint32_t wake = runtime.run_once(kernel.now());
        (void)kernel.notify_wait(slot_wake, runtime.sleep_ms(wake, kernel.now()));
    }
}

}  // namespace

int main() {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    con::write("\nrto5s web device - ESP32-S3 over Wi-Fi\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(net_thread, {.name = "net", .entry = &net_main, .stack = net_stack, .priority = 16});
    kernel.start();
}
