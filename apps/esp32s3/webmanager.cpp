// SPDX-License-Identifier: MIT
//
// Demo app: the web manager on the ESP32-S3, composed from rto5s's components - nothing here is
// more than the glue of one device:
//
//   Wi-Fi    the own upper MAC (no Espressif Wi-Fi libraries): station and access point on one
//            radio (rtos::wifi::Dual), the Wi-Fi manager's adapter (rtos::web::DualWifiControl)
//   web      HTTPS (TLS 1.3, ECDSA P-256 certificate of the project CA for esp32s3.local and
//            192.168.4.1), the web app web/apps/webmanager (built by the builder, brotli), the
//            WebSocket manager (rtos::web::Manager) with the plugins
//              WifiManager   set-up access point, scan, join, credentials in NVS
//              SystemPlugin  firmware, chip, flash layout with the update slots, restart, confirm
//            and the update upload (POST /upload/update, rtos::web::UpdateUpload) into the
//            inactive firmware slot and the package slots (rtos::update)
//   network  one stack with two interfaces: the station (DHCP client) and the access point
//            192.168.4.1 (DHCP server), mDNS esp32s3.local on both
//
// First start: no credentials, the access point "rto5s-xxxxxx" (passphrase "rto5s-setup") opens;
// https://192.168.4.1/ shows the web app, its Wi-Fi page joins a network. Later starts join it, the
// access point opens again only when the network is gone (WifiManager).
//
// Flash: the boot selector at 0 and this firmware in a slot (<build>/apps/esp32s3/
// esp32s3_webmanager.slots.bin, esptool write-flash 0x0). An update file with a new firmware goes
// into the other slot; after the restart the new one runs pending until the system page confirms
// it, else the next start returns to the old one (port/esp32s3/.../boot.hpp, rtos::update).
//
// esp32s3_webmanager_bench (board only): the same with the build tree's bench network
// (RTOS_WIFI_SSID, RTOS_WIFI_PASSWORD) stored at the first start, for the board test.
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/net/dhcp_server.hpp"
#include "rtos/net/https_server.hpp"
#include "rtos/net/mdns.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/net/tls.hpp"
#include "rtos/port/esp32s3/boot.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/efuse.hpp"
#include "rtos/port/esp32s3/rng.hpp"
#include "rtos/port/esp32s3/spi_flash.hpp"
#include "rtos/port/esp32s3/temperature.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/esp32s3/wifi/datapath.hpp"
#include "rtos/port/esp32s3/wifi/mac_init.hpp"
#include "rtos/port/esp32s3/wolfcrypt_accel.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"
#include "rtos/storage/nvs.hpp"
#include "rtos/update/slots.hpp"
#include "rtos/web/manager.hpp"
#include "rtos/web/nvs_credentials.hpp"
#include "rtos/web/system_plugin.hpp"
#include "rtos/web/update_upload.hpp"
#include "rtos/web/wifi_dual_control.hpp"
#include "rtos/web/wifi_manager.hpp"
#include "rtos/wifi/dual.hpp"
#if RTOS_WEBMANAGER_BENCH
#include "wifi_bench.h"  // RTOS_WIFI_SSID, RTOS_WIFI_PASSWORD: written into the build tree by CMake
#endif

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;
namespace flash = rtos::port::esp32s3::spi_flash;
namespace boot = rtos::port::esp32s3::boot;
namespace net = rtos::net;
namespace web = rtos::web;
namespace up = rtos::update;
namespace w = rtos::wifi;

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 12;
};
using Kernel = rtos::Kernel<rtos::port::xtensa::XtensaPort, Config>;

struct WifiConfig {
    static constexpr std::size_t heap_bytes = 0;  // nothing allocates without the libraries
    static constexpr std::uint8_t base_priority = 4;
    static constexpr std::uint8_t lowest_priority = 15;
    static constexpr unsigned log_level = 2;
    static constexpr unsigned max_tx_power_dbm = 20;
};

constexpr s3::clock::ClockTree clocks{};
using Rng = s3::Rng<clocks>;
using Temperature = s3::TemperatureSensor<s3::TemperatureConfig{.min_c = -10, .max_c = 80}>;

constexpr std::string_view firmware_name = "webmanager";
constexpr std::string_view firmware_version = "0.1.0";
constexpr up::Identity identity{.product = "rto5s-webmanager", .chip = "esp32s3"};
/// What packages must carry to be mounted by this firmware (the builder's compat id, a later step:
/// for now the product's name, zero padded).
constexpr up::CompatId compat = [] {
    up::CompatId c{};
    for (std::size_t i = 0; i < identity.product.size(); ++i) c[i] = static_cast<std::uint8_t>(identity.product[i]);
    return c;
}();

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)
RTOS_ESP32S3_WIFI_BIND(kernel, WifiConfig)

namespace {

using Adapter = rtos_esp32s3_wifi_adapter;
constexpr std::size_t notify_slot = 0;

// ---- flash: boot records, settings, firmware and package slots (boot::layout_8mb) ----------------
constexpr const boot::Layout& layout = boot::layout_8mb;
using Records = flash::Region<layout.records_offset, layout.records_bytes>;
using FirmwareFlash = flash::Region<layout.firmware_offset, layout.firmware_bytes()>;
using PackageFlash = flash::Region<layout.package_offset, layout.package_bytes()>;
using SettingsFlash = flash::Region<layout.nvs_offset, layout.nvs_bytes>;
using Firmware = up::FirmwareSlots<Records, FirmwareFlash>;
using Packages = up::PackageSlots<PackageFlash>;
Records records;
FirmwareFlash firmware_flash;
PackageFlash package_flash;
SettingsFlash settings_flash;
std::optional<Firmware> firmware;  // made once the running slot is known
Packages packages{package_flash};
rtos::storage::Nvs<SettingsFlash> settings{settings_flash};
web::NvsCredentialStore<decltype(settings)> credentials{settings};

constexpr std::array<web::Region, 7> regions{{
    {.label = "boot", .kind = web::RegionKind::boot, .offset = 0, .size = layout.records_offset},
    {.label = "records", .kind = web::RegionKind::boot_record, .offset = layout.records_offset, .size = layout.records_bytes},
    {.label = "nvs", .kind = web::RegionKind::data, .offset = layout.nvs_offset, .size = layout.nvs_bytes},
    {.label = "app0", .kind = web::RegionKind::firmware_slot, .slot = 0, .offset = layout.slot_base(0),
     .size = layout.firmware_slot_bytes},
    {.label = "app1", .kind = web::RegionKind::firmware_slot, .slot = 1, .offset = layout.slot_base(1),
     .size = layout.firmware_slot_bytes},
    {.label = "pkg0", .kind = web::RegionKind::package_slot, .slot = 0, .offset = layout.package_offset,
     .size = layout.package_slot_bytes},
    {.label = "pkg1", .kind = web::RegionKind::package_slot, .slot = 1,
     .offset = layout.package_offset + layout.package_slot_bytes, .size = layout.package_slot_bytes},
}};

// ---- Wi-Fi: the own data path as the radio of both roles --------------------------------------
wifi::Datapath<Kernel, wifi::DatapathConfig{.rx_buffers = 12}> datapath;

struct Radio {
    bool transmit(std::span<const std::uint8_t> frame) {
        for (unsigned waited = 0; waited < 20 && datapath.tx_busy(); ++waited) {
            (void)datapath.wait(1);
        }
        return datapath.transmit(frame);
    }
    template <class F>
    std::size_t receive(F&& f) {
        return datapath.receive([&](const wifi::RxInfo& info, std::span<const std::uint8_t> frame) { f(frame, info.rssi_dbm); });
    }
    bool set_channel(std::uint8_t ch) { return datapath.set_channel(ch); }
};
static_assert(w::DualRadio<Radio>);
Radio radio;

std::uint32_t clock_ms() noexcept { return kernel.now(); }
void random_fill(std::span<std::uint8_t> out) noexcept { Rng::fill(std::as_writable_bytes(out)); }

using Pool = net::PacketPool<32>;
using Stack = net::Stack<Pool>;
using Roles = w::Dual<Radio, Pool>;
Pool packet_pool;
Stack stack{packet_pool};
std::optional<Roles> roles;  // made once the addresses are known (efuse)

constexpr auto ap_ip = net::Ipv4Address::from(192, 168, 4, 1);
constexpr auto ap_mask = net::Ipv4Address::from(255, 255, 255, 0);
constexpr net::InterfaceId sta_if = 0;
constexpr net::InterfaceId ap_if = 1;
using Control = web::DualWifiControl<Roles, Stack>;
std::optional<Control> wifi_control;
net::DhcpServer<Stack, 4> dhcp_server{stack, ap_if, {.first = net::Ipv4Address::from(192, 168, 4, 2), .count = 4}};
net::MdnsResponder<Stack> mdns{stack, "esp32s3"};
std::array<char, 13> ap_ssid{"rto5s-000000"};

// ---- the web: HTTPS, the web app, the WebSocket manager with its plugins, the upload ------------
constexpr unsigned char server_certificate[] = {
#embed "server.der"
};
constexpr unsigned char server_private_key[] = {
#embed "server.key.der"
};
constexpr unsigned char index_html_br[] = {
#embed "index.html.br"
};
template <std::size_t N>
std::span<const std::byte> as_span(const unsigned char (&a)[N]) {
    return {reinterpret_cast<const std::byte*>(a), N};
}

constexpr std::size_t max_https_sessions = 3;
using Server = net::HttpsServer<Stack, max_https_sessions, 2048>;
// wolfSSL's static pool: esp32s3_wifi_https's bucket sizes, counts for 3 sessions
constexpr std::array<std::uint32_t, 8> tls_bucket_sizes{64, 128, 256, 512, 1024, 2176, 5632, 16704};
constexpr std::array<std::uint32_t, 8> tls_bucket_counts{56, 22, 34, 8, 6, 14, 4, 1};
alignas(16) std::array<std::byte, 120 * 1024> tls_memory;
net::TlsServerContext tls_context;
const std::array<net::HttpResource, 1> resources{{
    {"/", "text/html; charset=utf-8", "br", as_span(index_html_br)},
}};

struct SystemPort {
    web::SystemFacts f{};
    [[nodiscard]] const web::SystemFacts& facts() const noexcept { return f; }
    [[nodiscard]] std::int64_t uptime_s() const noexcept { return kernel.now() / 1000; }
    [[nodiscard]] std::int64_t epoch_s() const noexcept { return 0; }
    [[nodiscard]] float temperature_c() const noexcept {
        return static_cast<float>(Temperature::tenths_c().value_or(0)) / 10.0f;
    }
    void restart() noexcept {
        con::write("[wm] restart\n");
        con::flush();
        // ROM software_reset (ESP-IDF esp_rom/esp32s3/ld/esp32s3.rom.ld): the whole chip; the boot
        // selector picks the slot again
        reinterpret_cast<void (*)()>(0x4000'06D8)();
    }
};
SystemPort system_port;

using WifiPlugin = web::WifiManager<Control, decltype(credentials)>;
using SystemPluginT = web::SystemPlugin<SystemPort, Firmware, Packages>;
using Upload = web::UpdateUpload<Server, Firmware, Packages>;
// made in net_main once their parts are (the slots, the Wi-Fi adapter), the manager after them
std::optional<WifiPlugin> wifi_manager;
std::optional<SystemPluginT> system_plugin;
std::optional<Upload> update_upload;
using Manager = web::Manager<Server, WifiPlugin, SystemPluginT>;
std::optional<Manager> manager;
std::optional<Server> server;
net::NetRuntime<Stack> runtime{stack};

void print_ip(std::uint32_t protocol_form) {
    for (int i = 0; i < 4; ++i) {
        con::write_dec((protocol_form >> (8 * i)) & 0xFF);
        if (i != 3) con::put('.');
    }
}

/// The application's view of the update: a committed firmware runs after the restart.
void on_committed(void*, const up::ReceiveResult& r) noexcept {
    con::write(r.firmware ? "[wm] update: firmware committed (restart to run it)\n" : "");
    con::write(r.package ? "[wm] update: package committed\n" : "");
    if (r.package) {
        (void)packages.mount(compat);
    }
}

bool start_web() {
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
    if (tls_context.init(tls_memory, {as_span(server_certificate), as_span(server_private_key)},
                         static_cast<int>(max_https_sessions), {tls_bucket_sizes, tls_bucket_counts},
                         net::TlsKeyExchange::P256Only) != net::TlsInitResult::Ok) {
        return false;
    }
    manager.emplace(*wifi_manager, *system_plugin);
    server.emplace(stack, tls_context, resources, "/ws", manager->websocket_handler());
    manager->attach(*server, max_https_sessions);
    update_upload->on_committed(&on_committed, nullptr);
    server->set_upload(update_upload->handler());
    return server->start(443);
}

Kernel::Thread net_thread;
alignas(16) std::array<std::byte, 24 * 1024> net_stack;

void net_main(void*) {
    Adapter::start(kernel);
    Adapter::start_radio();
    const w::MacAddress sta_mac = Adapter::mac_address(0);
    const w::MacAddress ap_mac = Adapter::mac_address(1);
    if (!wifi::mac_init::start(sta_mac, ap_mac)) {
        con::write("[wm] MAC set-up failed\n");
        return;
    }
    wifi::mac_init::softap_address_filter(true);
    datapath.take_over<Adapter>(kernel, net_thread, notify_slot);
    Rng::enable();
    Temperature::enable();

    // facts of this build and chip
    const auto version = s3::efuse::chip_version();
    system_port.f = {.firmware_name = firmware_name, .firmware_version = firmware_version, .firmware_date = __DATE__,
                     .compat = compat, .packages = true, .chip_model = "ESP32-S3",
                     .chip_revision = static_cast<std::uint16_t>(version.major * 100 + version.minor), .chip_cores = 2,
                     .cpu_hz = clocks.cpu_hz(), .flash_size = 8u << 20, .ram_size = 512 * 1024,
                     .mac_wifi_sta = sta_mac, .mac_wifi_ap = ap_mac};

    // the slots: which one runs, the packages that fit it, the settings
    const std::uint8_t slot = boot::running_slot<layout>();
    firmware.emplace(records, firmware_flash, slot);
    con::write("[wm] slot ");
    con::write_dec(slot);
    con::write(firmware->pending_verify() ? ", pending: confirm on the system page\n" : "\n");
    (void)packages.mount(compat);
    settings.mount();
    system_plugin.emplace(system_port, regions, &*firmware, &packages, &clock_ms);
    update_upload.emplace(&*firmware, &packages, identity, up::Expectation{.magic = up::rto5s_magic, .target = {}, .compat = compat});
#if RTOS_WEBMANAGER_BENCH
    if (web::WifiCredentials c{}; !credentials.load(c) && std::string_view(RTOS_WIFI_SSID).size() != 0) {
        std::ranges::copy(std::string_view(RTOS_WIFI_SSID), c.ssid.begin());
        std::ranges::copy(std::string_view(RTOS_WIFI_PASSWORD), c.passphrase.begin());
        (void)credentials.save(c);
        con::write("[wm] bench network stored\n");
    }
#endif

    // the network: the station (interface 0), the access point 192.168.4.1 (interface 1)
    roles.emplace(radio, packet_pool, packet_pool, sta_mac, ap_mac, clock_ms, random_fill);
    stack.set_random([](void*) noexcept { return Rng::next(); }, nullptr);
    const net::InterfaceId sta_attached = stack.attach(roles->station());
    const net::InterfaceId ap_attached = stack.attach(roles->access_point(), {ap_ip, ap_mask, {}});
    contract_assert(sta_attached == sta_if && ap_attached == ap_if);
    wifi_control.emplace(*roles, stack, sta_if, "esp32s3", ap_ip);
    constexpr char hex[] = "0123456789abcdef";
    for (std::size_t i = 0; i < 3; ++i) {
        ap_ssid[6 + 2 * i] = hex[ap_mac[3 + i] >> 4];
        ap_ssid[7 + 2 * i] = hex[ap_mac[3 + i] & 15];
    }
    wifi_manager.emplace(*wifi_control, credentials, &clock_ms,
                         web::WifiManagerSettings{.hostname = "esp32s3",
                                                  .ap = {.ssid = std::string_view(ap_ssid.data(), 12),
                                                         .passphrase = "rto5s-setup", .channel = 1}});
    if (!start_web() || !dhcp_server.start() || !mdns.start()) {
        con::write("[wm] services failed\n");
        return;
    }
    runtime.add(*roles, "wifi");
    runtime.add(*wifi_control, "wifi-control");
    runtime.add(*wifi_manager, "wifi-manager");
    runtime.add(dhcp_server, "dhcpd");
    runtime.add(mdns, "mdns");
    runtime.add(*server, "https");
    wifi_manager->begin();

    bool ap = false;
    auto sta = web::StaState::idle;
    for (;;) {
        const std::uint32_t wake = runtime.run_once(kernel.now());
        if (wifi_control->ap_active() != ap) {
            ap = wifi_control->ap_active();
            con::write(ap ? "[wm] access point " : "[wm] access point closed\n");
            if (ap) {
                con::write(std::string_view(ap_ssid.data(), 12));
                con::write(" on channel ");
                con::write_dec(wifi_control->channel());
                con::write(", https://192.168.4.1/\n");
            }
        }
        if (wifi_control->sta_state() != sta) {
            sta = wifi_control->sta_state();
            static constexpr std::array<std::string_view, 4> names{"idle", "connecting", "connected", "failed"};
            con::write("[wm] ");
            con::write_dec(kernel.now());
            con::write(" ms station ");
            con::write(names[static_cast<std::size_t>(sta)]);
            if (sta == web::StaState::failed) {
                static constexpr std::array<std::string_view, 7> why{"-", "credentials", "not found", "join refused",
                                                                     "join failed", "link lost", "dhcp"};
                const auto& link = roles->station();
                con::write(": ");
                con::write(why[static_cast<std::size_t>(wifi_control->failure())]);
                con::write(", station state ");
                con::write_dec(static_cast<unsigned>(link.station().state()));
                con::write(" status ");
                con::write_dec(link.station().status());
                con::write(", handshake failures ");
                con::write_dec(link.stats().handshake_failures);
                con::write(", supplicant ");
                con::write_dec(static_cast<unsigned>(link.supplicant().state()));
                con::write(", scan ");
                con::write_dec(roles->scan_results().size());
                con::write(" networks, channel ");
                con::write_dec(roles->channel());
                con::write(", t ");
                con::write_dec(kernel.now());
            }
            if (sta == web::StaState::connected) {
                con::write(" ");
                print_ip(wifi_control->sta_info().ip);
                con::write(", https://esp32s3.local/");
            }
            con::write("\n");
        }
        (void)datapath.wait(runtime.sleep_ms(wake, kernel.now()));
    }
}

}  // namespace

int main() {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    con::write("\nrto5s web manager - ESP32-S3\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(net_thread, {.name = "net", .entry = &net_main, .stack = net_stack, .priority = 20});
    kernel.start();
}
