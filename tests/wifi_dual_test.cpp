// SPDX-License-Identifier: MIT
//
// rtos::wifi::Dual: station and access point on one radio, over a simulated air with channels: a
// router (an AccessPoint) on channel 6, a phone (a Link) that joins the device's set-up access
// point, and the device itself.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <utility>
#include <span>
#include <vector>

#include "rtos/net/driver.hpp"
#include "rtos/net/packet.hpp"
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
        if (r != this && r->channel == channel) r->inbox.emplace_back(f.begin(), f.end());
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
    run(14 * 130);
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

}  // namespace
