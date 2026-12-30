// SPDX-License-Identifier: MIT
//
// rtos::wifi::Dual: station and access point on one radio, over a simulated air with channels: a
// router (an AccessPoint) on channel 6, a phone (a Link) that joins the device's set-up access
// point, and the device itself.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <string_view>
#include <utility>
#include <span>
#include <vector>

#include "rtos/net/driver.hpp"
#include "rtos/net/dhcp_server.hpp"
#include "rtos/net/packet.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/web/wifi_dual_control.hpp"
#include "rtos/wifi/dual.hpp"
#include "rtos/wifi/wpa_crypto.hpp"

namespace {

namespace w = rtos::wifi;
namespace net = rtos::net;
using Bytes = std::vector<std::uint8_t>;
using Pool = net::PacketPool<16>;

std::uint32_t now_ms = 1000;
std::uint32_t clock_ms() noexcept { return now_ms; }
std::uint8_t random_seed = 1;
void fill_random(std::span<std::uint8_t> out) noexcept {
    for (auto& b : out) b = random_seed = static_cast<std::uint8_t>(random_seed * 37 + 11);
}

struct Air;
/// A radio on one channel: hears what others send on it.
struct AirRadio {
    Air* air = nullptr;
    std::uint8_t channel = 1;
    std::deque<Bytes> inbox;
    bool listening = true;  ///< false: the receiver is off, frames on the air pass it by
    bool transmit(std::span<const std::uint8_t> f);
    bool set_channel(std::uint8_t ch) {
        channel = ch;
        inbox.clear();
        return true;
    }
    template <class F>
    std::size_t receive(F&& f) {
        std::size_t n = 0;
        for (; !inbox.empty(); ++n) {
            const Bytes frame = std::move(inbox.front());
            inbox.pop_front();
            if constexpr (std::is_invocable_v<F, std::span<const std::uint8_t>, std::int8_t>) {
                f(std::span<const std::uint8_t>(frame), std::int8_t{-40});
            } else {
                f(std::span<const std::uint8_t>(frame));
            }
        }
        return n;
    }
};
struct Air {
    std::vector<AirRadio*> radios;
    std::vector<std::pair<std::uint8_t, Bytes>> log;  ///< channel, frame
    void attach(AirRadio& r, std::uint8_t ch) {
        r.air = this;
        r.channel = ch;
        radios.push_back(&r);
    }
};
bool AirRadio::transmit(std::span<const std::uint8_t> f) {
    air->log.emplace_back(channel, Bytes(f.begin(), f.end()));
    for (AirRadio* r : air->radios) {
        if (r != this && r->channel == channel && r->listening) r->inbox.emplace_back(f.begin(), f.end());
    }
    return true;
}
static_assert(w::DualRadio<AirRadio>);

using Device = w::Dual<AirRadio, Pool>;
using Router = w::AccessPoint<AirRadio, Pool, 2, 8>;
using Phone = w::Link<AirRadio, Pool, 8>;
static_assert(net::NetDriver<Device::Sta> && net::NetDriver<Device::Ap>);

constexpr w::MacAddress device_sta{0x02, 0x00, 0x00, 0x00, 0xD0, 0x01};
constexpr w::MacAddress device_ap{0x02, 0x00, 0x00, 0x00, 0xD0, 0x02};
constexpr w::MacAddress router_mac{0x02, 0x00, 0x00, 0x00, 0xA0, 0x01};
constexpr w::MacAddress phone_mac{0x02, 0x00, 0x00, 0x00, 0x51, 0x01};

net::PacketRef ethernet(Pool& pool, const w::MacAddress& to, const w::MacAddress& from, const Bytes& payload) {
    net::PacketRef p = pool.allocate(0);
    Bytes e(to.begin(), to.end());
    e.insert(e.end(), from.begin(), from.end());
    e.insert(e.end(), {0x08, 0x00});
    e.insert(e.end(), payload.begin(), payload.end());
    p->append(std::as_bytes(std::span<const std::uint8_t>(e)));
    return p;
}
Bytes payload_of(const net::PacketRef& p) {
    const auto* d = reinterpret_cast<const std::uint8_t*>(p->data());
    return {d + 14, d + p->size()};
}

struct WifiDual : ::testing::Test {
    void SetUp() override {
        now_ms = 1000;
        air.attach(device_radio, 1);
        air.attach(router_radio, 6);
        air.attach(phone_radio, 1);
        ASSERT_TRUE(router.start("home", "home-passphrase", 6));
    }
    void run(std::uint32_t ms) {
        for (std::uint32_t t = 0; t < ms; t += 10) {
            device.service();
            router.service();
            phone.service();
            now_ms += 10;
        }
    }
    /// The phone joins the device's access point, from a beacon on the phone radio's channel.
    bool phone_joins() {
        air.log.clear();
        run(120);
        std::optional<w::Bss> bss;
        for (const auto& [ch, f] : air.log) {
            if (auto b = w::parse_bss(f); b && ch == phone_radio.channel && b->bssid == device_ap) bss = b;
        }
        w::Pmk pmk{};
        if (!bss || !w::pmk_from_passphrase("setup-passphrase", bss->ssid_view(), pmk) || !phone.join(*bss, pmk)) {
            return false;
        }
        run(200);
        return phone.link_up();
    }

    Air air;
    AirRadio device_radio, router_radio, phone_radio;
    Pool sta_pool, ap_pool, router_pool, phone_pool;
    Device device{device_radio, sta_pool, ap_pool, device_sta, device_ap, clock_ms, fill_random};
    Router router{router_radio, router_pool, router_mac, clock_ms, fill_random};
    Phone phone{phone_radio, phone_pool, phone_mac, clock_ms, fill_random};
};

TEST_F(WifiDual, SetUpAccessPointThenJoinTheRouterWhileItStaysOpen) {
    ASSERT_TRUE(device.ap_start("rto5s-setup", "setup-passphrase", 1));
    EXPECT_EQ(device.channel(), 1);
    ASSERT_TRUE(phone_joins());
    EXPECT_EQ(device.access_point().station_count(), 1u);

    // the scan: every channel, then back; the router answers on 6
    ASSERT_TRUE(device.scan_start());
    EXPECT_TRUE(device.scan_busy());
    run(14 * 160);
    EXPECT_FALSE(device.scan_busy());
    EXPECT_EQ(device.channel(), 1);
    const auto results = device.scan_results();
    const auto home = std::ranges::find_if(results, [](const w::Bss& b) { return b.ssid_view() == "home"; });
    ASSERT_NE(home, results.end());
    EXPECT_EQ(home->channel, 6);
    EXPECT_EQ(home->bssid, router_mac);

    // the join moves the radio to 6 and the access point with it
    w::Pmk pmk{};
    ASSERT_TRUE(w::pmk_from_passphrase("home-passphrase", "home", pmk));
    ASSERT_TRUE(device.join(*home, pmk));
    EXPECT_EQ(device.channel(), 6);
    EXPECT_EQ(device.access_point().channel(), 6);
    EXPECT_TRUE(device.access_point().running());
    run(300);
    EXPECT_TRUE(device.station().link_up());
    EXPECT_EQ(router.station_count(), 1u);

    // the phone finds the access point on 6 and joins again
    phone.leave();
    phone_radio.set_channel(6);
    ASSERT_TRUE(phone_joins());

    // both roles carry data at once: phone -> device's access point, router -> device's station
    ASSERT_TRUE(phone.transmit(ethernet(phone_pool, device_ap, phone_mac, {0x45, 1})));
    ASSERT_TRUE(router.transmit(ethernet(router_pool, device_sta, router_mac, {0x45, 2})));
    run(10);
    net::PacketRef in = device.access_point().receive();
    ASSERT_TRUE(in);
    EXPECT_EQ(payload_of(in), (Bytes{0x45, 1}));
    in = device.station().receive();
    ASSERT_TRUE(in);
    EXPECT_EQ(payload_of(in), (Bytes{0x45, 2}));
    EXPECT_FALSE(device.access_point().receive());
    EXPECT_FALSE(device.station().receive());

    // ... and back
    ASSERT_TRUE(device.access_point().transmit(ethernet(ap_pool, phone_mac, device_ap, {0x45, 3})));
    ASSERT_TRUE(device.station().transmit(ethernet(sta_pool, router_mac, device_sta, {0x45, 4})));
    in = phone.receive();
    ASSERT_TRUE(in);
    EXPECT_EQ(payload_of(in), (Bytes{0x45, 3}));
    in = router.receive();
    ASSERT_TRUE(in);
    EXPECT_EQ(payload_of(in), (Bytes{0x45, 4}));
    EXPECT_EQ(device.station().stats().rx_undecryptable, 0u);
    EXPECT_EQ(device.access_point().stats().rx_undecryptable, 0u);

    // the access point closes; the station stays
    device.ap_stop();
    run(50);
    EXPECT_FALSE(device.access_point().running());
    EXPECT_TRUE(device.station().link_up());
}

TEST_F(WifiDual, ForeignFramesAndOtherNetworksReachNeitherRole) {
    ASSERT_TRUE(device.ap_start("rto5s-setup", "setup-passphrase", 6));
    device_radio.set_channel(6);
    // the router's beacons: into the scan table, not to the station (not joined)
    run(300);
    EXPECT_EQ(device.stats().to_station, 0u);
    EXPECT_GE(device.scan_results().size(), 1u);
    // a phone that joins the router: its frames are foreign to the device
    w::Pmk pmk{};
    ASSERT_TRUE(w::pmk_from_passphrase("home-passphrase", "home", pmk));
    const w::Bss home = device.scan_results()[0];
    phone_radio.set_channel(6);
    ASSERT_TRUE(phone.join(home, pmk));
    run(300);
    ASSERT_TRUE(phone.link_up());
    EXPECT_GT(device.stats().foreign, 0u);
    EXPECT_EQ(device.access_point().station_count(), 0u);
    EXPECT_EQ(device.stats().queue_full, 0u);
}

// ---- power save of the station: only while the access point is closed -------------------------
/// The air radio with a receiver that can sleep (rtos::wifi::PowerRadio).
struct SleepyAirRadio : AirRadio {
    std::uint32_t switched_off = 0;
    bool set_receiver(bool on) {
        if (!on && listening) ++switched_off;
        listening = on;
        return true;
    }
    bool tx_idle() { return true; }
    bool tx_acked() { return true; }
};
static_assert(w::DualRadio<SleepyAirRadio> && w::PowerRadio<SleepyAirRadio>);

TEST(WifiDualPowerSave, StationSleepsOnlyWhileTheAccessPointIsClosed) {
    now_ms = 1000;
    Air air;
    SleepyAirRadio device_radio;
    AirRadio router_radio;
    air.attach(device_radio, 6);
    air.attach(router_radio, 6);
    Pool sta_pool, ap_pool, router_pool;
    constexpr w::DualConfig config{.power_save = {.mode = w::PowerSave::min_modem}};
    w::Dual<SleepyAirRadio, Pool, config> device{device_radio, sta_pool, ap_pool, device_sta, device_ap, clock_ms, fill_random};
    static_assert(decltype(device)::Sta::power_save);
    Router router{router_radio, router_pool, router_mac, clock_ms, fill_random};
    ASSERT_TRUE(router.start("home", "home-passphrase", 6));
    const auto run = [&](std::uint32_t ms) {
        for (std::uint32_t t = 0; t < ms; ++t) {
            router.service();
            device.service();
            ++now_ms;
        }
    };
    run(300);  // the router's beacons: the scan table
    const auto home = std::ranges::find_if(device.scan_results(), [](const w::Bss& b) { return b.ssid_view() == "home"; });
    ASSERT_NE(home, device.scan_results().end());
    w::Pmk pmk{};
    ASSERT_TRUE(w::pmk_from_passphrase("home-passphrase", "home", pmk));
    ASSERT_TRUE(device.join(*home, pmk));
    run(300);
    ASSERT_TRUE(device.station().link_up());
    run(3000);  // startup_awake_ms, then the receiver sleeps between the beacons
    EXPECT_GT(device_radio.switched_off, 5u);
    EXPECT_GT(device.station().power_stats().beacons, 5u);
    EXPECT_EQ(device.station().ps_state() == decltype(device)::Sta::PsState::awake, false);

    // the access point opens: the receiver stays on, the station tells the router PM 0
    ASSERT_TRUE(device.ap_start("rto5s-setup", "setup-passphrase", 6));
    EXPECT_TRUE(device_radio.listening);
    const auto off = device_radio.switched_off;
    run(1000);
    EXPECT_EQ(device_radio.switched_off, off);
    EXPECT_TRUE(device_radio.listening);
    EXPECT_EQ(device.station().ps_state(), decltype(device)::Sta::PsState::awake);

    // closed again: sleeping again
    device.ap_stop();
    run(1000);
    EXPECT_GT(device_radio.switched_off, off);
    EXPECT_TRUE(device.station().link_up());
}

// ---- DualWifiControl: the Wi-Fi manager's adapter, with IP over both roles ----------------------
using IpPool = net::PacketPool<32>;
using IpStack = net::Stack<IpPool>;
using IpDevice = w::Dual<AirRadio, IpPool>;
using IpRouter = w::AccessPoint<AirRadio, IpPool, 2, 8>;
using Control = rtos::web::DualWifiControl<IpDevice, IpStack>;
static_assert(rtos::web::WifiControl<Control>);
static_assert(net::NetService<Control> && net::NetService<IpDevice>);

constexpr auto router_ip = net::Ipv4Address::from(192, 168, 178, 1);
constexpr auto device_ap_ip = net::Ipv4Address::from(192, 168, 4, 1);
constexpr auto mask24 = net::Ipv4Address::from(255, 255, 255, 0);

struct WifiDualControl : ::testing::Test {
    void SetUp() override {
        now_ms = 1000;
        air.attach(device_radio, 1);
        air.attach(router_radio, 6);
        ASSERT_TRUE(router.start("home", "home-passphrase", 6));
        ASSERT_EQ(router_stack.attach(router, {router_ip, mask24, {}}), 0);
        ASSERT_EQ(device_stack.attach(device.station()), 0);
        ASSERT_EQ(device_stack.attach(device.access_point(), {device_ap_ip, mask24, {}}), 1);
        router_stack.set_random([](void*) noexcept -> std::uint32_t { return 4711; }, nullptr);
        device_stack.set_random([](void*) noexcept -> std::uint32_t { return 100000; }, nullptr);
        router_stack.poll(now_ms);
        device_stack.poll(now_ms);
        ASSERT_TRUE(router_loop.start<"dhcpd">());
        device_loop.start<"control">();
    }
    void run(std::uint32_t ms) {
        for (std::uint32_t t = 0; t < ms; t += 10) {
            now_ms += 10;
            (void)router_loop.run_once(now_ms);
            (void)device_loop.run_once(now_ms);
        }
    }

    Air air;
    AirRadio device_radio, router_radio;
    IpPool sta_pool, ap_pool, router_pool;
    IpDevice device{device_radio, sta_pool, ap_pool, device_sta, device_ap, clock_ms, fill_random};
    IpRouter router{router_radio, router_pool, router_mac, clock_ms, fill_random};
    IpStack router_stack{router_pool};
    IpStack device_stack{sta_pool};
    net::DhcpServer<IpStack> router_dhcp{router_stack, 0, {.first = net::Ipv4Address::from(192, 168, 178, 20),
                                                           .count = 2, .router = router_ip}};
    Control control{device, device_stack, 0, "esp32s3", device_ap_ip};
    net::NetRuntime<IpStack, net::ListedService<"wifi", IpRouter>, net::ListedService<"dhcpd", decltype(router_dhcp)>>
        router_loop{router_stack, net::service<"wifi">(router), net::service<"dhcpd">(router_dhcp)};
    net::NetRuntime<IpStack, net::ListedService<"wifi", IpDevice>, net::ListedService<"control", Control>>
        device_loop{device_stack, net::service<"wifi">(device), net::service<"control">(control)};
};

TEST_F(WifiDualControl, ConnectScansJoinsAndTakesALease) {
    using rtos::web::StaState;
    ASSERT_TRUE(control.ap_start({.ssid = "rto5s-setup", .passphrase = "setup-passphrase", .channel = 1}));
    EXPECT_TRUE(control.ap_active());
    EXPECT_EQ(control.ap_address(), 0x0104A8C0u);  // 192.168.4.1, first octet lowest

    // no scan yet: the connect scans first
    ASSERT_TRUE(control.sta_connect("home", "home-passphrase"));
    EXPECT_EQ(control.sta_state(), StaState::connecting);
    EXPECT_TRUE(control.scan_busy());
    run(20'000);  // scan (13 x 150 ms), join, DHCP with the client's ARP probe
    // the connect's scan names the network in its probe requests (hidden networks, no wait for a
    // beacon): two per channel, on every channel
    std::array<int, 14> probes{};
    for (const auto& [ch, f] : air.log) {
        if (f[0] == w::subtype::probe_request && f[24] == 0 && f[25] == 4 && std::string_view(reinterpret_cast<const char*>(&f[26]), 4) == "home") {
            ++probes[ch];
        }
    }
    for (std::size_t ch = 1; ch <= 13; ++ch) EXPECT_EQ(probes[ch], 2) << "channel " << ch;
    ASSERT_EQ(control.sta_state(), StaState::connected);
    const auto info = control.sta_info();
    EXPECT_EQ(info.ip, 0x14B2A8C0u);  // 192.168.178.20
    EXPECT_EQ(info.gateway, 0x01B2A8C0u);
    EXPECT_EQ(info.channel, 6);
    EXPECT_EQ(control.channel(), 6);
    EXPECT_TRUE(control.ap_active());  // the access point stays, on the station's channel
    EXPECT_EQ(device.access_point().channel(), 6);

    // the router loses its network: the station follows, the state says so
    router.stop();
    run(12'000);
    EXPECT_EQ(control.sta_state(), StaState::failed);

    // a network that is not there
    ASSERT_TRUE(control.sta_connect("elsewhere", "some-passphrase"));
    run(3'000);
    EXPECT_EQ(control.sta_state(), StaState::failed);
    control.sta_disconnect();
    EXPECT_EQ(control.sta_state(), StaState::idle);
}

// An Android hotspot deauthenticates the station (reason 3) ~110 ms after a complete 4-way
// handshake in every other boot of the station, and once more if the station joins again at
// once; a join some 200 ms later holds (board, 2026-12-15). Combination: the BSS ends the
// association right after the join succeeded + a rejoin needs a pause. The connect must rejoin
// on its own, after a pause, instead of failing until the manager's next retry (30 s later).
TEST_F(WifiDualControl, RejoinsAfterTheBssEndsTheFirstAssociation) {
    using rtos::web::StaState;
    ASSERT_TRUE(control.sta_connect("home", "home-passphrase"));
    while (device.station().state() != IpDevice::Sta::State::up) {
        ASSERT_LT(now_ms, 10'000u);
        run(10);
    }
    run(110);
    std::array<std::uint8_t, 32> f{};
    const std::size_t n = w::build_deauthentication_from_ap(f, device_sta, router_mac, 3, 77);
    device_radio.inbox.emplace_back(f.begin(), f.begin() + static_cast<std::ptrdiff_t>(n));
    const std::uint32_t kicked = now_ms;
    // the device's next authentication request waits for the pause (a join at once is
    // deauthenticated again)
    std::size_t seen = air.log.size();
    std::uint32_t auth_at = 0;
    while (auth_at == 0 && now_ms - kicked < 5'000) {
        run(10);
        for (; seen < air.log.size(); ++seen) {
            const Bytes& g = air.log[seen].second;
            if (g[0] == w::subtype::authentication && std::equal(device_sta.begin(), device_sta.end(), g.begin() + 10)) {
                auth_at = now_ms;
            }
        }
    }
    ASSERT_NE(auth_at, 0u) << "no rejoin";
    EXPECT_GE(auth_at - kicked, 200u);  // measured: a join ~200 ms later holds
    run(20'000);
    EXPECT_EQ(control.sta_state(), StaState::connected);
}

// A Fritzbox disassociates (reason 8) the first join after a reboot of the station, which it
// still had associated: the disassociation arrives while the station authenticates (board,
// 2026-12-15). Combination: a stale association at the AP + a connect that failed at once on a
// join ended by the BSS (only a link lost after the join was rejoined) - the manager's retry came
// 30 s later. The connect must join again after the pause.
TEST_F(WifiDualControl, RejoinsWhenTheBssEndsTheJoin) {
    using rtos::web::StaState;
    ASSERT_TRUE(control.sta_connect("home", "home-passphrase"));
    while (device.station().station().state() != std::remove_cvref_t<decltype(device.station().station())>::State::authenticating) {
        ASSERT_LT(now_ms, 10'000u);
        run(10);
    }
    std::array<std::uint8_t, 32> f{};
    const std::size_t n = w::build_deauthentication_from_ap(f, device_sta, router_mac, 8, 78);
    f[0] = 0xA0;  // disassociation
    device_radio.inbox.emplace_back(f.begin(), f.begin() + static_cast<std::ptrdiff_t>(n));
    run(10);
    const std::uint32_t kicked = now_ms;
    while (control.sta_state() != StaState::connected && control.sta_state() != StaState::failed &&
           now_ms - kicked < 20'000) {
        run(10);
    }
    EXPECT_EQ(control.sta_state(), StaState::connected);
    EXPECT_LT(now_ms - kicked, 10'000u);  // not the manager's retry 30 s later
}

// The combination: the access point falls silent (no deauthentication) and comes back on another
// channel. The station must notice, and the connect after the failed rejoins must scan again: the
// last scan still lists the BSS on its old channel, every join from it fails there.
TEST_F(WifiDualControl, FindsTheNetworkAgainOnAnotherChannel) {
    using rtos::web::StaState;
    ASSERT_TRUE(control.sta_connect("home", "home-passphrase"));
    run(20'000);
    ASSERT_EQ(control.sta_state(), StaState::connected);
    router_radio.set_channel(11);
    ASSERT_TRUE(router.start("home", "home-passphrase", 11));
    run(15'000);
    ASSERT_EQ(control.sta_state(), StaState::failed);
    EXPECT_EQ(control.failure(), Control::Failure::join_failed);  // the rejoins on the old channel
    EXPECT_EQ(device.station().stats().losses, 1u);
    ASSERT_TRUE(control.sta_connect("home", "home-passphrase"));  // the manager's retry
    run(20'000);
    EXPECT_EQ(control.sta_state(), StaState::connected);
    EXPECT_EQ(control.channel(), 11);
}

}  // namespace
