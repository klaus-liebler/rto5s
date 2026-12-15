// SPDX-License-Identifier: MIT
//
// The Wi-Fi station as a NetDriver (include/rtos/wifi/link.hpp) against a scripted access point:
// authentication, association and the handshake of wifi_handshake_vectors.hpp inside data
// frames, then Ethernet frames both ways under CCMP, the group key renewal, replay and
// unprotected frames, and the AP ending the association.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <deque>
#include <span>
#include <vector>

#include "rtos/net/driver.hpp"
#include "rtos/net/packet.hpp"
#include "rtos/wifi/ccmp.hpp"
#include "rtos/wifi/link.hpp"
#include "wifi_handshake_vectors.hpp"

namespace {

namespace w = rtos::wifi;
namespace net = rtos::net;
using namespace wifi_vectors;
using Bytes = std::vector<std::uint8_t>;

struct FakeRadio {
    std::vector<Bytes> sent;
    std::deque<Bytes> inbox;
    bool transmit(std::span<const std::uint8_t> f) {
        sent.emplace_back(f.begin(), f.end());
        return true;
    }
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

std::uint32_t now_ms = 1000;
std::uint32_t clock_ms() noexcept { return now_ms; }
void fill_snonce(std::span<std::uint8_t> out) noexcept {
    const auto n = snonce();
    std::copy_n(n.begin(), out.size(), out.begin());
}

// TK and GTKs of the vectors (wifi_wpa_test.cpp checks them against the supplicant)
const std::array<std::uint8_t, 16> tk{0xF5, 0x19, 0x0F, 0x9A, 0x16, 0x56, 0xAD, 0xA9,
                                      0xC6, 0xCF, 0xFA, 0x5B, 0x24, 0x87, 0xD7, 0x54};
std::array<std::uint8_t, 16> gtk(std::uint8_t first) {
    std::array<std::uint8_t, 16> k{};
    for (std::size_t i = 0; i < k.size(); ++i) k[i] = static_cast<std::uint8_t>(first + i);
    return k;
}

void put(Bytes& f, const w::MacAddress& a) { f.insert(f.end(), a.begin(), a.end()); }

/// A management frame from the AP to the station.
Bytes management(std::uint8_t subtype, std::initializer_list<std::uint8_t> body) {
    Bytes f{subtype, 0, 0, 0};
    put(f, spa);
    put(f, aa);
    put(f, aa);
    f.insert(f.end(), {0x10, 0x00});
    f.insert(f.end(), body);
    return f;
}

/// An unprotected data frame from the AP (FromDS) with LLC/SNAP.
Bytes from_ap(const w::MacAddress& destination, const w::MacAddress& source, std::uint16_t ethertype,
              const Bytes& payload) {
    Bytes f{0x08, 0x02, 0, 0};
    put(f, destination);
    put(f, aa);
    put(f, source);
    f.insert(f.end(), {0x20, 0x00});
    f.insert(f.end(), w::llc_snap.begin(), w::llc_snap.end());
    f.push_back(static_cast<std::uint8_t>(ethertype >> 8));
    f.push_back(static_cast<std::uint8_t>(ethertype));
    f.insert(f.end(), payload.begin(), payload.end());
    return f;
}

Bytes sealed(std::span<const std::uint8_t, 16> key, std::uint64_t pn, std::uint8_t key_id, const Bytes& plain) {
    Bytes out(plain.size() + w::ccmp_overhead);
    const std::size_t n = w::ccmp_encrypt(key, pn, key_id, plain, out);
    out.resize(n);
    return out;
}

Bytes opened(const Bytes& f) {
    Bytes out(f.size());
    std::uint64_t pn = 0;
    std::uint8_t id = 0;
    const std::size_t n = w::ccmp_decrypt(tk, f, out, pn, id);
    out.resize(n);
    return out;
}

/// The body of a data frame behind header and LLC/SNAP.
Bytes body(const Bytes& f) { return Bytes(f.begin() + 24 + 8, f.end()); }

using Link = w::Link<FakeRadio, net::PacketPool<8>, 4>;
static_assert(net::NetDriver<Link>);

struct WifiLink : ::testing::Test {
    void SetUp() override {
        now_ms = 1000;
        ASSERT_TRUE(w::pmk_from_passphrase("rto5s-test-passphrase", "rto5s-lab", pmk));
        bss.bssid = aa;
        const std::string_view name = "rto5s-lab";
        std::copy(name.begin(), name.end(), bss.ssid.begin());
        bss.ssid_length = static_cast<std::uint8_t>(name.size());
        bss.security = w::Security::wpa2_psk;
        std::copy(ap_rsn.begin(), ap_rsn.end(), bss.rsn_element.begin());
        bss.rsn_length = static_cast<std::uint8_t>(ap_rsn.size());
    }

    /// Join and run the 4-way handshake; the link is up afterwards.
    void connect() {
        ASSERT_TRUE(link.join(bss, pmk));
        ASSERT_EQ(radio.sent.size(), 1u);  // authentication request
        radio.inbox.push_back(management(0xB0, {0, 0, 2, 0, 0, 0}));
        (void)link.receive();
        ASSERT_EQ(radio.sent.size(), 2u);  // association request
        EXPECT_EQ(radio.sent[1][0], w::subtype::association_request);
        radio.inbox.push_back(management(0x10, {0x31, 0x04, 0, 0, 0x01, 0xC0}));
        (void)link.receive();
        EXPECT_EQ(link.state(), Link::State::handshake);
        EXPECT_FALSE(link.link_up());

        radio.inbox.push_back(from_ap(spa, aa, w::ethertype_eapol, m1));
        EXPECT_FALSE(link.receive());
        ASSERT_EQ(radio.sent.size(), 3u);
        EXPECT_EQ(body(radio.sent[2]), m2);  // message 2, unprotected
        radio.inbox.push_back(from_ap(spa, aa, w::ethertype_eapol, m3));
        EXPECT_FALSE(link.receive());
        ASSERT_EQ(radio.sent.size(), 4u);
        EXPECT_EQ(radio.sent[3][1] & 0x40, 0);  // message 4 goes out before the keys are in
        EXPECT_EQ(body(radio.sent[3]), m4);
        EXPECT_FALSE(link.link_up());  // the AP's key goes in first (key_settle_ms)
        now_ms += Link::key_settle_ms;
        link.service();
        EXPECT_TRUE(link.link_up());
    }

    FakeRadio radio;
    net::PacketPool<8> pool;
    Link link{radio, pool, spa, clock_ms, fill_snonce};
    w::Bss bss{};
    w::Pmk pmk{};
};

TEST_F(WifiLink, EthernetFramesUnderCcmp) {
    connect();
    ASSERT_TRUE(link.link_up());
    EXPECT_EQ(link.group_key().key_id(), 1);

    // transmit: an Ethernet frame to a host behind the AP, protected with the pairwise key
    net::PacketRef out = pool.allocate(0);
    const Bytes ethernet{0x0A, 0, 0, 0, 0, 0x07, 0x02, 0, 0, 0, 0x53, 0x01, 0x08, 0x00, 0x45, 0x00, 0x11, 0x22};
    out->append(std::as_bytes(std::span<const std::uint8_t>(ethernet)));
    EXPECT_TRUE(link.transmit(std::move(out)));
    ASSERT_EQ(radio.sent.size(), 5u);
    const Bytes& f = radio.sent[4];
    EXPECT_EQ(f[1], 0x41);  // ToDS, Protected
    std::uint64_t pn = 0;
    std::uint8_t id = 9;
    ASSERT_TRUE(w::ccmp_header(f, pn, id));
    EXPECT_EQ(pn, 1u);
    EXPECT_EQ(id, 0);
    const Bytes clear = opened(f);
    ASSERT_FALSE(clear.empty());
    EXPECT_EQ(Bytes(clear.begin() + 16, clear.begin() + 22), Bytes(ethernet.begin(), ethernet.begin() + 6));  // A3
    EXPECT_EQ(body(clear), (Bytes{0x45, 0x00, 0x11, 0x22}));
    EXPECT_EQ(Bytes(clear.begin() + 30, clear.begin() + 32), (Bytes{0x08, 0x00}));

    // receive: unicast with the pairwise key, then broadcast with the group key (RSC 5)
    const w::MacAddress host{0x0A, 0, 0, 0, 0, 0x07};
    radio.inbox.push_back(sealed(tk, 1, 0, from_ap(spa, host, 0x0800, {1, 2, 3})));
    radio.inbox.push_back(sealed(gtk(0x40), 5, 1, from_ap(w::broadcast, host, 0x0806, {4, 5})));
    net::PacketRef in = link.receive();
    ASSERT_TRUE(in);
    const auto* e = reinterpret_cast<const std::uint8_t*>(in->data());
    EXPECT_EQ(Bytes(e, e + in->size()),
              (Bytes{0x02, 0, 0, 0, 0x53, 0x01, 0x0A, 0, 0, 0, 0, 0x07, 0x08, 0x00, 1, 2, 3}));
    in = link.receive();
    ASSERT_TRUE(in);
    e = reinterpret_cast<const std::uint8_t*>(in->data());
    EXPECT_EQ(Bytes(e, e + in->size()), (Bytes{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0A, 0, 0, 0, 0, 0x07, 0x08, 0x06, 4, 5}));
    EXPECT_FALSE(link.receive());

    // the same group frame again, a group frame below the RSC, an unprotected frame: all dropped
    radio.inbox.push_back(sealed(gtk(0x40), 5, 1, from_ap(w::broadcast, host, 0x0806, {4, 5})));
    radio.inbox.push_back(sealed(gtk(0x40), 4, 1, from_ap(w::broadcast, host, 0x0806, {6})));
    radio.inbox.push_back(from_ap(spa, host, 0x0800, {7}));
    radio.inbox.push_back(from_ap(spa, aa, w::ethertype_eapol, m1));  // EAPOL: to the supplicant, which drops it
    EXPECT_FALSE(link.receive());
    EXPECT_EQ(link.stats().rx_undecryptable, 2u);
    EXPECT_EQ(link.stats().rx_unprotected, 1u);
    EXPECT_EQ(link.stats().rx_frames, 2u);
    EXPECT_EQ(radio.sent.size(), 5u);
}

TEST_F(WifiLink, GroupKeyRenewalAndLeave) {
    connect();
    // the group key handshake comes protected, the reply goes out protected
    radio.inbox.push_back(sealed(tk, 1, 0, from_ap(spa, aa, w::ethertype_eapol, g1)));
    EXPECT_FALSE(link.receive());
    ASSERT_EQ(radio.sent.size(), 5u);
    EXPECT_EQ(radio.sent[4][1], 0x41);
    EXPECT_EQ(body(opened(radio.sent[4])), g2);
    EXPECT_EQ(link.group_key().key_id(), 2);
    EXPECT_EQ(link.stats().group_rekeys, 1u);
    const w::MacAddress host{0x0A, 0, 0, 0, 0, 0x07};
    radio.inbox.push_back(sealed(gtk(0x60), 9, 2, from_ap(w::broadcast, host, 0x0806, {1})));
    EXPECT_TRUE(link.receive());

    // the AP ends the association (deauthentication, reason 2): the link goes down
    radio.inbox.push_back(management(0xC0, {2, 0}));
    EXPECT_FALSE(link.receive());
    EXPECT_FALSE(link.link_up());
    EXPECT_EQ(link.state(), Link::State::failed);
    net::PacketRef out = pool.allocate(0);
    out->append(std::as_bytes(std::span<const std::uint8_t>(Bytes(20, 0))));
    EXPECT_TRUE(link.transmit(std::move(out)));  // dropped, as a cable would
    EXPECT_EQ(link.stats().tx_dropped, 1u);
}

TEST_F(WifiLink, RepeatedMessage3) {
    // Regression (board, 2026-12-14): message 4 got lost (the own TX path does not retry), so
    // the AP, still without the pairwise key, repeated message 3 unprotected. The link dropped it
    // as an unprotected frame after the keys were in, the AP never installed its key and every
    // protected frame of the station was lost. Now it reaches the supplicant, message 4 goes out
    // unprotected again, and the group key is not installed again (its counter stays).
    connect();
    const w::MacAddress host{0x0A, 0, 0, 0, 0, 0x07};
    radio.inbox.push_back(sealed(gtk(0x40), 5, 1, from_ap(w::broadcast, host, 0x0806, {1})));
    EXPECT_TRUE(link.receive());
    radio.inbox.push_back(from_ap(spa, aa, w::ethertype_eapol, repeated(m3, 3, link.supplicant().pairwise().kck)));
    EXPECT_FALSE(link.receive());
    ASSERT_EQ(radio.sent.size(), 5u);
    EXPECT_EQ(radio.sent[4][1], 0x01);  // ToDS, not protected
    const Bytes again = body(radio.sent[4]);
    ASSERT_EQ(again.size(), m4.size());
    EXPECT_EQ(again[w::eapol::replay + 7], 3);
    EXPECT_EQ(link.stats().rx_unprotected, 0u);
    // the group frame again: still a replay
    radio.inbox.push_back(sealed(gtk(0x40), 5, 1, from_ap(w::broadcast, host, 0x0806, {1})));
    EXPECT_FALSE(link.receive());
    EXPECT_EQ(link.stats().rx_undecryptable, 1u);
    EXPECT_TRUE(link.link_up());
}

TEST_F(WifiLink, FirstFrameWaitsForTheApsKey) {
    // Regression (board against an AVM AP, 2026-12-15): the link reported up as soon as message 4
    // was out, so the DHCP discover followed 2 ms behind it, protected with the new key, before
    // the AP had installed its key: dropped, and the client's retry came 3 s later (4 of 5
    // joins). Now the link stays down for key_settle_ms (the stack sends nothing), frames from
    // the AP are delivered meanwhile, and the handshake timeout no longer applies.
    ASSERT_TRUE(link.join(bss, pmk));
    radio.inbox.push_back(management(0xB0, {0, 0, 2, 0, 0, 0}));
    radio.inbox.push_back(management(0x10, {0x31, 0x04, 0, 0, 0x01, 0xC0}));
    (void)link.receive();
    radio.inbox.push_back(from_ap(spa, aa, w::ethertype_eapol, m1));
    (void)link.receive();
    now_ms += Link::handshake_timeout_ms - 50;  // message 3 late in the handshake time
    radio.inbox.push_back(from_ap(spa, aa, w::ethertype_eapol, m3));
    (void)link.receive();
    ASSERT_EQ(radio.sent.size(), 4u);  // message 4
    EXPECT_FALSE(link.link_up());
    EXPECT_EQ(link.next_deadline(), now_ms + Link::key_settle_ms);

    net::PacketRef out = pool.allocate(0);
    out->append(std::as_bytes(std::span<const std::uint8_t>(Bytes(20, 0))));
    EXPECT_TRUE(link.transmit(std::move(out)));  // the stack does not send while down; if it does, the frame is dropped
    EXPECT_EQ(radio.sent.size(), 4u);

    const w::MacAddress host{0x0A, 0, 0, 0, 0, 0x07};
    radio.inbox.push_back(sealed(tk, 1, 0, from_ap(spa, host, 0x0800, {1, 2, 3})));
    EXPECT_TRUE(link.receive());  // the AP's frames arrive meanwhile

    now_ms += Link::key_settle_ms - 1;
    link.service();
    EXPECT_FALSE(link.link_up());
    EXPECT_EQ(link.state(), Link::State::handshake);  // past the handshake timeout, but the keys are in
    now_ms += 1;
    link.service();
    EXPECT_TRUE(link.link_up());
    EXPECT_EQ(link.stats().handshake_failures, 0u);
}

TEST_F(WifiLink, HandshakeTimesOut) {
    ASSERT_TRUE(link.join(bss, pmk));
    radio.inbox.push_back(management(0xB0, {0, 0, 2, 0, 0, 0}));
    radio.inbox.push_back(management(0x10, {0x31, 0x04, 0, 0, 0x01, 0xC0}));
    (void)link.receive();
    EXPECT_EQ(link.state(), Link::State::handshake);
    EXPECT_NE(link.next_deadline(), 0u);
    now_ms += Link::handshake_timeout_ms;
    link.service();
    EXPECT_EQ(link.state(), Link::State::failed);
    EXPECT_EQ(radio.sent.back()[0], 0xC0);  // deauthentication
    EXPECT_EQ(link.stats().handshake_failures, 1u);
}

}  // namespace
