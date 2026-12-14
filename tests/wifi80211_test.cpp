// SPDX-License-Identifier: MIT
//
// IEEE 802.11 management frames (include/rtos/wifi): parsing beacons and probe responses
// (IEEE Std 802.11-2020 9.3.3, 9.4.2), the security from the RSN/WPA elements, building probe
// requests, and the heap-free scan table.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "rtos/wifi/frame.hpp"
#include "rtos/wifi/scan.hpp"

namespace {

namespace w = rtos::wifi;

/// A beacon from `bssid` with the given body elements behind timestamp, interval 100 TU and
/// `capability`.
std::vector<std::uint8_t> beacon(const w::MacAddress& bssid, std::uint16_t capability,
                                 const std::vector<std::uint8_t>& elements, std::uint8_t subtype = 0x80) {
    std::vector<std::uint8_t> f{subtype, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    f.insert(f.end(), bssid.begin(), bssid.end());
    f.insert(f.end(), bssid.begin(), bssid.end());
    f.insert(f.end(), {0x10, 0x00});                          // sequence 1
    f.insert(f.end(), {1, 2, 3, 4, 5, 6, 7, 8, 100, 0});      // timestamp, beacon interval
    f.push_back(static_cast<std::uint8_t>(capability));
    f.push_back(static_cast<std::uint8_t>(capability >> 8));
    f.insert(f.end(), elements.begin(), elements.end());
    return f;
}

constexpr w::MacAddress ap{0x02, 0x00, 0x00, 0x00, 0xA9, 0x01};

const std::vector<std::uint8_t> ssid_rates_ds6{0, 10, 'r', 't', 'o', '5', 's', '-', 'q', 'e', 'm', 'u',
                                               1, 8, 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24,
                                               3, 1, 6};

std::vector<std::uint8_t> with(std::vector<std::uint8_t> a, const std::vector<std::uint8_t>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

/// An RSN element: CCMP group and pairwise, the given AKM suite types (00-0F-AC).
std::vector<std::uint8_t> rsn(const std::vector<std::uint8_t>& akms) {
    std::vector<std::uint8_t> e{48, 0, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
                                static_cast<std::uint8_t>(akms.size()), 0};
    for (const std::uint8_t a : akms) {
        e.insert(e.end(), {0x00, 0x0F, 0xAC, a});
    }
    e.insert(e.end(), {0x00, 0x00});  // RSN capabilities
    e[1] = static_cast<std::uint8_t>(e.size() - 2);
    return e;
}

TEST(Wifi80211, ParsesTheSimulatedAccessPointsBeacon) {
    // the beacon tools/wifi_frames.py writes for the QEMU model: open, "rto5s-qemu", channel 6
    const auto f = beacon(ap, 0x0001, ssid_rates_ds6);
    const auto b = w::parse_bss(f);
    ASSERT_TRUE(b);
    EXPECT_EQ(b->bssid, ap);
    EXPECT_EQ(b->ssid_view(), "rto5s-qemu");
    EXPECT_EQ(b->channel, 6);
    EXPECT_EQ(b->beacon_interval_tu, 100);
    EXPECT_EQ(b->security, w::Security::open);
    const auto h = w::parse_management(f);
    ASSERT_TRUE(h);
    EXPECT_EQ(h->subtype, w::subtype::beacon);
    EXPECT_EQ(h->sequence, 1);
}

TEST(Wifi80211, SecurityFromTheElements) {
    EXPECT_EQ(w::parse_bss(beacon(ap, 0x0011, ssid_rates_ds6))->security, w::Security::wep);
    EXPECT_EQ(w::parse_bss(beacon(ap, 0x0011, with(ssid_rates_ds6, rsn({2}))))->security, w::Security::wpa2_psk);
    EXPECT_EQ(w::parse_bss(beacon(ap, 0x0011, with(ssid_rates_ds6, rsn({6}))))->security, w::Security::wpa2_psk);
    EXPECT_EQ(w::parse_bss(beacon(ap, 0x0011, with(ssid_rates_ds6, rsn({8}))))->security, w::Security::wpa3_sae);
    EXPECT_EQ(w::parse_bss(beacon(ap, 0x0011, with(ssid_rates_ds6, rsn({2, 8}))))->security, w::Security::wpa2_wpa3);
    EXPECT_EQ(w::parse_bss(beacon(ap, 0x0011, with(ssid_rates_ds6, rsn({1}))))->security, w::Security::enterprise);
    // WPA (version 1): vendor element 00-50-F2 type 1, TKIP, AKM PSK
    const std::vector<std::uint8_t> wpa{221, 22, 0x00, 0x50, 0xF2, 1, 1, 0, 0x00, 0x50, 0xF2, 2,
                                        1, 0, 0x00, 0x50, 0xF2, 2, 1, 0, 0x00, 0x50, 0xF2, 2};
    EXPECT_EQ(w::parse_bss(beacon(ap, 0x0011, with(ssid_rates_ds6, wpa)))->security, w::Security::wpa_psk);
    // RSN and WPA: RSN wins
    EXPECT_EQ(w::parse_bss(beacon(ap, 0x0011, with(with(ssid_rates_ds6, rsn({2})), wpa)))->security,
              w::Security::wpa2_psk);
}

TEST(Wifi80211, ChannelFromHtOperationWithoutDsElement) {
    const std::vector<std::uint8_t> ht_op{61, 22, 11, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const auto b = w::parse_bss(beacon(ap, 1, with({0, 0}, ht_op)));
    ASSERT_TRUE(b);
    EXPECT_EQ(b->channel, 11);
    EXPECT_EQ(b->ssid_length, 0);  // hidden SSID
}

TEST(Wifi80211, RejectsWhatIsNoBeacon) {
    auto f = beacon(ap, 1, ssid_rates_ds6);
    EXPECT_TRUE(w::parse_bss(beacon(ap, 1, ssid_rates_ds6, 0x50)));  // probe response
    EXPECT_FALSE(w::parse_bss(beacon(ap, 1, ssid_rates_ds6, 0x40)));  // probe request
    f[0] = 0x88;  // QoS data
    EXPECT_FALSE(w::parse_bss(f));
    EXPECT_FALSE(w::parse_bss(std::span(f).first(w::header_bytes + 11)));  // fixed fields cut
}

TEST(Wifi80211, ElementsStopAtTheFirstTruncatedOne) {
    // the SSID is complete, the DS element claims 5 bytes of which 1 is there
    const auto b = w::parse_bss(beacon(ap, 1, {0, 2, 'a', 'b', 3, 5, 6}));
    ASSERT_TRUE(b);
    EXPECT_EQ(b->ssid_view(), "ab");
    EXPECT_EQ(b->channel, 0);
    // an SSID element longer than 32 bytes is cut to 32
    std::vector<std::uint8_t> long_ssid{0, 40};
    long_ssid.resize(42, 'x');
    EXPECT_EQ(w::parse_bss(beacon(ap, 1, long_ssid))->ssid_length, 32);
    // a truncated RSN element: security falls back to the RSN default without AKMs
    EXPECT_EQ(w::parse_bss(beacon(ap, 0x11, {48, 2, 1, 0}))->security, w::Security::enterprise);
}

TEST(Wifi80211, BuildsAProbeRequest) {
    std::array<std::uint8_t, 80> out{};
    const w::MacAddress sta{0x02, 0x00, 0x00, 0x00, 0x53, 0x01};
    const std::size_t n = w::build_probe_request(out, sta, "lab", 0x123);
    const std::vector<std::uint8_t> expected{
        0x40, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x02, 0x00, 0x00, 0x00, 0x53, 0x01,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x30, 0x12,  // sequence 0x123 in bits 15..4
        0, 3, 'l', 'a', 'b', 1, 8, 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24, 50, 4, 0x30, 0x48, 0x60, 0x6C};
    EXPECT_EQ(std::vector<std::uint8_t>(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(n)), expected);
    const auto h = w::parse_management(std::span(out).first(n));
    ASSERT_TRUE(h);
    EXPECT_EQ(h->subtype, w::subtype::probe_request);
    EXPECT_EQ(h->sequence, 0x123);
    EXPECT_EQ(w::Elements(std::span(out).subspan(w::header_bytes, n - w::header_bytes)).find(0)->size(), 3u);
}

TEST(Wifi80211, ScanTableKeepsOneEntryPerBssidAndTheStrongest) {
    w::ScanTable<2> t;
    w::MacAddress a = ap, b = ap, c = ap;
    b[5] = 2;
    c[5] = 3;
    EXPECT_TRUE(t.add(beacon(a, 1, ssid_rates_ds6), -70, 6));
    EXPECT_TRUE(t.add(beacon(a, 1, ssid_rates_ds6), -60, 6));  // same BSS, stronger
    EXPECT_TRUE(t.add(beacon(a, 1, ssid_rates_ds6), -80, 6));  // same BSS, weaker: keeps -60
    EXPECT_EQ(t.size(), 1u);
    EXPECT_TRUE(t.add(beacon(b, 1, {0, 1, 'b'}), -90, 11));     // no DS element: receiver's channel
    EXPECT_TRUE(t.add(beacon(c, 1, {0, 1, 'c'}), -95, 1));      // full, weaker than all: dropped
    EXPECT_TRUE(t.add(beacon(c, 1, {0, 1, 'c'}), -50, 1));      // full, replaces the weakest (b)
    EXPECT_FALSE(t.add(std::vector<std::uint8_t>{0x40, 0}, -10, 1));
    const auto s = t.sorted();
    ASSERT_EQ(s.size(), 2u);
    EXPECT_EQ(s[0].bssid, c);
    EXPECT_EQ(s[0].rssi_dbm, -50);
    EXPECT_EQ(s[1].bssid, a);
    EXPECT_EQ(s[1].rssi_dbm, -60);
}

}  // namespace
