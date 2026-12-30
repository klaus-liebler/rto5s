// SPDX-License-Identifier: MIT
//
// ESP32-S3 Wi-Fi, phases 2 and 3 of docs/esp32s3-wifi-open.md: IP over rto5s's own MAC. libphy
// starts the PHY and tunes the channels (phase 4 replaces it); everything else is rto5s's own:
// the MAC set-up (mac_init.hpp, no esp_wifi_init/esp_wifi_start: libnet80211, libpp, libcore,
// libcoexist, wpa_supplicant and their heap are not in the image), the data path (datapath.hpp)
// carries the frames, the station (include/rtos/wifi/link.hpp: association, WPA2 handshake, CCMP) is
// the network driver of rto5s's stack, which takes a DHCP lease and answers pings for
// RTOS_WIFI_SERVE_MS. With RTOS_WIFI_HTTPS (the firmware esp32s3_wifi_https: the smallest web
// device without Espressif's libraries) it also serves a test page over HTTPS (TLS 1.3, ECDSA
// P-256 certificate of the project CA) for that time. SSID and passphrase are cache variables of the build tree
// (RTOS_WIFI_SSID, RTOS_WIFI_PASSWORD), never in the repository. Board only: QEMU has no
// access point that answers.
//
// Ends with "SELFTEST RESULT: PASS/FAIL (k/n)".
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/net/dhcp.hpp"
#if RTOS_WIFI_HTTPS
#include "rtos/net/https_server.hpp"
#include "rtos/net/tls.hpp"
#include "rtos/port/esp32s3/wolfcrypt_accel.hpp"
#endif
#include "rtos/net/service.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/rng.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/esp32s3/wifi/datapath.hpp"
#include "rtos/port/esp32s3/wifi/mac_init.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"
#include "rtos/wifi/frame.hpp"
#include "rtos/wifi/link.hpp"
#include "rtos/wifi/scan.hpp"
#include "rtos/wifi/wpa_crypto.hpp"
#include "wifi_bench.h"  // RTOS_WIFI_SSID, RTOS_WIFI_PASSWORD: written into the build tree by CMake

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 12;
};
using Kernel = rtos::Kernel<rtos::port::xtensa::XtensaPort, Config>;

struct WifiConfig {
    static constexpr std::size_t heap_bytes = 0;  // nothing allocates without the libraries
    static constexpr std::uint8_t base_priority = 4;
    static constexpr std::uint8_t lowest_priority = 15;
    static constexpr unsigned log_level = 2;  // errors, warnings
    static constexpr unsigned max_tx_power_dbm = 20;
};

constexpr s3::clock::ClockTree clocks{};

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)
RTOS_ESP32S3_WIFI_BIND(kernel, WifiConfig)

namespace {

using Adapter = rtos_esp32s3_wifi_adapter;
namespace w = rtos::wifi;
namespace net = rtos::net;

constexpr std::size_t notify_slot = 0;
constexpr std::uint8_t channels = 13;  // 2.4 GHz, Europe
constexpr rtos::Tick dwell_ms = 150;   // per channel: probe requests, then listen
constexpr std::string_view ssid = RTOS_WIFI_SSID;
constexpr std::string_view passphrase = RTOS_WIFI_PASSWORD;
using Rng = s3::Rng<clocks>;

wifi::Datapath<Kernel, wifi::DatapathConfig{.rx_buffers = 8}> datapath;
w::ScanTable<24> table;
std::uint8_t current_channel = 0;

unsigned passed = 0;
unsigned failed = 0;

void report(std::string_view name, bool ok) {
    con::write(ok ? "[net] PASS " : "[net] FAIL ");
    con::write_dec(passed + failed + 1);
    con::write(" ");
    con::write(name);
    con::write("\n");
    (ok ? passed : failed)++;
}

/// The own data path as the link's radio: TX waits up to 20 ms for the previous frame.
struct Radio {
    bool transmit(std::span<const std::uint8_t> frame) {
        for (unsigned waited = 0; waited < 20 && datapath.tx_busy(); ++waited) {
            (void)datapath.wait(1);
        }
        return datapath.transmit(frame);
    }
    template <class F>
    std::size_t receive(F&& f) {
        return datapath.receive([&](const wifi::RxInfo&, std::span<const std::uint8_t> frame) { f(frame); });
    }
};
Radio radio;

std::uint32_t clock_ms() noexcept { return kernel.now(); }
void random_fill(std::span<std::uint8_t> out) noexcept { Rng::fill(std::as_writable_bytes(out)); }

using Pool = net::PacketPool<24>;
using Stack = net::Stack<Pool>;
using Link = w::Link<Radio, Pool, 8>;
Pool packet_pool;
Stack stack{packet_pool};
std::optional<Link> wlan;  // made once the station's address is known
volatile bool dhcp_bound = false;
net::Ipv4Address leased{};
void on_bound(void*, const net::DhcpLease& lease, bool) noexcept {
    leased = lease.config.address;
    dhcp_bound = true;
}
const net::DhcpClient<Stack>::Handler dhcp_handler{nullptr, &on_bound, nullptr, nullptr};
net::DhcpClient<Stack> dhcp{stack, 0, "rto5s-esp32s3", dhcp_handler};

#if RTOS_WIFI_HTTPS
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
constexpr char index_html[] = R"html(<!doctype html>
<html lang="de"><head><meta charset="utf-8"><title>rto5s</title></head>
<body><h1>rto5s ESP32-S3</h1><p>HTTPS ohne Espressif-Bibliotheken.</p></body></html>
)html";
constexpr std::size_t max_https_sessions = 2;
using Server = net::HttpsServer<Stack, max_https_sessions>;
// wolfSSL's static pool: apps/esp32s3/wifi_web.cpp's bucket sizes, counts for 2 sessions
constexpr std::array<std::uint32_t, 8> tls_bucket_sizes{64, 128, 256, 512, 1024, 2176, 5632, 16704};
constexpr std::array<std::uint32_t, 8> tls_bucket_counts{40, 16, 24, 6, 4, 10, 3, 1};
alignas(16) std::array<std::byte, 88 * 1024> tls_memory;
net::TlsServerContext tls_context;
const std::array<net::HttpResource, 1> resources{{
    {"/", "text/html; charset=utf-8", "",
     std::span<const std::byte>(reinterpret_cast<const std::byte*>(index_html), sizeof index_html - 1)},
}};
const Server::WebSocketHandler no_websocket{};
Server server{stack, tls_context, resources, "/ws", no_websocket};

bool init_https() {
    if (!net::TlsServerContext::initialize_library(
            [](std::span<std::byte> out) noexcept {
                Rng::fill(out);
                return true;
            },
            []() noexcept -> std::uint32_t { return kernel.now() / 1000; },
            []() noexcept { return s3::systimer::now32(); })) {
        return false;
    }
    (void)s3::wolfcrypt::enable_accelerators();
    return tls_context.init(tls_memory, {as_span(server_certificate), as_span(server_private_key)},
                            static_cast<int>(max_https_sessions), {tls_bucket_sizes, tls_bucket_counts},
                            net::TlsKeyExchange::P256Only) == net::TlsInitResult::Ok;
}
#endif

void print_ip(net::Ipv4Address a) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        con::write_dec((a.value >> shift) & 0xFF);
        if (shift != 0) {
            con::put('.');
        }
    }
}

/// Scans channels 1..13 for `name` (probe requests naming it); the strongest BSS with it.
std::optional<w::Bss> find(const w::MacAddress& own, std::string_view name) {
    std::uint16_t seq = 0;
    std::array<std::uint8_t, 80> request{};
    const auto on_frame = [](const wifi::RxInfo& info, std::span<const std::uint8_t> f) {
        (void)table.add(f, info.rssi_dbm, current_channel);
    };
    for (std::uint8_t ch = 1; ch <= channels; ++ch) {
        (void)datapath.set_channel(ch);
        current_channel = ch;
        for (unsigned n = 0; n < 2; ++n) {
            const std::size_t len = w::build_probe_request(request, own, name, seq++);
            (void)radio.transmit(std::span<const std::uint8_t>(request.data(), len));
        }
        for (rtos::Tick t = 0; t < dwell_ms; t += 10) {
            (void)datapath.wait(10);
            datapath.receive(on_frame);
        }
    }
    for (const w::Bss& b : table.sorted()) {
        if (b.ssid_view() == name) {
            return b;
        }
    }
    return std::nullopt;
}

/// Runs the network until `done` or `ms` have passed.
template <class Runtime, class Done>
void run_for(Runtime& runtime, rtos::Tick ms, Done done) {
    const rtos::Tick t0 = kernel.now();
    while (kernel.now() - t0 < ms && !done()) {
        const std::uint32_t wake = runtime.run_once(kernel.now());
        (void)datapath.wait(runtime.sleep_ms(wake, kernel.now()));
    }
}

Kernel::Thread main_thread;
alignas(16) std::array<std::byte, 16384> main_stack;

void main_entry(void*) {
    Adapter::start(kernel);
    Adapter::start_radio();
    const w::MacAddress own = Adapter::mac_address(0);
    report("MAC set-up without the libraries", wifi::mac_init::start(own, Adapter::mac_address(1)));
    datapath.take_over<Adapter>(kernel, main_thread, notify_slot);
    Rng::enable();
    w::Pmk pmk{};
    report("PSK from the passphrase", w::pmk_from_passphrase(passphrase, ssid, pmk));

    const auto bss = find(own, ssid);
    report("the own scan finds the configured SSID", bss.has_value());
    if (bss) {
        (void)datapath.set_channel(bss->channel);
        current_channel = bss->channel;
        datapath.receive([](const wifi::RxInfo&, std::span<const std::uint8_t>) {});
        wlan.emplace(radio, packet_pool, own, clock_ms, random_fill);
        report("the link is attached to the stack", stack.attach(*wlan) == 0);
        stack.set_random([](void*) noexcept { return Rng::next(); }, nullptr);
        net::NetRuntime runtime{stack,  // here: the link exists now
                                net::service<"wifi">(*wlan),
#if RTOS_WIFI_HTTPS
                                net::service<"https">(server),
#endif
                                net::service<"dhcp">(dhcp)};
        const rtos::Tick t0 = kernel.now();
        report("join() accepts the BSS", wlan->join(*bss, pmk));
        run_for(runtime, 5000, [] { return wlan->link_up() || wlan->state() == Link::State::failed; });
        con::write("[net] link up after ");
        con::write_dec(kernel.now() - t0);
        con::write(" ms, channel ");
        con::write_dec(bss->channel);
        con::write("\n");
        report("associated, keys in (link up)", wlan->link_up());

        report("DHCP client started", runtime.start<"dhcp">());
        const rtos::Tick d0 = kernel.now();
        run_for(runtime, 30'000, [] { return dhcp_bound; });
        report("DHCP lease over the own Wi-Fi", dhcp_bound);
        if (dhcp_bound) {
            con::write("[net] dhcp: bound ");
            print_ip(leased);
            con::write(" after ");
            con::write_dec(kernel.now() - d0);
            con::write(" ms, serving for ");
            con::write_dec(RTOS_WIFI_SERVE_MS);
            con::write(" ms\n");
#if RTOS_WIFI_HTTPS
            report("HTTPS server started", init_https() && runtime.start<"https">(443));
#endif
            con::flush();
            const auto before = wlan->stats();
            run_for(runtime, RTOS_WIFI_SERVE_MS, [] { return !wlan->link_up(); });
            const auto& after = wlan->stats();
            con::write("[net] while serving: rx ");
            con::write_dec(after.rx_frames - before.rx_frames);
            con::write(" tx ");
            con::write_dec(after.tx_frames - before.tx_frames);
            con::write(" frames, group rekeys ");
            con::write_dec(after.group_rekeys);
            con::write("\n");
            report("the link stays up while serving", wlan->link_up());
        }
        const auto& st = wlan->stats();
        con::write("[net] link: rx ");
        con::write_dec(st.rx_frames);
        con::write(", undecryptable ");
        con::write_dec(st.rx_undecryptable);
        con::write(", unprotected ");
        con::write_dec(st.rx_unprotected);
        con::write(", queue full ");
        con::write_dec(st.rx_queue_full);
        con::write(", tx ");
        con::write_dec(st.tx_frames);
        con::write(", tx dropped ");
        con::write_dec(st.tx_dropped);
        con::write(", replays ");
        con::write_dec(wlan->pairwise_key().replays() + wlan->group_key().replays());
        const auto tx = datapath.tx_stats();
        con::write("\n[net] MAC TX: acknowledged ");
        con::write_dec(tx.acknowledged);
        con::write(", retries ");
        con::write_dec(tx.retries);
        con::write(", lost ");
        con::write_dec(tx.lost);
        con::write(", errors ");
        con::write_dec(tx.errors);
        con::write("\n");
        wlan->leave();
    }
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
    con::write("\nrto5s Wi-Fi: IP over the own upper MAC - ESP32-S3\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(main_thread, {.name = "main", .entry = &main_entry, .stack = main_stack, .priority = 20});
    kernel.start();
}
