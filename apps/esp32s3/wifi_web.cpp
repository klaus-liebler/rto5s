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
// With RTOS_WEATHER (the firmware esp32s3_weather) it is a weather station: a Bosch BME280 on
// I2C0 (SCL GPIO4, SDA GPIO5, 100 kHz) measures every 2 s in forced mode, a service of the network
// thread (no second thread shares the reading); the page shows the values and the last 24 h
// (one sample per 10 min), /api/weather the current reading, /api/history?page=k the history.
//
// SSID and passphrase are the build tree's cache variables RTOS_WIFI_SSID/RTOS_WIFI_PASSWORD
// (apps/esp32s3/CMakeLists.txt), never in the repository.
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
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
#if RTOS_WEATHER
#include "rtos/devices/bme280.hpp"
#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/i2c.hpp"
#endif
#include "rtos/port/esp32s3/rng.hpp"
#include "rtos/port/esp32s3/wolfcrypt_accel.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/esp32s3/wifi/station.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"

#ifndef RTOS_WEATHER
#define RTOS_WEATHER 0
#endif

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;
namespace net = rtos::net;

namespace {

// Kernel and network stack settings: config/<app>/rto5s_config.hpp.
using Kernel = rtos::Kernel<rtos::port::xtensa::XtensaPort>;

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

#if RTOS_WEATHER
constexpr char index_html[] = R"html(<!doctype html>
<html lang="de"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>Wetterstation</title>
<style>body{font-family:system-ui,sans-serif;margin:2em;max-width:44em}
.v{display:flex;gap:2.5em;flex-wrap:wrap}.v div{font-size:2.2em}.v small{display:block;font-size:.4em;color:#666}
svg{width:100%;height:8em;background:#f6f6f6;margin-top:.3em}h2{font-size:1em;margin:1.4em 0 0;color:#444}
p.s{color:#666}</style></head>
<body><h1>Wetterstation</h1>
<div class="v"><div><small>Temperatur</small><span id="t">-</span> &deg;C</div>
<div><small>Luftfeuchte</small><span id="h">-</span> %</div>
<div><small>Luftdruck</small><span id="p">-</span> hPa</div></div>
<p class="s" id="s"></p>
<h2>Temperatur, letzte 24 h</h2><svg id="gt" viewBox="0 0 1000 200" preserveAspectRatio="none"></svg>
<h2>Luftfeuchte</h2><svg id="gh" viewBox="0 0 1000 200" preserveAspectRatio="none"></svg>
<h2>Luftdruck</h2><svg id="gp" viewBox="0 0 1000 200" preserveAspectRatio="none"></svg>
<p class="s">BME280 an I2C (SCL GPIO4, SDA GPIO5), rto5s auf dem ESP32-S3, HTTPS &uuml;ber WLAN.</p>
<script>
const $=i=>document.getElementById(i);
function plot(id,v,unit,dec){const g=$(id);if(v.length<2){g.innerHTML="";return;}
let lo=Math.min(...v),hi=Math.max(...v);if(hi-lo<1e-9){lo-=1;hi+=1;}const m=(hi-lo)*.1;lo-=m;hi+=m;
const x=i=>i*1000/143,y=a=>200-(a-lo)*200/(hi-lo),off=144-v.length;
g.innerHTML='<polyline fill="none" stroke="#c33" stroke-width="3" vector-effect="non-scaling-stroke" points="'+
v.map((a,i)=>x(i+off)+","+y(a)).join(" ")+'"/><text x="5" y="20" font-size="18">'+hi.toFixed(dec)+" "+unit+
'</text><text x="5" y="195" font-size="18">'+lo.toFixed(dec)+" "+unit+"</text>";}
async function history(){let d=[];for(let k=0;;++k){const r=await (await fetch("/api/history?page="+k)).json();
d=d.concat(r.d);if(d.length>=r.count||r.d.length==0)break;}
plot("gt",d.map(e=>e[0]/100),"\u00b0C",1);plot("gh",d.map(e=>e[2]/10),"%",0);plot("gp",d.map(e=>e[1]/10),"hPa",1);}
async function now(){try{const w=await (await fetch("/api/weather")).json();
if(!w.sensor){$("s").textContent="Kein BME280 gefunden (I2C-Fehler: "+w.i2c_errors+")";return;}
$("t").textContent=w.temperature_c.toFixed(1);$("h").textContent=w.humidity_pct.toFixed(0);
$("p").textContent=w.pressure_hpa.toFixed(1);
$("s").textContent="Sensor 0x"+w.sensor.toString(16)+", "+w.samples+" Messungen, Laufzeit "+w.uptime_s+" s";}catch(e){}}
now();history();setInterval(now,5000);setInterval(history,600000);
</script></body></html>
)html";
#else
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
#endif

// ---- network ---------------------------------------------------------------------------
using Pool = net::PacketPool<32>;
using Stack = net::Stack<Pool>;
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

#if RTOS_WEATHER
// ---- weather: BME280 on I2C0, measured by a service of the network thread -----------------
using I2c = s3::I2cMaster<s3::i2c0_hw, s3::I2cConfig{.frequency_hz = 100'000}>;
static_assert(rtos::devices::I2cController<I2c>);  // the interface of the STM32 drivers
constexpr auto i2c_pins = std::array{
    s3::gpio::peripheral_inout({4}, s3::gpio::InSignal::I2CEXT0_SCL, s3::gpio::OutSignal::I2CEXT0_SCL),
    s3::gpio::peripheral_inout({5}, s3::gpio::InSignal::I2CEXT0_SDA, s3::gpio::OutSignal::I2CEXT0_SDA),
};

/// One forced-mode measurement every 2 s (about 9 ms at 1x oversampling: the service returns in
/// between, an I2C transfer at most 3 ms: the 26 calibration bytes at 100 kHz); one sample per 10 min into a 24 h history.
class Weather {
public:
    static constexpr std::uint32_t period_ms = 2'000, history_period_ms = 600'000, retry_ms = 10'000;
    static constexpr std::size_t history_size = 144;

    void begin() noexcept {
        I2c::init();
        s3::gpio::configure<i2c_pins>();
        find();
    }

    void service() noexcept {
        const std::uint32_t now = stack.now_ms();
        if (due_ == 0 || !rtos::reached(now, due_)) {
            return;
        }
        if (!found_) {
            find();
            return;
        }
        if (!measuring_) {
            measuring_ = sensor_.start();
            errors_ += measuring_ ? 0 : 1;
            schedule(now + (measuring_ ? 10 : retry_ms));
            return;
        }
        const std::optional<bool> busy = sensor_.busy();
        if (busy == std::optional<bool>{true}) {
            schedule(now + 2);
            return;
        }
        measuring_ = false;
        const auto r = busy.has_value() ? sensor_.read() : std::nullopt;
        if (!r) {
            ++errors_;
            found_ = false;  // gone or the bus stuck: look for it again
            schedule(now + retry_ms);
            return;
        }
        last_ = *r;
        ++samples_;
        if (samples_ == 1 || rtos::reached(now, history_due_)) {
            history_due_ = now + history_period_ms;
            history_[history_next_] = *r;
            history_next_ = (history_next_ + 1) % history_size;
            history_count_ = history_count_ < history_size ? history_count_ + 1 : history_size;
        }
        schedule(now + period_ms);
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept { return due_; }

    [[nodiscard]] std::uint8_t address() const noexcept { return found_ ? sensor_.address() : 0; }
    [[nodiscard]] const rtos::devices::bme280::Reading& last() const noexcept { return last_; }
    [[nodiscard]] std::uint32_t samples() const noexcept { return samples_; }
    [[nodiscard]] std::uint32_t errors() const noexcept { return errors_; }
    [[nodiscard]] std::size_t history_count() const noexcept { return history_count_; }
    /// The i-th sample of the history, oldest first.
    [[nodiscard]] const rtos::devices::bme280::Reading& history(std::size_t i) const noexcept {
        return history_[(history_next_ + history_size - history_count_ + i) % history_size];
    }

private:
    void find() noexcept {
        found_ = sensor_.init();
        measuring_ = false;
        if (found_) {
            con::write("[weather] BME280 at ");
            con::write_hex(sensor_.address());
            con::put('\n');
        } else {
            ++errors_;
            con::write("[weather] no BME280 on I2C (SCL GPIO4, SDA GPIO5), last I2C error ");
            con::write_hex(I2c::last_error());
            con::put('\n');
        }
        schedule(stack.now_ms() + (found_ ? 1 : retry_ms));
    }
    void schedule(std::uint32_t at) noexcept { due_ = at == 0 ? 1 : at; }

    rtos::devices::Bme280<I2c> sensor_;
    bool found_ = false, measuring_ = false;
    std::uint32_t due_ = 0, history_due_ = 0, samples_ = 0, errors_ = 0;
    rtos::devices::bme280::Reading last_{};
    std::array<rtos::devices::bme280::Reading, history_size> history_{};
    std::size_t history_next_ = 0, history_count_ = 0;
};
Weather weather;
#endif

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
    /// `v` / 10^decimals as a decimal number.
    void fixed(std::string_view key, std::int64_t v, unsigned decimals) noexcept {
        std::int64_t scale = 1;
        for (unsigned i = 0; i < decimals; ++i) {
            scale *= 10;
        }
        std::array<char, 32> buf{};
        char* p = buf.data();
        if (v < 0) {
            *p++ = '-';
            v = -v;
        }
        p = std::to_chars(p, buf.data() + buf.size(), v / scale).ptr;
        if (decimals != 0) {
            *p++ = '.';
            const std::int64_t frac = v % scale;
            for (std::int64_t d = scale / 10; d != 0; d /= 10) {
                *p++ = static_cast<char>('0' + frac / d % 10);
            }
        }
        field(key);
        r_.write(std::string_view(buf.data(), static_cast<std::size_t>(p - buf.data())));
    }
    void raw(std::string_view key, std::string_view v) noexcept {
        field(key);
        r_.write(v);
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

#if RTOS_WEATHER
Server::ApiResult api_weather(Server::ApiResponse& response) noexcept {
    const auto& r = weather.last();
    Json j(response);
    j.number("sensor", weather.address());
    j.fixed("temperature_c", r.temperature_centi_c, 2);
    j.fixed("humidity_pct", static_cast<std::int64_t>(r.humidity_q10) * 100 / 1024, 2);
    j.fixed("pressure_hpa", r.pressure_centi_pa / 100, 2);
    j.number("samples", weather.samples());
    j.number("i2c_errors", weather.errors());
    j.number("uptime_s", kernel.now() / 1000);
    j.end();
    return Server::ApiResult::Done;
}

/// 16 samples per page (the response body holds 384 bytes): [centi-degC, hPa*10, %*10], oldest first.
Server::ApiResult api_history(std::string_view query, Server::ApiResponse& response) noexcept {
    constexpr std::size_t per_page = 16;
    std::size_t page = 0;
    if (query.starts_with("page=")) {
        (void)std::from_chars(query.data() + 5, query.data() + query.size(), page);
    }
    const std::size_t count = weather.history_count();
    Json j(response);
    j.number("interval_s", Weather::history_period_ms / 1000);
    j.number("count", static_cast<std::int64_t>(count));
    j.number("page", static_cast<std::int64_t>(page));
    std::array<char, per_page * 24 + 2> d{};
    std::size_t n = 0;
    d[n++] = '[';
    for (std::size_t i = page * per_page; i < count && i < (page + 1) * per_page; ++i) {
        const auto& s = weather.history(i);
        if (d[n - 1] != '[') {
            d[n++] = ',';
        }
        d[n++] = '[';
        n = static_cast<std::size_t>(std::to_chars(d.data() + n, d.data() + d.size(), s.temperature_centi_c).ptr - d.data());
        d[n++] = ',';
        n = static_cast<std::size_t>(std::to_chars(d.data() + n, d.data() + d.size(), (s.pressure_centi_pa + 500) / 1000).ptr - d.data());
        d[n++] = ',';
        n = static_cast<std::size_t>(std::to_chars(d.data() + n, d.data() + d.size(), (s.humidity_q10 * 10 + 512) / 1024).ptr - d.data());
        d[n++] = ']';
    }
    d[n++] = ']';
    j.raw("d", std::string_view(d.data(), n));
    j.end();
    return Server::ApiResult::Done;
}
#endif

Server::ApiResult api_begin(void*, const Server::ApiRequest& request, Server::ApiResponse& response) noexcept {
#if RTOS_WEATHER
    if (request.method == "GET" && request.path == "/api/weather") {
        return api_weather(response);
    }
    if (request.method == "GET" && request.path == "/api/history") {
        return api_history(request.query, response);
    }
#endif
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
    // the hardware RNG (RC_FAST noise, and RF noise with the radio on), 16 APB cycles per word
    s3::Rng<clocks>::fill(out);
    return true;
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

net::NetRuntime runtime{stack,
                        net::service<"wifi">(link),
                        net::service<"dhcp">(dhcp),
                        net::service<"mdns">(mdns),
#if RTOS_WEATHER
                        net::service<"https">(server),
                        net::service<"weather">(weather)};
#else
                        net::service<"https">(server)};
#endif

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
    if (!s3::wolfcrypt::enable_accelerators()) {  // SHA and AES-GCM on the units
        con::write("[tls] accelerators not registered\n");
    }
    net::tls_pool_tracking_start();
    if (const auto r = tls_context.init(tls_memory, {as_span(server_certificate), as_span(server_private_key)},
                                        static_cast<int>(max_https_sessions), {tls_bucket_sizes, tls_bucket_counts},
                                        net::TlsKeyExchange::P256Only);
        r != net::TlsInitResult::Ok) {
        con::write("[tls] context init failed\n");
        return;
    }

    link.begin();
    server.set_api(api_handler);
    if (!runtime.start<"dhcp">() || !runtime.start<"mdns">() || !runtime.start<"https">(443)) {
        con::write("[net] a service did not start\n");
    }
#if RTOS_WEATHER
    weather.begin();
#endif
    con::write("[net] services up: dhcp, mdns esp32s3.local, https\n");
    for (;;) {
        const std::uint32_t wake = runtime.run_once(kernel.now());
        (void)kernel.notify_wait(slot_wake, runtime.sleep_ms(wake, kernel.now()));
    }
}

}  // namespace

int main() {
    s3::clock::configure<clocks>();
    s3::Rng<clocks>::enable();
    s3::systimer::enable();
    con::write(RTOS_WEATHER ? "\nrto5s weather station - ESP32-S3, BME280, Wi-Fi\n" : "\nrto5s web device - ESP32-S3 over Wi-Fi\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(net_thread, {.name = "net", .entry = &net_main, .stack = net_stack, .priority = 16});
    kernel.start();
}
