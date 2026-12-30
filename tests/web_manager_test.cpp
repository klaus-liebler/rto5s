// SPDX-License-Identifier: MIT
//
// rtos::web: the web manager's routing (manager.hpp) and the Wi-Fi manager plugin
// (wifi_manager.hpp) against a fake server, a fake Wi-Fi driver and a fake credential store.
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "net_grant.hpp"
#include "nor_flash.hpp"
#include "update_file_fixture.hpp"
#include "rtos/storage/nvs.hpp"
#include "rtos/web/led_plugin.hpp"
#include "rtos/web/manager.hpp"
#include "rtos/web/nvs_credentials.hpp"
#include "rtos/web/system_plugin.hpp"
#include "rtos/web/update_upload.hpp"
#include "rtos/web/wifi_manager.hpp"

namespace {

namespace wm = WsProtocol::wifimanager;
using rtos::web::StaState;

struct FakeServer {
    using SessionId = std::uint8_t;
    static constexpr std::size_t max_message = 1536;
    // what UpdateUpload needs of HttpsServer
    struct ApiRequest {
        SessionId id = 0;
        std::string_view path;
        std::string_view cookie;
    };
    struct ApiResponse {
        std::string_view status = "200 OK";
        std::string body;
        void write(std::string_view t) noexcept { body += t; }
    };
    struct UploadHandler {
        void* context = nullptr;
        std::string_view prefix;
        bool (*begin)(void*, const ApiRequest&, std::uint64_t, ApiResponse&) noexcept = nullptr;
        bool (*data)(void*, SessionId, std::span<const std::byte>, ApiResponse&) noexcept = nullptr;
        void (*end)(void*, SessionId, ApiResponse&) noexcept = nullptr;
        void (*cancel)(void*, SessionId) noexcept = nullptr;
    };
    struct WebSocketHandler {
        void* context = nullptr;
        void (*opened)(void* context, SessionId id) noexcept = nullptr;
        void (*message)(void* context, SessionId id, std::span<const std::byte> data, bool binary) noexcept = nullptr;
        void (*closed)(void* context, SessionId id) noexcept = nullptr;
    };
    struct Sent {
        SessionId id;
        std::vector<std::uint8_t> frame;
        WsProtocol::FrameHeader header() const {
            WsProtocol::FrameHeader h{};
            EXPECT_TRUE(WsProtocol::ReadHeader(frame.data(), frame.size(), h));
            return h;
        }
    };
    WebSocketHandler handler;
    std::array<bool, 4> open{};
    std::vector<Sent> sent;

    bool send(SessionId id, std::span<const std::byte> m, bool binary) noexcept {
        if (id >= open.size() || !open[id] || !binary) {
            return false;
        }
        const auto* p = reinterpret_cast<const std::uint8_t*>(m.data());
        sent.push_back({id, std::vector<std::uint8_t>(p, p + m.size())});
        return true;
    }
    void connect(SessionId id) {
        open[id] = true;
        handler.opened(handler.context, id);
    }
    void disconnect(SessionId id) {
        open[id] = false;
        handler.closed(handler.context, id);
    }
    void receive(SessionId id, std::span<const std::uint8_t> frame) {
        handler.message(handler.context, id, std::as_bytes(frame), true);
    }
};

std::uint32_t now_ms = 1000;
std::uint32_t clock_ms() noexcept { return now_ms; }

constexpr std::uint32_t ip(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
    return a | (b << 8) | (c << 16) | (std::uint32_t{d} << 24);  // first octet in the lowest byte
}

struct FakeWifi {
    bool ap = false;
    int ap_starts = 0;
    std::uint8_t stations = 0;
    bool scanning = false;
    int scans = 0;
    std::vector<rtos::wifi::Bss> results;
    StaState state = StaState::idle;
    std::string ssid, passphrase;
    int connects = 0;
    rtos::web::StaInfo info{};

    bool ap_start(const rtos::web::ApSettings&) noexcept {
        ap = true;
        ++ap_starts;
        return true;
    }
    void ap_stop() noexcept { ap = false; }
    bool ap_active() const noexcept { return ap; }
    std::uint8_t ap_stations() const noexcept { return stations; }
    std::uint32_t ap_address() const noexcept { return ip(192, 168, 4, 1); }
    std::uint8_t channel() const noexcept { return 6; }
    bool scan_start() noexcept {
        scanning = true;
        ++scans;
        return true;
    }
    bool scan_busy() const noexcept { return scanning; }
    std::span<const rtos::wifi::Bss> scan_results() const noexcept { return results; }
    bool sta_connect(std::string_view s, std::string_view p) noexcept {
        ssid = s;
        passphrase = p;
        state = StaState::connecting;
        ++connects;
        return true;
    }
    void sta_disconnect() noexcept { state = StaState::idle; }
    StaState sta_state() const noexcept { return state; }
    rtos::web::StaInfo sta_info() const noexcept { return state == StaState::connected ? info : rtos::web::StaInfo{}; }
};

struct FakeStore {
    bool stored = false;
    rtos::web::WifiCredentials value{};
    int saves = 0;
    bool load(rtos::web::WifiCredentials& out) noexcept {
        out = value;
        return stored;
    }
    bool save(const rtos::web::WifiCredentials& in) noexcept {
        value = in;
        stored = true;
        ++saves;
        return true;
    }
    bool erase() noexcept {
        stored = false;
        value = {};
        return true;
    }
};

using Wifi = rtos::web::WifiManager<FakeWifi, FakeStore>;

TEST(WebNvsCredentials, SurviveARemountAndErase) {
    test::Nor<4096, 4, 4> flash;
    rtos::storage::Nvs<decltype(flash)> nvs{flash};
    nvs.mount();
    rtos::web::NvsCredentialStore<decltype(nvs)> store{nvs};
    static_assert(rtos::web::CredentialStore<decltype(store)>);
    rtos::web::WifiCredentials c{};
    EXPECT_FALSE(store.load(c));
    std::ranges::copy(std::string_view("home"), c.ssid.begin());
    std::ranges::copy(std::string_view("home-passphrase"), c.passphrase.begin());
    ASSERT_TRUE(store.save(c));
    rtos::storage::Nvs<decltype(flash)> again{flash};
    again.mount();
    rtos::web::NvsCredentialStore<decltype(again)> reloaded{again};
    rtos::web::WifiCredentials out{};
    ASSERT_TRUE(reloaded.load(out));
    EXPECT_EQ(out.ssid_view(), "home");
    EXPECT_EQ(out.passphrase_view(), "home-passphrase");
    ASSERT_TRUE(reloaded.erase());
    EXPECT_FALSE(reloaded.load(out));
}
constexpr rtos::web::WifiManagerSettings settings{.hostname = "rto5s-test", .ap = {.ssid = "rto5s-ap", .passphrase = "", .channel = 1}};

struct Fixture {
    FakeServer server;
    FakeWifi wifi;
    FakeStore store;
    Wifi plugin{wifi, store, &clock_ms, settings};
    rtos::web::Manager<FakeServer, Wifi> manager{plugin};

    Fixture(bool with_credentials = false) {
        now_ms = 1000;
        if (with_credentials) {
            rtos::web::copy_string(store.value.ssid, "home");
            rtos::web::copy_string(store.value.passphrase, "secret123");
            store.stored = true;
        }
        server.handler = manager.websocket_handler();
        manager.attach(server, server.open.size());
        plugin.start(rtos::net::granted(plugin));
        server.connect(0);
    }
    template <class Payload>
    void request(std::size_t (*encode)(const Payload&, std::uint8_t*, std::size_t, std::uint16_t), const Payload& p,
                 std::uint16_t correlation, FakeServer::SessionId id = 0) {
        std::array<std::uint8_t, 256> buf{};
        const std::size_t n = encode(p, buf.data(), buf.size(), correlation);
        ASSERT_NE(n, 0u);
        server.receive(id, std::span(buf.data(), n));
    }
    void connect_request(const char* ssid, const char* pass, std::uint16_t correlation = 7) {
        request(wm::RequestWifiConnect::Encode, wm::RequestWifiConnect::Payload{.ssid = ssid, .password = pass}, correlation);
    }
    void run_for(std::uint32_t ms) {
        for (std::uint32_t t = 0; t < ms; t += 100) {
            now_ms += 100;
            plugin.service();
        }
    }
    wm::ResponseWifiConnect::Payload connect_answer(std::size_t i) {
        wm::ResponseWifiConnect::Payload p{};
        EXPECT_TRUE(wm::ResponseWifiConnect::Decode(server.sent.at(i).frame.data(), server.sent.at(i).frame.size(), p));
        return p;
    }
};

TEST(WebManager, UnknownMessageGetsAnErrorReply) {
    Fixture f;
    std::array<std::uint8_t, 8> frame{};
    WsProtocol::WriteHeader(frame.data(), 99, 1, 42, 0);
    f.server.receive(0, frame);
    ASSERT_EQ(f.server.sent.size(), 1u);
    const auto h = f.server.sent[0].header();
    EXPECT_EQ(h.flags, WsProtocol::FLAG_ERROR);
    EXPECT_EQ(h.correlationId, 42);
    WsProtocol::ErrorPayload e{};
    ASSERT_TRUE(WsProtocol::DecodeError(f.server.sent[0].frame.data(), f.server.sent[0].frame.size(), e));
    EXPECT_EQ(e.code, static_cast<std::uint16_t>(WsProtocol::ErrorCode::UnknownMessage));
    EXPECT_EQ(f.manager.stats().unknown, 1u);

    WsProtocol::WriteHeader(frame.data(), 99, 1, 0, 0);  // an event nobody handles: no answer
    f.server.receive(0, frame);
    f.server.receive(0, std::span(frame).first(7));  // shorter than the header: dropped
    EXPECT_EQ(f.server.sent.size(), 1u);
    EXPECT_EQ(f.manager.stats().dropped, 1u);
}

TEST(WifiManager, WithoutCredentialsTheAccessPointOpens) {
    Fixture f;
    EXPECT_TRUE(f.wifi.ap);
    EXPECT_EQ(f.wifi.connects, 0);
    f.run_for(120'000);
    EXPECT_TRUE(f.wifi.ap);
    EXPECT_EQ(f.wifi.connects, 0);
}

TEST(WifiManager, ConnectStoresTheNetworkAndClosesTheAccessPointLater) {
    Fixture f;
    f.connect_request("office", "password1");
    EXPECT_EQ(f.wifi.ssid, "office");
    EXPECT_EQ(f.wifi.passphrase, "password1");
    EXPECT_TRUE(f.server.sent.empty());  // answered when the join is done
    f.run_for(2000);
    EXPECT_TRUE(f.server.sent.empty());
    f.wifi.info = {.ip = ip(10, 0, 0, 23), .netmask = ip(255, 255, 255, 0), .gateway = ip(10, 0, 0, 1), .rssi_dbm = -51, .channel = 6};
    f.wifi.state = StaState::connected;
    f.run_for(100);
    ASSERT_EQ(f.server.sent.size(), 1u);
    EXPECT_EQ(f.server.sent[0].header().correlationId, 7);
    const auto a = f.connect_answer(0);
    EXPECT_TRUE(a.success);
    EXPECT_STREQ(a.ssid, "office");
    EXPECT_EQ(a.ip, ip(10, 0, 0, 23));
    EXPECT_EQ(f.store.saves, 1);
    EXPECT_EQ(f.store.value.ssid_view(), "office");
    EXPECT_TRUE(f.wifi.ap);  // time for the page to show the new address
    f.run_for(59'000);
    EXPECT_TRUE(f.wifi.ap);
    f.run_for(1'200);
    EXPECT_FALSE(f.wifi.ap);
    EXPECT_EQ(f.server.sent.size(), 1u);  // no second announcement of the same join
}

TEST(WifiManager, FailedConnectKeepsTheOldNetwork) {
    Fixture f{true};
    EXPECT_EQ(f.wifi.ssid, "home");
    f.wifi.state = StaState::connected;
    f.run_for(100);
    f.server.sent.clear();  // the join was announced
    f.connect_request("office", "wrongpass");
    f.wifi.state = StaState::failed;  // wrong passphrase: the handshake failed
    f.run_for(100);
    ASSERT_EQ(f.server.sent.size(), 1u);
    EXPECT_FALSE(f.connect_answer(0).success);
    EXPECT_EQ(f.store.saves, 0);
    EXPECT_EQ(f.plugin.credentials().ssid_view(), "home");
    f.run_for(31'000);  // the stored network again
    EXPECT_EQ(f.wifi.ssid, "home");

    // no answer at all (no DHCP lease): the timeout answers
    f.server.sent.clear();
    f.connect_request("office", "password1", 8);
    f.run_for(29'000);
    EXPECT_TRUE(f.server.sent.empty());
    f.run_for(1'100);
    ASSERT_EQ(f.server.sent.size(), 1u);
    EXPECT_FALSE(f.connect_answer(0).success);
    EXPECT_EQ(f.server.sent[0].header().correlationId, 8);
}

TEST(WifiManager, StoredNetworkMissingOpensTheAccessPointAndRetries) {
    Fixture f{true};
    EXPECT_FALSE(f.wifi.ap);
    EXPECT_EQ(f.wifi.connects, 1);
    f.wifi.state = StaState::failed;
    f.run_for(29'000);
    EXPECT_FALSE(f.wifi.ap);
    f.run_for(1'100);
    EXPECT_TRUE(f.wifi.ap);
    EXPECT_GE(f.wifi.connects, 2);  // retried every 30 s
    // the network comes back: joined, announced to the open pages, the access point closes later
    f.wifi.state = StaState::connected;
    f.wifi.info.ip = ip(10, 0, 0, 5);
    f.run_for(100);
    ASSERT_EQ(f.server.sent.size(), 1u);
    EXPECT_EQ(f.server.sent[0].header().correlationId, 0);  // an event
    EXPECT_TRUE(f.connect_answer(0).success);
    f.run_for(61'000);
    EXPECT_FALSE(f.wifi.ap);
    // lost again: the access point opens after ap_fallback
    f.wifi.state = StaState::idle;
    f.run_for(59'000);
    EXPECT_FALSE(f.wifi.ap);
    f.run_for(1'100);
    EXPECT_TRUE(f.wifi.ap);
}

TEST(WifiManager, RetriesWaitLongerWhileSomeoneUsesTheAccessPoint) {
    Fixture f{true};
    f.wifi.state = StaState::failed;
    f.run_for(31'000);
    ASSERT_TRUE(f.wifi.ap);
    f.wifi.stations = 1;
    f.wifi.state = StaState::failed;
    f.run_for(31'000);  // this retry was planned before the client came
    const int connects = f.wifi.connects;
    f.wifi.state = StaState::failed;
    f.run_for(200'000);
    EXPECT_EQ(f.wifi.connects, connects);  // a join leaves the channel: not while a client is here
    f.run_for(100'100);
    EXPECT_EQ(f.wifi.connects, connects + 1);
}

TEST(WifiManager, NetworkInformationScansFirstWhenAsked) {
    Fixture f;
    f.request(wm::RequestNetworkInformation::Encode, wm::RequestNetworkInformation::Payload{.forceNewSearch = true}, 3);
    EXPECT_EQ(f.wifi.scans, 1);
    f.run_for(1000);
    EXPECT_TRUE(f.server.sent.empty());
    rtos::wifi::Bss a{}, hidden{};
    rtos::web::copy_string(a.ssid, "office");
    a.ssid_length = 6;
    a.channel = 11;
    a.rssi_dbm = -60;
    a.security = rtos::wifi::Security::wpa2_psk;
    f.wifi.results = {a, hidden};
    f.wifi.scanning = false;
    f.run_for(100);
    ASSERT_EQ(f.server.sent.size(), 1u);
    EXPECT_EQ(f.server.sent[0].header().correlationId, 3);
    wm::ResponseNetworkInformation::Payload p{};
    const auto& frame = f.server.sent[0].frame;
    ASSERT_TRUE(wm::ResponseNetworkInformation::Decode(frame.data(), frame.size(), p));
    EXPECT_STREQ(p.hostname, "rto5s-test");
    EXPECT_TRUE(p.apActive);
    EXPECT_STREQ(p.ssidAp, "rto5s-ap");
    EXPECT_EQ(p.ipAp, ip(192, 168, 4, 1));
    ASSERT_EQ(p.accesspointsCount, 1u);  // the hidden network is left out
    std::vector<std::string> names;
    ASSERT_TRUE(wm::DecodeResponseNetworkInformationAccesspointsElements(
        p.accesspointsData, p.accesspointsDataSize, p.accesspointsCount, [&](const wm::AccessPoint::Payload& ap) {
            names.emplace_back(ap.ssid);
            EXPECT_EQ(ap.primaryChannel, 11);
            EXPECT_EQ(ap.rssi, -60);
            EXPECT_EQ(ap.authMode, 3);
        }));
    EXPECT_EQ(names, std::vector<std::string>{"office"});
    // without force and with a list: answered at once from the list
    f.request(wm::RequestNetworkInformation::Encode, wm::RequestNetworkInformation::Payload{.forceNewSearch = false}, 4);
    EXPECT_EQ(f.wifi.scans, 1);
    ASSERT_EQ(f.server.sent.size(), 2u);
    EXPECT_EQ(f.server.sent[1].header().correlationId, 4);
}

TEST(WifiManager, AnswerToAClosedPageIsDropped) {
    Fixture f;
    f.connect_request("office", "password1");
    f.server.disconnect(0);
    f.wifi.state = StaState::connected;
    f.run_for(100);
    EXPECT_TRUE(f.server.sent.empty());
    EXPECT_EQ(f.store.saves, 1);  // the join itself counts
}

TEST(WifiManager, DisconnectForgetsTheNetworkAndOpensTheAccessPoint) {
    Fixture f{true};
    f.wifi.state = StaState::connected;
    f.run_for(100);
    f.server.sent.clear();
    f.request(wm::RequestWifiDisconnect::Encode, wm::RequestWifiDisconnect::Payload{}, 5);
    ASSERT_EQ(f.server.sent.size(), 1u);
    EXPECT_EQ(f.server.sent[0].header().messageTypeId, wm::ResponseWifiDisconnect::TYPE_ID);
    EXPECT_FALSE(f.store.stored);
    EXPECT_FALSE(f.plugin.has_credentials());
    EXPECT_TRUE(f.wifi.ap);
    EXPECT_EQ(f.wifi.state, StaState::idle);
}

TEST(WifiManager, InvalidCredentialsAreRefused) {
    Fixture f;
    f.connect_request("office", "short", 9);  // WPA2 needs 8..63 characters
    f.connect_request("", "password1", 10);
    ASSERT_EQ(f.server.sent.size(), 2u);
    EXPECT_EQ(f.server.sent[0].header().flags, WsProtocol::FLAG_ERROR);
    EXPECT_EQ(f.server.sent[1].header().correlationId, 10);
    EXPECT_EQ(f.wifi.connects, 0);
}

// ---- system plugin and update upload ----------------------------------------------------------------

namespace si = WsProtocol::systeminfo;
using namespace test::update_file;
using RecordFlash = test::Nor<4096, 2, 4>;
using SlotFlash = test::Nor<4096, 2 * 9, 4>;
using PackageFlash = test::Nor<4096, 2 * 5, 4>;
using Fw = rtos::update::FirmwareSlots<RecordFlash, SlotFlash>;
using Pkg = rtos::update::PackageSlots<PackageFlash>;

struct FakePort {
    rtos::web::SystemFacts f{.firmware_name = "webmanager", .firmware_version = "1.0", .firmware_date = "2026-12-01",
                             .compat = compat(1), .packages = true, .chip_model = "ESP32-S3", .chip_revision = 2,
                             .chip_cores = 2, .cpu_hz = 240'000'000, .flash_size = 8 << 20, .ram_size = 512 * 1024,
                             .ram_used = 300'000, .mac_wifi_sta = {0x7c, 0xdf, 0xa1, 0, 0, 1}};
    int restarts = 0;
    const rtos::web::SystemFacts& facts() const noexcept { return f; }
    std::int64_t uptime_s() const noexcept { return 42; }
    std::int64_t epoch_s() const noexcept { return 1'765'800'000; }
    float temperature_c() const noexcept { return 41.5f; }
    void restart() noexcept { ++restarts; }
};

constexpr std::array<rtos::web::Region, 4> layout{{
    {.label = "boot", .kind = rtos::web::RegionKind::boot, .slot = 0, .offset = 0, .size = 0x10000},
    {.label = "app0", .kind = rtos::web::RegionKind::firmware_slot, .slot = 0, .offset = 0x20000, .size = 9 * 4096},
    {.label = "app1", .kind = rtos::web::RegionKind::firmware_slot, .slot = 1, .offset = 0x29000, .size = 9 * 4096},
    {.label = "pkg0", .kind = rtos::web::RegionKind::package_slot, .slot = 0, .offset = 0x32000, .size = 5 * 4096},
}};

using System = rtos::web::SystemPlugin<FakePort, Fw, Pkg>;
using Upload = rtos::web::UpdateUpload<FakeServer, Fw, Pkg>;

struct Device {
    FakeServer server;
    FakePort port;
    RecordFlash records;
    SlotFlash slots;
    PackageFlash packages;
    Fw fw{records, slots, 0};
    Pkg pkg{packages};
    System system{port, layout, &fw, &pkg, &clock_ms};
    rtos::web::Manager<FakeServer, System> manager{system};
    Upload upload{&fw, &pkg, {.product = "webmanager", .chip = "esp32s3"},
                  {.magic = rtos::update::rto5s_magic, .target = "node1", .compat = compat(1), .max_firmware = 0, .max_package = 0}};
    int commits = 0;

    Device() {
        now_ms = 1000;
        pkg.mount(port.f.compat);
        server.handler = manager.websocket_handler();
        manager.attach(server, server.open.size());
        server.connect(0);
        upload.on_committed([](void* c, const rtos::update::ReceiveResult&) noexcept { ++static_cast<Device*>(c)->commits; }, this);
    }
    FakeServer::ApiResponse post(const std::vector<std::byte>& file, std::string_view path = "/upload/update", std::size_t chunk = 1500) {
        const auto h = upload.handler();
        FakeServer::ApiResponse out;
        if (!h.begin(h.context, {.id = 1, .path = path, .cookie = ""}, file.size(), out)) {
            return out;
        }
        for (std::size_t at = 0; at < file.size(); at += chunk) {
            if (!h.data(h.context, 1, std::span(file).subspan(at, std::min(chunk, file.size() - at)), out)) {
                return out;
            }
        }
        h.end(h.context, 1, out);
        return out;
    }
    si::ResponseSystemData::Payload system_data(std::vector<si::PartitionInfo::Payload>& parts) {
        server.sent.clear();
        std::array<std::uint8_t, 8> frame{};
        WsProtocol::WriteHeader(frame.data(), si::NAMESPACE_ID, si::RequestSystemData::TYPE_ID, 11, 0);
        server.receive(0, frame);
        si::ResponseSystemData::Payload p{};
        EXPECT_EQ(server.sent.size(), 1u);
        const auto& f = server.sent.at(0).frame;
        EXPECT_TRUE(si::ResponseSystemData::Decode(f.data(), f.size(), p));
        EXPECT_TRUE(si::DecodeResponseSystemDataPartitionsElements(p.partitionsData, p.partitionsDataSize, p.partitionsCount,
                                                                   [&](const si::PartitionInfo::Payload& x) { parts.push_back(x); }));
        return p;
    }
};

TEST(SystemPlugin, ShowsFirmwareChipAndFlashLayout) {
    Device d;
    std::vector<si::PartitionInfo::Payload> parts;
    const auto p = d.system_data(parts);
    EXPECT_STREQ(p.firmwareName, "webmanager");
    EXPECT_STREQ(p.chipModel, "ESP32-S3");
    EXPECT_EQ(p.cpuHz, 240'000'000u);
    EXPECT_FLOAT_EQ(p.chipTemperature, 41.5f);
    EXPECT_EQ(p.macAddressWifiSta.v[0], 0x7c);
    EXPECT_EQ(std::string(p.compatId).substr(0, 4), "0101");
    EXPECT_EQ(std::string(p.compatId).size(), 64u);
    EXPECT_FALSE(p.firmwarePendingVerify);
    ASSERT_EQ(parts.size(), 4u);
    EXPECT_STREQ(parts[0].label, "boot");
    EXPECT_EQ(parts[1].state, si::SlotState::Valid);  // the running one, flashed by cable
    EXPECT_TRUE(parts[1].running);
    EXPECT_STREQ(parts[1].appVersion, "1.0");
    EXPECT_EQ(parts[2].state, si::SlotState::Empty);
    EXPECT_EQ(parts[3].state, si::SlotState::Empty);
}

TEST(SystemPlugin, UploadedFirmwareAndPackageShowUpAndConfirm) {
    Device d;
    const auto r = d.post(make_file({info_part(info("webmanager", "esp32s3", "2.0")), {section::firmware, pattern(20'000, 1)}}, compat(2)));
    EXPECT_EQ(r.status, "200 OK");
    EXPECT_EQ(r.body, R"({"ok":true,"firmware":true,"package":false})");
    const auto r2 = d.post(make_file({{0x0001, pattern(3000, 2)}}, compat(1), "node1"));
    EXPECT_EQ(r2.body, R"({"ok":true,"firmware":false,"package":true})");
    EXPECT_EQ(d.commits, 2);
    d.pkg.mount(d.port.f.compat);
    std::vector<si::PartitionInfo::Payload> parts;
    (void)d.system_data(parts);
    EXPECT_EQ(parts[2].state, si::SlotState::Fresh);
    EXPECT_STREQ(parts[2].appVersion, "2.0");
    EXPECT_EQ(parts[2].sequence, 1u);
    EXPECT_EQ(parts[3].state, si::SlotState::Valid);
    EXPECT_TRUE(parts[3].running);
    EXPECT_STREQ(parts[3].appName, "test");
    EXPECT_STREQ(parts[3].appDate, "2025-12-15");  // created_unix of the fixture

    // the boot stage starts slot 1; the new firmware reports pending and confirms itself
    const auto decision = rtos::update::select(d.fw.record());
    ASSERT_TRUE(decision.write);
    ASSERT_TRUE(d.fw.write_record(*decision.write));
    Fw fw1{d.records, d.slots, 1};
    System system1{d.port, layout, &fw1, &d.pkg, &clock_ms};
    rtos::web::Manager<FakeServer, System> manager1{system1};
    FakeServer server1;
    server1.handler = manager1.websocket_handler();
    manager1.attach(server1, 4);
    server1.connect(0);
    std::array<std::uint8_t, 8> frame{};
    WsProtocol::WriteHeader(frame.data(), si::NAMESPACE_ID, si::RequestConfirmFirmware::TYPE_ID, 12, 0);
    EXPECT_TRUE(fw1.pending_verify());
    server1.receive(0, frame);
    ASSERT_EQ(server1.sent.size(), 1u);
    si::ResponseConfirmFirmware::Payload c{};
    ASSERT_TRUE(si::ResponseConfirmFirmware::Decode(server1.sent[0].frame.data(), server1.sent[0].frame.size(), c));
    EXPECT_TRUE(c.success);
    EXPECT_FALSE(fw1.pending_verify());
}

TEST(SystemPlugin, RestartComesAfterTheDelay) {
    Device d;
    std::array<std::uint8_t, 8> frame{};
    WsProtocol::WriteHeader(frame.data(), si::NAMESPACE_ID, si::RequestRestart::TYPE_ID, 0, 0);
    d.server.receive(0, frame);
    EXPECT_TRUE(d.server.sent.empty());
    d.system.service();
    EXPECT_EQ(d.port.restarts, 0);
    now_ms += 500;
    d.system.service();
    EXPECT_EQ(d.port.restarts, 1);
    d.system.service();
    EXPECT_EQ(d.port.restarts, 1);
}

TEST(UpdateUpload, RefusesForeignDamagedAndConcurrentUploads) {
    Device d;
    auto r = d.post(make_file({{0x0001, pattern(3000, 3)}}, compat(9)));
    EXPECT_EQ(r.status, "422 Unprocessable Content");
    EXPECT_EQ(r.body, R"({"ok":false,"error":"package does not fit this firmware: build package and firmware together"})");
    auto damaged = make_file({info_part(info()), {section::firmware, pattern(9000, 4)}}, compat(2));
    damaged.back() ^= std::byte{1};
    EXPECT_EQ(d.post(damaged).body, R"({"ok":false,"error":"checksum wrong: file damaged in transfer"})");
    EXPECT_EQ(d.post(make_file({info_part(info()), {section::firmware, pattern(Fw::max_image + 1, 5)}}, compat(2))).status,
              "413 Content Too Large");
    EXPECT_EQ(d.commits, 0);

    // a second upload while one runs
    const auto h = d.upload.handler();
    const auto file = make_file({{0x0001, pattern(3000, 6)}}, compat(1));
    FakeServer::ApiResponse out;
    ASSERT_TRUE(h.begin(h.context, {.id = 1, .path = "/upload/update", .cookie = ""}, file.size(), out));
    ASSERT_TRUE(h.data(h.context, 1, std::span(file).first(500), out));
    FakeServer::ApiResponse second;
    EXPECT_FALSE(h.begin(h.context, {.id = 2, .path = "/upload/update", .cookie = ""}, file.size(), second));
    EXPECT_EQ(second.status, "409 Conflict");
    h.cancel(h.context, 1);  // the first connection broke
    EXPECT_FALSE(d.upload.busy());
    EXPECT_EQ(d.post(file).status, "200 OK");
}

// ---- LED plugin (led_plugin.hpp) ------------------------------------------------------------

namespace lp = WsProtocol::led;

struct LedRecorder {
    static constexpr rtos::led::Chipset chipset = rtos::led::ws2812;
    static constexpr std::size_t max_bytes = 30;
    static inline std::vector<std::uint8_t> last;
    static void init() {}
    static bool send(std::span<const std::uint8_t> b) {
        last.assign(b.begin(), b.end());
        return true;
    }
    static bool busy() { return false; }
};
using Leds = rtos::led::Strip<LedRecorder, 2>;
using LedPluginT = rtos::web::LedPlugin<Leds>;

struct LedDevice {
    FakeServer server;
    Leds strip;
    std::vector<std::size_t> changed;
    LedPluginT plugin{strip, {[](void* c, std::size_t i) noexcept { static_cast<LedDevice*>(c)->changed.push_back(i); }, this}};
    rtos::web::Manager<FakeServer, LedPluginT> manager{plugin};
    LedDevice() {
        strip.init();
        server.handler = manager.websocket_handler();
        manager.attach(server, server.open.size());
        server.connect(0);
    }
    template <class Payload>
    void request(std::size_t (*encode)(const Payload&, std::uint8_t*, std::size_t, std::uint16_t), const Payload& p) {
        std::array<std::uint8_t, 64> buf{};
        const std::size_t n = encode(p, buf.data(), buf.size(), 5);
        ASSERT_NE(n, 0u);
        server.receive(0, std::span(buf.data(), n));
    }
    lp::ResponseLed::Payload answer() {
        lp::ResponseLed::Payload p{};
        EXPECT_FALSE(server.sent.empty());
        const auto& f = server.sent.back().frame;
        EXPECT_TRUE(lp::ResponseLed::Decode(f.data(), f.size(), p));
        return p;
    }
};

TEST(LedPlugin, SetsAndReportsAPixel) {
    LedDevice d;
    d.request(lp::RequestSetLed::Encode, lp::RequestSetLed::Payload{.index = 1, .r = 200, .g = 100, .b = 0, .brightness = 255,
                                                                    .pattern = lp::PatternKind::Solid, .periodMs = 0, .flashCount = 0});
    auto a = d.answer();
    EXPECT_EQ(a.index, 1);
    EXPECT_EQ(a.count, 2);
    EXPECT_EQ(a.r, 200);
    EXPECT_EQ(a.pattern, lp::PatternKind::Solid);
    EXPECT_EQ(d.changed, (std::vector<std::size_t>{1}));
    EXPECT_TRUE(d.strip.refresh(0));
    EXPECT_EQ(LedRecorder::last, (std::vector<std::uint8_t>{0, 0, 0, 100, 200, 0}));

    d.request(lp::RequestSetLed::Encode, lp::RequestSetLed::Payload{.index = 0, .r = 0, .g = 0, .b = 255, .brightness = 127,
                                                                    .pattern = lp::PatternKind::Blink, .periodMs = 300, .flashCount = 0});
    d.request(lp::RequestLed::Encode, lp::RequestLed::Payload{.index = 0});
    a = d.answer();
    EXPECT_EQ(a.b, 255);
    EXPECT_EQ(a.brightness, 127);
    EXPECT_EQ(a.pattern, lp::PatternKind::Blink);
    EXPECT_EQ(a.periodMs, 300);
}

TEST(LedPlugin, NoSuchPixelIsAnError) {
    LedDevice d;
    d.request(lp::RequestLed::Encode, lp::RequestLed::Payload{.index = 2});
    ASSERT_EQ(d.server.sent.size(), 1u);
    EXPECT_EQ(d.server.sent[0].header().flags, WsProtocol::FLAG_ERROR);
    EXPECT_TRUE(d.changed.empty());
}

}  // namespace
