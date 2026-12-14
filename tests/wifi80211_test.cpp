// SPDX-License-Identifier: MIT
//
// IEEE 802.11 management frames (include/rtos/wifi): parsing beacons and probe responses
// (IEEE Std 802.11-2020 9.3.3, 9.4.2), the security from the RSN/WPA elements, building probe
// requests, the heap-free scan table, and joining a BSS (authentication, association: 11.3).
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "rtos/wifi/frame.hpp"
#include "rtos/wifi/scan.hpp"
#include "rtos/wifi/station.hpp"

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

// ---- joining a BSS ---------------------------------------------------------------------------

struct FakeRadio {
    std::vector<std::vector<std::uint8_t>> sent;
    bool transmit(std::span<const std::uint8_t> f) {
        sent.emplace_back(f.begin(), f.end());
        return true;
    }
};

constexpr w::MacAddress sta{0x02, 0x00, 0x00, 0x00, 0x53, 0x01};

/// A management frame from the AP to the station with `body`.
std::vector<std::uint8_t> from_ap(std::uint8_t subtype, const std::vector<std::uint8_t>& body) {
    std::vector<std::uint8_t> f{subtype, 0, 0, 0};
    f.insert(f.end(), sta.begin(), sta.end());
    f.insert(f.end(), ap.begin(), ap.end());
    f.insert(f.end(), ap.begin(), ap.end());
    f.insert(f.end(), {0, 0});
    f.insert(f.end(), body.begin(), body.end());
    return f;
}

w::Bss wpa2_bss() {
    auto b = *w::parse_bss(beacon(ap, 0x0411, with(ssid_rates_ds6, rsn({2}))));
    EXPECT_EQ(b.security, w::Security::wpa2_psk);
    return b;
}

TEST(Wifi80211, AuthenticationAndAssociationFrames) {
    std::array<std::uint8_t, 128> out{};
    const std::size_t a = w::build_authentication(out, sta, ap, 5);
    const std::vector<std::uint8_t> auth{0xB0, 0, 0, 0, 0x02, 0, 0, 0, 0xA9, 0x01, 0x02, 0, 0, 0, 0x53, 0x01,
                                         0x02, 0, 0, 0, 0xA9, 0x01, 0x50, 0x00, 0, 0, 1, 0, 0, 0};
    EXPECT_EQ(std::vector<std::uint8_t>(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(a)), auth);

    const std::size_t n = w::build_association_request(out, sta, ap, "lab", w::rsn_wpa2_psk_ccmp, 6);
    const std::span<const std::uint8_t> f(out.data(), n);
    EXPECT_EQ(f[0], w::subtype::association_request);
    // ESS, short preamble, short slot time and Privacy. Regression: without Privacy next to the RSN
    // element the Windows mobile hotspot refused the association with status 45 (invalid RSNE
    // capabilities) although the RSN element was the one other APs accept (board, 2026-12-14)
    EXPECT_EQ(w::load_le16(f, 24), 0x0431);
    EXPECT_EQ(w::load_le16(f, 26), 10);      // listen interval
    const w::Elements e(f.subspan(28));
    EXPECT_EQ(e.find(w::element::ssid)->size(), 3u);
    const auto rsn_element = e.find(w::element::rsn);
    ASSERT_TRUE(rsn_element);
    // what a WPA2 AP reads from it: CCMP pairwise, AKM PSK (the same parser as for beacons)
    EXPECT_EQ(w::detail::rsn_akms(*rsn_element, false).psk, true);
    EXPECT_EQ(rsn_element->size(), 20u);

    const std::size_t o = w::build_association_request(out, sta, ap, "lab", {}, 7);  // an open BSS
    EXPECT_EQ(w::load_le16(std::span<const std::uint8_t>(out.data(), o), 24), 0x0421);
    EXPECT_FALSE(w::Elements(std::span<const std::uint8_t>(out.data(), o).subspan(28)).find(w::element::rsn));
}

TEST(Wifi80211, DataFrames) {
    // EAPOL-Key from the AP in a QoS data frame (FromDS)
    std::vector<std::uint8_t> f{0x88, 0x02, 0, 0};
    f.insert(f.end(), sta.begin(), sta.end());
    f.insert(f.end(), ap.begin(), ap.end());
    f.insert(f.end(), ap.begin(), ap.end());
    f.insert(f.end(), {0x10, 0x00, 0x07, 0x00});  // sequence, QoS control (TID 7)
    f.insert(f.end(), {0xAA, 0xAA, 0x03, 0, 0, 0, 0x88, 0x8E, 2, 3, 0, 0x5F});
    const auto d = w::parse_data_from_ap(f);
    ASSERT_TRUE(d);
    EXPECT_EQ(d->destination, sta);
    EXPECT_EQ(d->bssid, ap);
    EXPECT_FALSE(d->is_protected);
    EXPECT_EQ(d->ethertype, w::ethertype_eapol);
    EXPECT_EQ(d->payload.size(), 4u);
    f[1] = 0x42;  // protected: no LLC/SNAP visible
    EXPECT_EQ(w::parse_data_from_ap(f)->ethertype, 0);
    f[1] = 0x01;  // ToDS: not from the AP
    EXPECT_FALSE(w::parse_data_from_ap(f));

    std::array<std::uint8_t, 64> out{};
    const std::array<std::uint8_t, 2> payload{1, 2};
    const std::size_t n = w::build_data_to_ap(out, sta, ap, ap, w::ethertype_eapol, payload, 1);
    EXPECT_EQ(n, 24u + 8u + 2u);
    EXPECT_EQ(out[0], 0x08);
    EXPECT_EQ(out[1], 0x01);
    EXPECT_EQ(w::address_at(out, 4), ap);
    EXPECT_EQ(w::address_at(out, 10), sta);
    EXPECT_EQ(out[30], 0x88);
    EXPECT_EQ(out[31], 0x8E);
}

TEST(Wifi80211, StationJoinsAWpa2Bss) {
    FakeRadio radio;
    w::Station<FakeRadio> station(radio, sta);
    using S = w::Station<FakeRadio>::State;
    ASSERT_TRUE(station.join(wpa2_bss(), 1000));
    EXPECT_EQ(station.state(), S::authenticating);
    ASSERT_EQ(radio.sent.size(), 1u);
    EXPECT_EQ(radio.sent[0][0], w::subtype::authentication);

    // a frame for someone else changes nothing
    auto other = from_ap(w::subtype::authentication, {0, 0, 2, 0, 0, 0});
    other[9] = 0x99;
    (void)station.on_frame(other, 1010);
    EXPECT_EQ(station.state(), S::authenticating);

    (void)station.on_frame(from_ap(w::subtype::authentication, {0, 0, 2, 0, 0, 0}), 1020);
    EXPECT_EQ(station.state(), S::associating);
    ASSERT_EQ(radio.sent.size(), 2u);
    EXPECT_EQ(radio.sent[1][0], w::subtype::association_request);
    EXPECT_TRUE(w::Elements(std::span<const std::uint8_t>(radio.sent[1]).subspan(28)).find(w::element::rsn));

    (void)station.on_frame(from_ap(w::subtype::association_response, {0x11, 0x04, 0, 0, 0x01, 0xC0}), 1030);
    EXPECT_EQ(station.state(), S::associated);
    EXPECT_EQ(station.aid(), 1);

    // the first EAPOL-Key message comes through
    std::vector<std::uint8_t> eapol{0x08, 0x02, 0, 0};
    eapol.insert(eapol.end(), sta.begin(), sta.end());
    eapol.insert(eapol.end(), ap.begin(), ap.end());
    eapol.insert(eapol.end(), ap.begin(), ap.end());
    eapol.insert(eapol.end(), {0, 0, 0xAA, 0xAA, 3, 0, 0, 0, 0x88, 0x8E, 2, 3, 0, 0});
    const auto d = station.on_frame(eapol, 1040);
    ASSERT_TRUE(d);
    EXPECT_EQ(d->ethertype, w::ethertype_eapol);
    EXPECT_TRUE(station.send_data(w::ethertype_eapol, d->payload));
    EXPECT_EQ(radio.sent.back()[1], 0x01);

    // the AP throws the station out
    (void)station.on_frame(from_ap(w::subtype::deauthentication, {15, 0}), 1050);
    EXPECT_EQ(station.state(), S::failed);
    EXPECT_EQ(station.status(), 15);  // 4-way handshake timeout
}

TEST(Wifi80211, StationRetriesAndGivesUp) {
    FakeRadio radio;
    w::Station<FakeRadio> station(radio, sta);
    using S = w::Station<FakeRadio>::State;
    ASSERT_TRUE(station.join(wpa2_bss(), 0xFFFF'FF00));  // across the counter's wrap
    station.poll(0xFFFF'FF00 + 199);
    EXPECT_EQ(radio.sent.size(), 1u);
    for (unsigned i = 1; i < w::Station<FakeRadio>::attempts; ++i) {
        station.poll(0xFFFF'FF00 + 200 * i);
        EXPECT_EQ(radio.sent.size(), i + 1);
    }
    station.poll(0xFFFF'FF00 + 200 * w::Station<FakeRadio>::attempts);
    EXPECT_EQ(station.state(), S::failed);

    // a refused association
    ASSERT_TRUE(station.join(wpa2_bss(), 0));
    (void)station.on_frame(from_ap(w::subtype::authentication, {0, 0, 2, 0, 0, 0}), 1);
    (void)station.on_frame(from_ap(w::subtype::association_response, {0x11, 0x04, 17, 0, 0, 0}), 2);
    EXPECT_EQ(station.state(), S::failed);
    EXPECT_EQ(station.status(), 17);  // AP cannot handle more stations

    // WPA3-only and enterprise BSSs are not joined (yet)
    auto sae = wpa2_bss();
    sae.security = w::Security::wpa3_sae;
    EXPECT_FALSE(station.join(sae, 0));
}

}  // namespace
