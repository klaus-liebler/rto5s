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

#include "rtos/web/manager.hpp"
#include "rtos/web/wifi_manager.hpp"

namespace {

namespace wm = WsProtocol::wifimanager;
using rtos::web::StaState;

struct FakeServer {
    using SessionId = std::uint8_t;
    static constexpr std::size_t max_message = 1536;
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
        plugin.begin();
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

}  // namespace
