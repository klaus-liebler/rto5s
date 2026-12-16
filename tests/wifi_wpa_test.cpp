// SPDX-License-Identifier: MIT
//
// WPA2-Personal (include/rtos/wifi/wpa_crypto.hpp, handshake.hpp): the primitives against
// published vectors (IEEE Std 802.11-2020 J.4.2 PSK, J.3.2 PRF, RFC 2202 HMAC-SHA1, RFC 3394
// key unwrap, J.6.4 CCMP) and the supplicant against a 4-way and a group key handshake whose frames,
// MICs and wrapped keys were computed independently (Python: hashlib, hmac, cryptography's
// aes_key_wrap).
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "rtos/wifi/ccmp.hpp"
#include "rtos/wifi/handshake.hpp"
#include "rtos/wifi/wpa_crypto.hpp"
#include "wifi_handshake_vectors.hpp"

namespace {

namespace w = rtos::wifi;
using namespace wifi_vectors;

template <std::size_t N>
std::vector<std::uint8_t> v(const std::array<std::uint8_t, N>& a) {
    return {a.begin(), a.end()};
}

TEST(WifiWpa, PskFromPassphrase) {
    w::Pmk pmk{};
    ASSERT_TRUE(w::pmk_from_passphrase("password", "IEEE", pmk));
    EXPECT_EQ(v(pmk), (std::vector<std::uint8_t>{0xF4, 0x2C, 0x6F, 0xC5, 0x2D, 0xF0, 0xEB, 0xEF, 0x9E, 0xBB, 0x4B, 0x90, 0xB3, 0x8A, 0x5F, 0x90, 0x2E, 0x83, 0xFE, 0x1B, 0x13, 0x5A, 0x70, 0xE2, 0x3A, 0xED, 0x76, 0x2E, 0x97, 0x10, 0xA1, 0x2E}));
    ASSERT_TRUE(w::pmk_from_passphrase("ThisIsAPassword", "ThisIsASSID", pmk));
    EXPECT_EQ(v(pmk), (std::vector<std::uint8_t>{0x0D, 0xC0, 0xD6, 0xEB, 0x90, 0x55, 0x5E, 0xD6, 0x41, 0x97, 0x56, 0xB9, 0xA1, 0x5E, 0xC3, 0xE3, 0x20, 0x9B, 0x63, 0xDF, 0x70, 0x7D, 0xD5, 0x08, 0xD1, 0x45, 0x81, 0xF8, 0x98, 0x27, 0x21, 0xAF}));
    EXPECT_FALSE(w::pmk_from_passphrase("short", "IEEE", pmk));
}

TEST(WifiWpa, PrfAndHmac) {
    const std::array<std::uint8_t, 20> key{0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
                                           0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b};
    const std::string_view hi = "Hi There";
    const std::span<const std::uint8_t> data(reinterpret_cast<const std::uint8_t*>(hi.data()), hi.size());
    std::array<std::uint8_t, 64> out{};
    ASSERT_TRUE(w::prf_sha1(key, "prefix", data, out));
    EXPECT_EQ(v(out), (std::vector<std::uint8_t>{0xBC, 0xD4, 0xC6, 0x50, 0xB3, 0x0B, 0x96, 0x84, 0x95, 0x18, 0x29, 0xE0, 0xD7, 0x5F, 0x9D, 0x54, 0xB8, 0x62, 0x17, 0x5E, 0xD9, 0xF0, 0x06, 0x06, 0xE1, 0x7D, 0x8D, 0xA3, 0x54, 0x02, 0xFF, 0xEE, 0x75, 0xDF, 0x78, 0xC3, 0xD3, 0x1E, 0x0F, 0x88, 0x9F, 0x01, 0x21, 0x20, 0xC0, 0x86, 0x2B, 0xEB, 0x67, 0x75, 0x3E, 0x74, 0x39, 0xAE, 0x24, 0x2E, 0xDB, 0x83, 0x73, 0x69, 0x83, 0x56, 0xCF, 0x5A}));
    // RFC 2202 test case 1
    std::array<std::uint8_t, 20> mac{};
    const std::array<std::span<const std::uint8_t>, 1> parts{data};
    ASSERT_TRUE(w::hmac_sha1(key, parts, mac));
    EXPECT_EQ(v(mac), (std::vector<std::uint8_t>{0xb6, 0x17, 0x31, 0x86, 0x55, 0x05, 0x72, 0x64, 0xe2, 0x8b,
                                                0xc0, 0xb6, 0xfb, 0x37, 0x8c, 0x8e, 0xf1, 0x46, 0xbe, 0x00}));
}

TEST(WifiWpa, AesKeyUnwrap) {
    // RFC 3394 4.1: 128-bit key data with a 128-bit KEK
    const std::array<std::uint8_t, 16> kek{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                           0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    std::array<std::uint8_t, 24> wrapped{0x1F, 0xA6, 0x8B, 0x0A, 0x81, 0x12, 0xB4, 0x47, 0xAE, 0xF3, 0x4B, 0xD8,
                                         0xFB, 0x5A, 0x7B, 0x82, 0x9D, 0x3E, 0x86, 0x23, 0x71, 0xD2, 0xCF, 0xE5};
    std::array<std::uint8_t, 16> key{};
    ASSERT_TRUE(w::aes_key_unwrap(kek, wrapped, key));
    EXPECT_EQ(v(key), (std::vector<std::uint8_t>{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                                0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF}));
    wrapped[5] ^= 1;
    EXPECT_FALSE(w::aes_key_unwrap(kek, wrapped, key));
}

// ---- the handshakes ------------------------------------------------------------------------------
struct WifiWpaHandshake : ::testing::Test {
    void SetUp() override {
        ASSERT_TRUE(w::pmk_from_passphrase("rto5s-test-passphrase", "rto5s-lab", pmk));
        EXPECT_EQ(v(pmk), (std::vector<std::uint8_t>{0xD9, 0x2D, 0x44, 0x62, 0x6A, 0x79, 0x0B, 0x96, 0xFD, 0x55, 0xAB, 0x86, 0xC4, 0x82, 0x42, 0x7D, 0x08, 0x26, 0xB6, 0x22, 0xA9, 0x1A, 0x4D, 0x52, 0xA2, 0x1B, 0xB7, 0x97, 0x98, 0xFD, 0x8C, 0xC8}));
        s.start(pmk, aa, spa, w::rsn_wpa2_psk_ccmp, ap_rsn);
    }
    std::vector<std::uint8_t> feed(const std::vector<std::uint8_t>& f) {
        const auto n = snonce();
        const std::size_t len = s.on_eapol(f, n, out);
        return {out.begin(), out.begin() + static_cast<std::ptrdiff_t>(len)};
    }
    w::Pmk pmk{};
    w::Supplicant s;
    std::array<std::uint8_t, 256> out{};
};

TEST_F(WifiWpaHandshake, FourWayAndGroupKey) {
    EXPECT_EQ(feed(m1), m2);
    EXPECT_EQ(s.state(), w::Supplicant::State::waiting_message3);
    EXPECT_EQ(v(s.pairwise().tk), (std::vector<std::uint8_t>{0xF5, 0x19, 0x0F, 0x9A, 0x16, 0x56, 0xAD, 0xA9, 0xC6, 0xCF, 0xFA, 0x5B, 0x24, 0x87, 0xD7, 0x54}));
    EXPECT_EQ(feed(m3), m4);
    EXPECT_EQ(s.state(), w::Supplicant::State::complete);
    EXPECT_EQ(s.group().index, 1);
    EXPECT_EQ(s.group().length, 16);
    EXPECT_EQ(s.group().key[0], 0x40);
    EXPECT_EQ(s.group().key[15], 0x4F);
    EXPECT_EQ(s.group().rsc[0], 5);
    // the AP renews the group key
    EXPECT_EQ(feed(g1), g2);
    EXPECT_EQ(s.group().index, 2);
    EXPECT_EQ(s.group().key[0], 0x60);
    EXPECT_EQ(s.group().rsc[0], 9);
    EXPECT_EQ(s.group_updates(), 2u);
    // the same group message again: replayed
    EXPECT_TRUE(feed(g1).empty());
    EXPECT_EQ(s.last_drop(), w::Supplicant::Drop::replayed);
}

TEST_F(WifiWpaHandshake, RejectsForgedOrReplayedFrames) {
    EXPECT_EQ(feed(m1), m2);
    auto forged = m3;
    forged[90] ^= 1;  // MIC
    EXPECT_TRUE(feed(forged).empty());
    EXPECT_EQ(s.last_drop(), w::Supplicant::Drop::bad_mic);
    forged = m3;
    forged[20] ^= 1;  // ANonce: the MIC fails first
    EXPECT_TRUE(feed(forged).empty());
    EXPECT_EQ(s.last_drop(), w::Supplicant::Drop::bad_mic);
    EXPECT_TRUE(feed(m1).size() == m2.size());  // a repeated message 1: a new message 2
    EXPECT_EQ(feed(m3), m4);
    EXPECT_EQ(s.state(), w::Supplicant::State::complete);
    EXPECT_TRUE(feed(m3).empty());  // the same message 3 again: replayed
    EXPECT_EQ(s.last_drop(), w::Supplicant::Drop::replayed);
    EXPECT_TRUE(feed(m1).empty());  // no new 4-way handshake within an association
    std::vector<std::uint8_t> cut(m1.begin(), m1.begin() + 60);
    EXPECT_TRUE(feed(cut).empty());
    EXPECT_EQ(s.last_drop(), w::Supplicant::Drop::malformed);
}

TEST_F(WifiWpaHandshake, RepeatedMessage3KeepsTheGroupKey) {
    // The AP repeats message 3 with a newer replay counter when message 4 got lost: message 4
    // again, but the group key stays in with its counter (no reinstallation, 12.7.6.4)
    EXPECT_EQ(feed(m1), m2);
    EXPECT_EQ(feed(m3), m4);
    const auto again = feed(repeated(m3, 3, s.pairwise().kck));
    ASSERT_EQ(again.size(), m4.size());
    EXPECT_EQ(again[w::eapol::replay + 7], 3);
    EXPECT_EQ(s.group_updates(), 1u);
    EXPECT_EQ(s.state(), w::Supplicant::State::complete);
}

TEST_F(WifiWpaHandshake, DowngradedRsnElementFails) {
    // message 3 carries a different RSN element than the beacon: the AP's beacon claimed RSN
    // capabilities 0x000C, the supplicant is told 0x0000
    const std::array<std::uint8_t, 22> beacon_rsn{48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
                                                  1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0};
    s.start(pmk, aa, spa, w::rsn_wpa2_psk_ccmp, beacon_rsn);
    EXPECT_EQ(feed(m1), m2);
    EXPECT_TRUE(feed(m3).empty());
    EXPECT_EQ(s.last_drop(), w::Supplicant::Drop::rsn_mismatch);
    EXPECT_EQ(s.state(), w::Supplicant::State::failed);
}

// ---- CCMP ----------------------------------------------------------------------------------------

TEST(WifiWpa, CcmpAnnexVector) {
    // IEEE Std 802.11-2020 J.6.4: a data frame (FromDS, Retry) with PN 0xB5039776E70C
    const std::array<std::uint8_t, 16> tk{0xc9, 0x7c, 0x1f, 0x67, 0xce, 0x37, 0x11, 0x85,
                                          0x51, 0x4a, 0x8a, 0x19, 0xf2, 0xbd, 0xd5, 0x2f};
    const std::vector<std::uint8_t> plain{0x08, 0x48, 0xc3, 0x2c, 0x0f, 0xd2, 0xe1, 0x28, 0xa5, 0x7c, 0x50, 0x30,
                                         0xf1, 0x84, 0x44, 0x08, 0xab, 0xae, 0xa5, 0xb8, 0xfc, 0xba, 0x80, 0x33,
                                         0xf8, 0xba, 0x1a, 0x55, 0xd0, 0x2f, 0x85, 0xae, 0x96, 0x7b, 0xb6, 0x2f,
                                         0xb6, 0xcd, 0xa8, 0xeb, 0x7e, 0x78, 0xa0, 0x50};
    const std::vector<std::uint8_t> encrypted{
        0x08, 0x48, 0xc3, 0x2c, 0x0f, 0xd2, 0xe1, 0x28, 0xa5, 0x7c, 0x50, 0x30, 0xf1, 0x84, 0x44, 0x08, 0xab, 0xae,
        0xa5, 0xb8, 0xfc, 0xba, 0x80, 0x33, 0x0c, 0xe7, 0x00, 0x20, 0x76, 0x97, 0x03, 0xb5, 0xf3, 0xd0, 0xa2, 0xfe,
        0x9a, 0x3d, 0xbf, 0x23, 0x42, 0xa6, 0x43, 0xe4, 0x32, 0x46, 0xe8, 0x0c, 0x3c, 0x04, 0xd0, 0x19, 0x78, 0x45,
        0xce, 0x0b, 0x16, 0xf9, 0x76, 0x23};
    std::array<std::uint8_t, 128> out{};
    const std::size_t n = w::ccmp_encrypt(tk, 0xB5039776E70C, 0, plain, out);
    EXPECT_EQ(std::vector<std::uint8_t>(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(n)), encrypted);
    std::uint64_t pn = 0;
    std::uint8_t id = 9;
    const std::size_t m = w::ccmp_decrypt(tk, encrypted, out, pn, id);
    EXPECT_EQ(pn, 0xB5039776E70Cu);
    EXPECT_EQ(id, 0);
    auto expected = plain;  // the Annex gives the header with the Protected bit; decryption clears it
    expected[1] = 0x08;
    EXPECT_EQ(std::vector<std::uint8_t>(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(m)), expected);
}

// A QoS data frame (TID 5, key ID 1, Retry set: masked in the AAD) computed independently (Python,
// cryptography's AESCCM)
const std::vector<std::uint8_t> qos_plain{0x88, 0x0A, 0x2C, 0x00, 0x02, 0x00, 0x00, 0x00, 0x53, 0x01, 0x02, 0x00, 0x00, 0x00, 0xA9, 0x01, 0x02, 0x00, 0x00, 0x00, 0x11, 0x22, 0x30, 0x12, 0x05, 0x00, 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27};
const std::vector<std::uint8_t> qos_encrypted{0x88, 0x4A, 0x2C, 0x00, 0x02, 0x00, 0x00, 0x00, 0x53, 0x01, 0x02, 0x00, 0x00, 0x00, 0xA9, 0x01, 0x02, 0x00, 0x00, 0x00, 0x11, 0x22, 0x30, 0x12, 0x05, 0x00, 0x05, 0x01, 0x00, 0x60, 0x00, 0x00, 0x00, 0x00, 0xDC, 0xF4, 0x2B, 0x5A, 0x93, 0x9C, 0x2B, 0xB6, 0xAA, 0xAD, 0x83, 0xF1, 0x36, 0xBF, 0x0B, 0x1D, 0xD1, 0xA6, 0xDA, 0xA2, 0x5D, 0x37, 0xF1, 0x0F, 0xA3, 0x77, 0x4E, 0x36, 0xC6, 0x8D, 0x6F, 0xAB, 0x36, 0x17, 0xD2, 0x60, 0xA4, 0x83, 0x78, 0x8F, 0xCC, 0x25, 0x1E, 0x69, 0x6E, 0x23, 0x2E, 0xA8, 0xC6, 0x18, 0xF9, 0x77, 0xB0, 0xC2, 0x2A, 0x31};
const std::array<std::uint8_t, 16> qos_tk{0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                                          0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F};

TEST(WifiWpa, CcmpQosFrameAndReplay) {
    std::array<std::uint8_t, 128> out{};
    EXPECT_EQ(w::data_header_bytes(qos_plain), 26u);
    const std::size_t n = w::ccmp_encrypt(qos_tk, 0x105, 1, qos_plain, out);
    EXPECT_EQ(std::vector<std::uint8_t>(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(n)), qos_encrypted);

    w::CcmpKey key(qos_tk, 1, 0x105);  // the AP's next PN is at least 0x105
    std::size_t m = key.decrypt(qos_encrypted, out);
    ASSERT_EQ(m, qos_plain.size());
    auto clear = qos_plain;
    EXPECT_EQ(std::vector<std::uint8_t>(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(m)), clear);
    EXPECT_EQ(key.decrypt(qos_encrypted, out), 0u);  // the same PN again
    EXPECT_EQ(key.replays(), 1u);
    auto forged = qos_encrypted;
    forged[40] ^= 1;
    w::CcmpKey fresh(qos_tk, 1, 0);
    EXPECT_EQ(fresh.decrypt(forged, out), 0u);  // MIC
    forged = qos_encrypted;
    forged[29] = 0x20;  // key ID 0
    EXPECT_EQ(fresh.decrypt(forged, out), 0u);
    EXPECT_EQ(fresh.decrypt(qos_encrypted, out), qos_plain.size());

    // a key that starts above the frame's PN (the RSC of the handshake) rejects it
    w::CcmpKey later(qos_tk, 1, 0x106);
    EXPECT_EQ(later.decrypt(qos_encrypted, out), 0u);

    // transmit: the PN counts up from 1
    w::CcmpKey tx(qos_tk, 0, 0);
    ASSERT_NE(tx.encrypt(qos_plain, out), 0u);
    std::uint64_t pn = 0;
    std::uint8_t id = 0;
    ASSERT_TRUE(w::ccmp_header(out, pn, id));
    EXPECT_EQ(pn, 1u);
    ASSERT_NE(tx.encrypt(qos_plain, out), 0u);
    ASSERT_TRUE(w::ccmp_header(out, pn, id));
    EXPECT_EQ(pn, 2u);
}

}  // namespace
