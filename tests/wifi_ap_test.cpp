// SPDX-License-Identifier: MIT
//
// The access point (include/rtos/wifi/access_point.hpp, authenticator.hpp, ap_frame.hpp): the
// authenticator against the independently computed handshake of wifi_handshake_vectors.hpp
// (message 1, 3 and the group message byte for byte), then the access point against the own
// station (link.hpp) over a simulated medium: beacon, join, 4-way handshake, Ethernet frames both
// ways under CCMP, broadcasts, relaying between two stations, group key renewal, a wrong
// passphrase, a full station table and an open BSS.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <vector>

#include "rtos/net/driver.hpp"
#include "rtos/net/packet.hpp"
#include "rtos/wifi/access_point.hpp"
#include "rtos/wifi/authenticator.hpp"
#include "rtos/wifi/handshake.hpp"
#include "rtos/wifi/link.hpp"
#include "rtos/wifi/wpa_crypto.hpp"
#include "wifi_handshake_vectors.hpp"

namespace {

namespace w = rtos::wifi;
namespace net = rtos::net;
using namespace wifi_vectors;
using Bytes = std::vector<std::uint8_t>;

TEST(WifiAp, AesKeyWrapRoundTrip) {
    // RFC 3394 4.1
    const std::array<std::uint8_t, 16> kek{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                           0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const std::array<std::uint8_t, 16> key{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                           0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    std::array<std::uint8_t, 24> wrapped{};
    ASSERT_TRUE(w::aes_key_wrap(kek, key, wrapped));
    EXPECT_EQ(Bytes(wrapped.begin(), wrapped.end()),
              (Bytes{0x1F, 0xA6, 0x8B, 0x0A, 0x81, 0x12, 0xB4, 0x47, 0xAE, 0xF3, 0x4B, 0xD8,
                     0xFB, 0x5A, 0x7B, 0x82, 0x9D, 0x3E, 0x86, 0x23, 0x71, 0xD2, 0xCF, 0xE5}));
    std::array<std::uint8_t, 16> small{};
    EXPECT_FALSE(w::aes_key_wrap(kek, std::span<const std::uint8_t>(key).first(8), small));
}

// ---- the authenticator against the vectors -------------------------------------------------------
w::GroupKey group_key(std::uint8_t first, std::uint8_t index, std::uint8_t rsc) {
    w::GroupKey g;
    for (std::size_t i = 0; i < 16; ++i) g.key[i] = static_cast<std::uint8_t>(first + i);
    g.length = 16;
    g.index = index;
    g.rsc[0] = rsc;
    return g;
}

struct WifiApAuthenticator : ::testing::Test {
    void SetUp() override {
        ASSERT_TRUE(w::pmk_from_passphrase("rto5s-test-passphrase", "rto5s-lab", pmk));
        for (std::size_t i = 0; i < anonce.size(); ++i) anonce[i] = static_cast<std::uint8_t>(i);
    }
    Bytes start() {
        const std::size_t n = a.start(pmk, aa, spa, ap_rsn, w::rsn_wpa2_psk_ccmp, anonce, group_key(0x40, 1, 5), out);
        return {out.begin(), out.begin() + static_cast<std::ptrdiff_t>(n)};
    }
    Bytes feed(const Bytes& f) {
        const std::size_t n = a.on_eapol(f, out);
        return {out.begin(), out.begin() + static_cast<std::ptrdiff_t>(n)};
    }
    w::Pmk pmk{};
    std::array<std::uint8_t, 32> anonce{};
    w::Authenticator a;
    std::array<std::uint8_t, 256> out{};
};

TEST_F(WifiApAuthenticator, ProducesTheHandshakeOfTheVectors) {
    EXPECT_EQ(start(), m1);
    EXPECT_EQ(feed(m2), m3);
    EXPECT_EQ(a.state(), w::Authenticator::State::message3_sent);
    EXPECT_TRUE(feed(m4).empty());
    EXPECT_EQ(a.state(), w::Authenticator::State::complete);
    EXPECT_EQ(a.last_drop(), w::Authenticator::Drop::none);
    const std::size_t n = a.rekey(group_key(0x60, 2, 9), out);
    EXPECT_EQ(Bytes(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(n)), g1);
    EXPECT_TRUE(feed(g2).empty());
    EXPECT_EQ(a.state(), w::Authenticator::State::complete);
}

TEST_F(WifiApAuthenticator, RejectsForgedStaleAndDowngradedAnswers) {
    (void)start();
    auto forged = m2;
    forged[90] ^= 1;  // MIC: a wrong passphrase looks the same
    EXPECT_TRUE(feed(forged).empty());
    EXPECT_EQ(a.last_drop(), w::Authenticator::Drop::bad_mic);
    EXPECT_EQ(a.state(), w::Authenticator::State::message1_sent);
    EXPECT_TRUE(feed(m4).empty());  // message 4 before message 3: an old replay counter
    EXPECT_EQ(a.last_drop(), w::Authenticator::Drop::replayed);
    // the station names other suites in message 2 than in its association request
    const std::array<std::uint8_t, 22> other_rsn{48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 2,
                                                 1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0};
    (void)a.start(pmk, aa, spa, ap_rsn, other_rsn, anonce, group_key(0x40, 1, 5), out);
    EXPECT_TRUE(feed(m2).empty());
    EXPECT_EQ(a.last_drop(), w::Authenticator::Drop::rsn_mismatch);
    EXPECT_EQ(a.state(), w::Authenticator::State::failed);
}

TEST_F(WifiApAuthenticator, RepeatsAndGivesUp) {
    (void)start();
    for (unsigned i = 1; i < w::Authenticator::attempts; ++i) {
        const std::size_t n = a.retry(out);
        ASSERT_EQ(n, m1.size());
        EXPECT_EQ(out[w::eapol::replay + 7], i + 1);  // a new replay counter each time
    }
    EXPECT_EQ(a.retry(out), 0u);
    EXPECT_EQ(a.state(), w::Authenticator::State::failed);
}

// ---- access point and stations over a simulated medium -------------------------------------------
std::uint32_t now_ms = 1000;
std::uint32_t clock_ms() noexcept { return now_ms; }
std::uint8_t random_seed = 1;
void fill_random(std::span<std::uint8_t> out) noexcept {
    for (auto& b : out) b = static_cast<std::uint8_t>(random_seed = static_cast<std::uint8_t>(random_seed * 37 + 11));
}

struct Air;
struct AirRadio {
    Air* air = nullptr;
    std::deque<Bytes> inbox;
    bool transmit(std::span<const std::uint8_t> f);
    template <class F>
    std::size_t receive(F&& f) {
        std::size_t n = 0;
        while (!inbox.empty()) {
            const Bytes frame = std::move(inbox.front());
            inbox.pop_front();
            f(std::span<const std::uint8_t>(frame));
            ++n;
        }
        return n;
    }
};
struct Air {
    std::vector<AirRadio*> radios;
    std::vector<Bytes> log;
    void attach(AirRadio& r) {
        r.air = this;
        radios.push_back(&r);
    }
};
bool AirRadio::transmit(std::span<const std::uint8_t> f) {
    air->log.emplace_back(f.begin(), f.end());
    for (AirRadio* r : air->radios) {
        if (r != this) r->inbox.emplace_back(f.begin(), f.end());
    }
    return true;
}

using Ap = w::AccessPoint<AirRadio, net::PacketPool<16>, 2, 8>;
using Sta = w::Link<AirRadio, net::PacketPool<16>, 8>;
static_assert(net::NetDriver<Ap>);

constexpr w::MacAddress ap_mac{0x02, 0x00, 0x00, 0x00, 0xA0, 0x01};
constexpr w::MacAddress sta1_mac{0x02, 0x00, 0x00, 0x00, 0x51, 0x01};
constexpr w::MacAddress sta2_mac{0x02, 0x00, 0x00, 0x00, 0x52, 0x01};
constexpr w::MacAddress sta3_mac{0x02, 0x00, 0x00, 0x00, 0x53, 0x01};

net::PacketRef ethernet(net::PacketPool<16>& pool, const w::MacAddress& to, const w::MacAddress& from,
                        std::uint16_t type, const Bytes& payload) {
    net::PacketRef p = pool.allocate(0);
    Bytes e(to.begin(), to.end());
    e.insert(e.end(), from.begin(), from.end());
    e.push_back(static_cast<std::uint8_t>(type >> 8));
    e.push_back(static_cast<std::uint8_t>(type));
    e.insert(e.end(), payload.begin(), payload.end());
    p->append(std::as_bytes(std::span<const std::uint8_t>(e)));
    return p;
}
Bytes bytes(const net::PacketRef& p) {
    const auto* d = reinterpret_cast<const std::uint8_t*>(p->data());
    return {d, d + p->size()};
}
Bytes payload_of(const net::PacketRef& p) {
    const Bytes b = bytes(p);
    return {b.begin() + 14, b.end()};
}

struct WifiAccessPoint : ::testing::Test {
    void SetUp() override {
        now_ms = 1000;
        random_seed = 1;
        air.attach(ap_radio);
        air.attach(r1);
        air.attach(r2);
        air.attach(r3);
    }
    /// Runs everything for `ms` milliseconds in steps of 10 ms.
    void run(std::uint32_t ms = 100) {
        for (std::uint32_t t = 0; t < ms; t += 10) {
            ap.service();
            s1.service();
            s2.service();
            s3.service();
            now_ms += 10;
        }
    }
    /// The BSS as a station sees it in a beacon.
    w::Bss beacon() {
        run(120);
        for (auto it = air.log.rbegin(); it != air.log.rend(); ++it) {
            if (const auto b = w::parse_bss(*it); b && (*it)[0] == w::subtype::beacon) return *b;
        }
        ADD_FAILURE() << "no beacon";
        return {};
    }
    bool join(Sta& s, const std::string_view passphrase) {
        const w::Bss bss = beacon();
        w::Pmk pmk{};
        if (!bss.ssid_length || !w::pmk_from_passphrase(passphrase, bss.ssid_view(), pmk)) return false;
        if (!s.join(bss, pmk)) return false;
        run(200);
        return s.link_up();
    }

    Air air;
    AirRadio ap_radio, r1, r2, r3;
    net::PacketPool<16> ap_pool, pool1, pool2, pool3;
    Ap ap{ap_radio, ap_pool, ap_mac, clock_ms, fill_random};
    Sta s1{r1, pool1, sta1_mac, clock_ms, fill_random};
    Sta s2{r2, pool2, sta2_mac, clock_ms, fill_random};
    Sta s3{r3, pool3, sta3_mac, clock_ms, fill_random};
};

TEST_F(WifiAccessPoint, StationJoinsAndExchangesFramesUnderCcmp) {
    ASSERT_TRUE(ap.start("rto5s-setup", "rto5s-test-passphrase", 6));
    const w::Bss bss = beacon();
    EXPECT_EQ(bss.ssid_view(), "rto5s-setup");
    EXPECT_EQ(bss.channel, 6);
    EXPECT_EQ(bss.security, w::Security::wpa2_psk);
    EXPECT_EQ(bss.bssid, ap_mac);
    EXPECT_GE(ap.stats().beacons, 1u);

    ASSERT_TRUE(join(s1, "rto5s-test-passphrase"));
    EXPECT_EQ(ap.station_count(), 1u);
    EXPECT_EQ(ap.stations()[0].state, Ap::Peer::up);
    EXPECT_EQ(ap.stations()[0].aid, 1);
    EXPECT_EQ(s1.station().aid(), 1);
    EXPECT_EQ(s1.pairwise_key().valid(), true);

    // station -> access point: an IPv4 frame, protected on the air
    air.log.clear();
    ASSERT_TRUE(s1.transmit(ethernet(pool1, ap_mac, sta1_mac, 0x0800, {0x45, 1, 2, 3})));
    ASSERT_EQ(air.log.size(), 1u);
    EXPECT_EQ(air.log[0][1], 0x41);  // ToDS, Protected
    run(10);
    net::PacketRef in = ap.receive();
    ASSERT_TRUE(in);
    Bytes expected(ap_mac.begin(), ap_mac.end());
    expected.insert(expected.end(), sta1_mac.begin(), sta1_mac.end());
    expected.insert(expected.end(), {0x08, 0x00, 0x45, 1, 2, 3});
    EXPECT_EQ(bytes(in), expected);

    // access point -> station: unicast with the pairwise key, broadcast with the group key
    air.log.clear();
    ASSERT_TRUE(ap.transmit(ethernet(ap_pool, sta1_mac, ap_mac, 0x0800, {0x45, 9})));
    ASSERT_TRUE(ap.transmit(ethernet(ap_pool, w::broadcast, ap_mac, 0x0806, {0x00, 0x01})));
    ASSERT_EQ(air.log.size(), 2u);
    EXPECT_EQ(air.log[0][1], 0x42);  // FromDS, Protected
    EXPECT_EQ(air.log[1][1], 0x42);
    in = s1.receive();
    ASSERT_TRUE(in);
    EXPECT_EQ(payload_of(in), (Bytes{0x45, 9}));
    in = s1.receive();
    ASSERT_TRUE(in);
    EXPECT_EQ(payload_of(in), (Bytes{0x00, 0x01}));
    EXPECT_EQ(s1.stats().rx_undecryptable, 0u);

    // a frame to a station that is not there is dropped
    ASSERT_TRUE(ap.transmit(ethernet(ap_pool, sta3_mac, ap_mac, 0x0800, {1})));
    EXPECT_EQ(ap.stats().tx_dropped, 1u);

    // the station leaves: the access point forgets it
    s1.leave();
    run(10);
    EXPECT_EQ(ap.station_count(), 0u);
}

TEST_F(WifiAccessPoint, RelaysBetweenStationsAndRenewsTheGroupKey) {
    ASSERT_TRUE(ap.start("rto5s-setup", "rto5s-test-passphrase", 1));
    ASSERT_TRUE(join(s1, "rto5s-test-passphrase"));
    ASSERT_TRUE(join(s2, "rto5s-test-passphrase"));
    EXPECT_EQ(ap.stations()[1].aid, 2);

    // unicast from station 1 to station 2 goes through the access point, not up the stack
    ASSERT_TRUE(s1.transmit(ethernet(pool1, sta2_mac, sta1_mac, 0x0800, {7, 7})));
    run(10);
    net::PacketRef in = s2.receive();
    ASSERT_TRUE(in);
    EXPECT_EQ(payload_of(in), (Bytes{7, 7}));
    EXPECT_FALSE(ap.receive());
    // a broadcast reaches the stack and the other station
    ASSERT_TRUE(s1.transmit(ethernet(pool1, w::broadcast, sta1_mac, 0x0806, {8})));
    run(10);
    in = ap.receive();
    ASSERT_TRUE(in);
    EXPECT_EQ(payload_of(in), (Bytes{8}));
    in = s2.receive();
    ASSERT_TRUE(in);
    EXPECT_EQ(payload_of(in), (Bytes{8}));
    EXPECT_EQ(ap.stats().relayed, 2u);

    // a new group key reaches both stations; broadcasts go on with it
    const unsigned before = s1.stats().group_rekeys;
    ap.rekey();
    run(50);
    EXPECT_EQ(s1.stats().group_rekeys, before + 1);
    EXPECT_EQ(s2.group_key().key_id(), 2);
    ASSERT_TRUE(ap.transmit(ethernet(ap_pool, w::broadcast, ap_mac, 0x0806, {9})));
    in = s2.receive();
    ASSERT_TRUE(in);
    EXPECT_EQ(payload_of(in), (Bytes{9}));
    while (s1.receive()) {
    }
    EXPECT_EQ(s1.stats().rx_undecryptable, 0u);
    EXPECT_EQ(s2.stats().rx_undecryptable, 0u);
}

TEST_F(WifiAccessPoint, WrongPassphraseEndsWithDeauthentication) {
    ASSERT_TRUE(ap.start("rto5s-setup", "rto5s-test-passphrase", 1));
    EXPECT_FALSE(join(s1, "not-the-passphrase"));
    // every message 1 is answered with a message 2 whose MIC fails; after the last attempt the
    // access point deauthenticates the station
    run(w::Authenticator::attempts * Ap::eapol_retry_ms + 500);
    EXPECT_EQ(ap.station_count(), 0u);
    EXPECT_EQ(ap.stats().handshake_failures, 1u);
    EXPECT_EQ(s1.state(), Sta::State::failed);
    EXPECT_FALSE(ap.receive());
}

TEST_F(WifiAccessPoint, FullTableRefusesTheThirdStation) {
    ASSERT_TRUE(ap.start("rto5s-setup", "rto5s-test-passphrase", 1));
    ASSERT_TRUE(join(s1, "rto5s-test-passphrase"));
    ASSERT_TRUE(join(s2, "rto5s-test-passphrase"));
    EXPECT_FALSE(join(s3, "rto5s-test-passphrase"));
    EXPECT_EQ(s3.state(), Sta::State::failed);
    EXPECT_EQ(s3.station().status(), 17);
    EXPECT_EQ(ap.station_count(), 2u);
    // when one leaves, the third gets in
    s1.leave();
    run(10);
    EXPECT_TRUE(join(s3, "rto5s-test-passphrase"));
}

TEST_F(WifiAccessPoint, OpenBssAndStop) {
    ASSERT_TRUE(ap.start("rto5s-open", "", 11));
    const w::Bss bss = beacon();
    EXPECT_EQ(bss.security, w::Security::open);
    ASSERT_TRUE(s1.join(bss, w::Pmk{}));
    run(50);
    ASSERT_TRUE(s1.link_up());
    ASSERT_TRUE(s1.transmit(ethernet(pool1, ap_mac, sta1_mac, 0x0800, {5})));
    run(10);
    net::PacketRef in = ap.receive();
    ASSERT_TRUE(in);
    EXPECT_EQ(payload_of(in), (Bytes{5}));
    EXPECT_EQ(air.log.back()[1], 0x01);  // ToDS, not protected
    ap.stop();
    run(10);
    EXPECT_FALSE(ap.link_up());
    EXPECT_EQ(s1.state(), Sta::State::failed);  // deauthenticated
    EXPECT_FALSE(ap.start("", "", 1));
    EXPECT_FALSE(ap.start("x", "short", 1));
}

}  // namespace
