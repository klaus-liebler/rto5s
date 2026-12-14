// SPDX-License-Identifier: MIT
//
// The supplicant's side of the WPA2-Personal key handshakes (IEEE Std 802.11-2020 12.7.6: 4-way
// handshake, 12.7.7: group key handshake) for AKM 00-0F-AC:2 (PSK) and CCMP-128: EAPOL-Key frames
// of key descriptor version 2 (HMAC-SHA1-128 MIC, AES Key Wrap). Heap-free: every buffer is a
// member or the caller's.
//
//   message 1  (ANonce)            -> PTK = PRF-384(PMK, "Pairwise key expansion", AA/SPA, nonces);
//                                     message 2: SNonce, the station's RSN element, MIC
//   message 3  (MIC, install, key data: the AP's RSN element, GTK)
//                                  -> MIC, replay counter, ANonce and RSN element checked, GTK
//                                     unwrapped; message 4; keys ready
//   group 1    (MIC, key data: GTK) -> new GTK; group message 2
//
// EAPOL (IEEE Std 802.1X-2020 11.3) header: version, type 3 (EAPOL-Key), body length; then the key
// descriptor (12.7.2): type 2 (RSN), key information, key length, replay counter (8), nonce
// (32), IV (16), RSC (8), reserved (8), MIC (16), key data length, key data.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/wifi/frame.hpp"
#include "rtos/wifi/wpa_crypto.hpp"

namespace rtos::wifi {

namespace eapol {
inline constexpr std::size_t header = 4;
inline constexpr std::size_t key_info = 5;
inline constexpr std::size_t key_length = 7;
inline constexpr std::size_t replay = 9;
inline constexpr std::size_t nonce = 17;
inline constexpr std::size_t rsc = 65;
inline constexpr std::size_t mic = 81;
inline constexpr std::size_t data_length = 97;
inline constexpr std::size_t data = 99;  // the fixed part of an EAPOL-Key frame

namespace info {  // key information bits
inline constexpr std::uint16_t version_mask = 0x0007;
inline constexpr std::uint16_t version_aes = 2;  // HMAC-SHA1-128, AES Key Wrap
inline constexpr std::uint16_t pairwise = 1u << 3;
inline constexpr std::uint16_t install = 1u << 6;
inline constexpr std::uint16_t ack = 1u << 7;
inline constexpr std::uint16_t mic = 1u << 8;
inline constexpr std::uint16_t secure = 1u << 9;
inline constexpr std::uint16_t error = 1u << 10;
inline constexpr std::uint16_t request = 1u << 11;
inline constexpr std::uint16_t encrypted = 1u << 12;
}  // namespace info
}  // namespace eapol

/// The pairwise transient key (12.7.1.3): KCK, KEK, TK for CCMP-128.
struct PairwiseKeys {
    std::array<std::uint8_t, 16> kck{};
    std::array<std::uint8_t, 16> kek{};
    std::array<std::uint8_t, 16> tk{};
};

struct GroupKey {
    std::array<std::uint8_t, 32> key{};
    std::uint8_t length = 0;  // 16 for CCMP-128
    std::uint8_t index = 0;   // key ID 1..3
    std::array<std::uint8_t, 6> rsc{};  // the AP's next packet number for it (PN0 first)
};

class Supplicant {
public:
    enum class State : std::uint8_t { idle, waiting_message1, waiting_message3, complete, failed };
    /// Why the last frame was dropped or the handshake failed (diagnostics).
    enum class Drop : std::uint8_t {
        none, malformed, unexpected, replayed, bad_mic, bad_nonce, bad_key_data, rsn_mismatch, crypto
    };

    /// Starts a handshake with the AP `aa` as station `spa`. `own_rsn` is the RSN element of the
    /// association request, `ap_rsn` the one of the AP's beacon or probe response (with id and
    /// length); both are kept by reference and must outlive the handshake.
    void start(const Pmk& pmk, const MacAddress& aa, const MacAddress& spa, std::span<const std::uint8_t> own_rsn,
               std::span<const std::uint8_t> ap_rsn) noexcept {
        pmk_ = pmk;
        aa_ = aa;
        spa_ = spa;
        own_rsn_ = own_rsn;
        ap_rsn_ = ap_rsn;
        have_replay_ = false;
        state_ = State::waiting_message1;
        drop_ = Drop::none;
        group_updates_ = 0;
    }

    /// Takes an EAPOL frame from the AP. `fresh_nonce` is 32 random bytes (a new SNonce if the
    /// frame is message 1). Writes the reply into `out` and returns its length, 0 for none.
    std::size_t on_eapol(std::span<const std::uint8_t> f, std::span<const std::uint8_t, 32> fresh_nonce,
                         std::span<std::uint8_t> out) noexcept {
        drop_ = Drop::none;
        if (state_ == State::idle || state_ == State::failed) {
            return 0;
        }
        if (f.size() < eapol::data || f[1] != 3 || f[4] != 2) {
            return dropped(Drop::malformed);
        }
        const std::size_t body = static_cast<std::size_t>(f[2]) << 8 | f[3];
        const std::size_t key_data = static_cast<std::size_t>(f[eapol::data_length]) << 8 | f[eapol::data_length + 1];
        if (eapol::header + body > f.size() || eapol::data + key_data > eapol::header + body) {
            return dropped(Drop::malformed);
        }
        f = f.first(eapol::header + body);
        const std::uint16_t ki = static_cast<std::uint16_t>(f[eapol::key_info] << 8 | f[eapol::key_info + 1]);
        if ((ki & eapol::info::version_mask) != eapol::info::version_aes || (ki & eapol::info::ack) == 0 ||
            (ki & (eapol::info::request | eapol::info::error)) != 0) {
            return dropped(Drop::unexpected);
        }
        std::array<std::uint8_t, 8> counter;
        std::copy_n(f.begin() + eapol::replay, 8, counter.begin());
        const auto key_data_span = f.subspan(eapol::data, key_data);
        if ((ki & eapol::info::pairwise) != 0 && (ki & eapol::info::mic) == 0) {
            return message1(f, ki, counter, fresh_nonce, out);
        }
        if ((ki & eapol::info::mic) == 0 || !newer(counter)) {
            return dropped((ki & eapol::info::mic) == 0 ? Drop::unexpected : Drop::replayed);
        }
        if (!mic_ok(f)) {
            return dropped(Drop::bad_mic);
        }
        if ((ki & eapol::info::pairwise) != 0) {
            return message3(f, ki, counter, key_data_span, out);
        }
        return group_message1(f, ki, counter, key_data_span, out);
    }

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] Drop last_drop() const noexcept { return drop_; }
    [[nodiscard]] const PairwiseKeys& pairwise() const noexcept { return ptk_; }
    [[nodiscard]] const GroupKey& group() const noexcept { return gtk_; }
    /// How many group keys the AP has sent since start() (message 3 counts as the first).
    [[nodiscard]] unsigned group_updates() const noexcept { return group_updates_; }

private:
    std::size_t dropped(Drop d) noexcept {
        drop_ = d;
        return 0;
    }

    bool newer(const std::array<std::uint8_t, 8>& counter) const noexcept {
        return !have_replay_ || std::lexicographical_compare(replay_.begin(), replay_.end(), counter.begin(), counter.end());
    }

    std::size_t message1(std::span<const std::uint8_t> f, std::uint16_t, const std::array<std::uint8_t, 8>& counter,
                         std::span<const std::uint8_t, 32> fresh_nonce, std::span<std::uint8_t> out) noexcept {
        if (state_ == State::complete) {
            return dropped(Drop::unexpected);  // a new 4-way handshake needs a new association
        }
        std::copy_n(f.begin() + eapol::nonce, 32, anonce_.begin());
        std::copy(fresh_nonce.begin(), fresh_nonce.end(), snonce_.begin());
        // PTK = PRF-384(PMK, "Pairwise key expansion", Min(AA,SPA) || Max(AA,SPA) ||
        //               Min(ANonce,SNonce) || Max(ANonce,SNonce))  (12.7.1.3)
        std::array<std::uint8_t, 6 + 6 + 32 + 32> data;
        const bool aa_first = std::ranges::lexicographical_compare(aa_, spa_);
        std::ranges::copy(aa_first ? aa_ : spa_, data.begin());
        std::ranges::copy(aa_first ? spa_ : aa_, data.begin() + 6);
        const bool anonce_first = std::ranges::lexicographical_compare(anonce_, snonce_);
        std::ranges::copy(anonce_first ? anonce_ : snonce_, data.begin() + 12);
        std::ranges::copy(anonce_first ? snonce_ : anonce_, data.begin() + 44);
        std::array<std::uint8_t, 48> ptk;
        if (!prf_sha1(pmk_, "Pairwise key expansion", data, ptk)) {
            return dropped(Drop::crypto);
        }
        std::copy_n(ptk.begin(), 16, ptk_.kck.begin());
        std::copy_n(ptk.begin() + 16, 16, ptk_.kek.begin());
        std::copy_n(ptk.begin() + 32, 16, ptk_.tk.begin());
        wipe(ptk);
        replay_ = counter;
        have_replay_ = true;
        state_ = State::waiting_message3;
        // message 2: pairwise, MIC; SNonce; key data = the station's RSN element (12.7.6.3)
        return reply(f[0], eapol::info::pairwise | eapol::info::mic, counter, snonce_, own_rsn_, out);
    }

    std::size_t message3(std::span<const std::uint8_t> f, std::uint16_t ki, const std::array<std::uint8_t, 8>& counter,
                         std::span<const std::uint8_t> key_data, std::span<std::uint8_t> out) noexcept {
        if (state_ != State::waiting_message3 && state_ != State::complete) {
            return dropped(Drop::unexpected);
        }
        constexpr std::uint16_t needed = eapol::info::install | eapol::info::secure | eapol::info::encrypted;
        if ((ki & needed) != needed) {
            return dropped(Drop::unexpected);
        }
        if (!std::equal(anonce_.begin(), anonce_.end(), f.begin() + eapol::nonce)) {
            return dropped(Drop::bad_nonce);
        }
        GroupKey gtk;
        bool rsn_seen = false;
        const Drop d = unwrap(key_data, gtk, &rsn_seen);
        if (d != Drop::none) {
            return dropped(d);
        }
        if (!rsn_seen) {
            // the AP's RSN element differs from its beacon's: a downgrade (12.7.6.4)
            state_ = State::failed;
            return dropped(Drop::rsn_mismatch);
        }
        std::copy_n(f.begin() + eapol::rsc, 6, gtk.rsc.begin());
        // A repeated message 3 (the AP did not get message 4) is answered again, but a group key
        // that is in already stays as it is, with its receive counter: installing it again would
        // reset the replay protection (12.7.6.4; the key reinstallation attacks of 2017)
        const bool same_group_key = state_ == State::complete && gtk.index == gtk_.index &&
                                    gtk.length == gtk_.length && gtk.key == gtk_.key;
        if (!same_group_key) {
            gtk_ = gtk;
            ++group_updates_;
        }
        replay_ = counter;
        state_ = State::complete;
        // message 4: pairwise, MIC, secure; no nonce, no key data (12.7.6.5)
        return reply(f[0], eapol::info::pairwise | eapol::info::mic | eapol::info::secure, counter, {}, {}, out);
    }

    std::size_t group_message1(std::span<const std::uint8_t> f, std::uint16_t ki,
                               const std::array<std::uint8_t, 8>& counter, std::span<const std::uint8_t> key_data,
                               std::span<std::uint8_t> out) noexcept {
        constexpr std::uint16_t needed = eapol::info::secure | eapol::info::encrypted;
        if (state_ != State::complete || (ki & needed) != needed) {
            return dropped(Drop::unexpected);
        }
        GroupKey gtk;
        const Drop d = unwrap(key_data, gtk, nullptr);
        if (d != Drop::none) {
            return dropped(d);
        }
        std::copy_n(f.begin() + eapol::rsc, 6, gtk.rsc.begin());
        gtk_ = gtk;
        ++group_updates_;
        replay_ = counter;
        // group message 2: MIC, secure (12.7.7.3)
        return reply(f[0], eapol::info::mic | eapol::info::secure, counter, {}, {}, out);
    }

    /// Decrypts key data and takes the GTK KDE (00-0F-AC:1, 12.7.2 Table 12-6) and, if `rsn_seen`,
    /// checks for an RSN element equal to the AP's.
    Drop unwrap(std::span<const std::uint8_t> key_data, GroupKey& gtk, bool* rsn_seen) noexcept {
        std::array<std::uint8_t, 256> plain;
        if (key_data.size() < 24 || key_data.size() % 8 != 0 || key_data.size() - 8 > plain.size() ||
            !aes_key_unwrap(std::span<const std::uint8_t, 16>(ptk_.kek), key_data,
                            std::span(plain).first(key_data.size() - 8))) {
            return Drop::bad_key_data;
        }
        const std::span<const std::uint8_t> elements(plain.data(), key_data.size() - 8);
        bool have_gtk = false;
        for (const auto e : Elements(elements)) {
            if (e.id == element::rsn && rsn_seen != nullptr) {
                *rsn_seen = e.data.size() + 2 == ap_rsn_.size() &&
                            std::equal(e.data.begin(), e.data.end(), ap_rsn_.begin() + 2);
            } else if (e.id == element::vendor && e.data.size() >= 6 + 16 && e.data[0] == 0x00 && e.data[1] == 0x0F &&
                       e.data[2] == 0xAC && e.data[3] == 1) {
                const std::size_t length = e.data.size() - 6;
                if (length > gtk.key.size()) {
                    break;
                }
                gtk.index = e.data[4] & 0x03;
                gtk.length = static_cast<std::uint8_t>(length);
                std::copy(e.data.begin() + 6, e.data.end(), gtk.key.begin());
                have_gtk = true;
            } else if (e.id == element::vendor && e.data.empty()) {
                break;  // padding: 0xDD followed by zeros
            }
        }
        wipe(plain);
        return have_gtk ? Drop::none : Drop::bad_key_data;
    }

    bool mic_ok(std::span<const std::uint8_t> f) noexcept {
        std::array<std::uint8_t, 512> copy;
        if (f.size() > copy.size()) {
            return false;
        }
        std::ranges::copy(f, copy.begin());
        std::fill_n(copy.begin() + eapol::mic, 16, 0);
        std::array<std::uint8_t, 20> mac;
        const std::array<std::span<const std::uint8_t>, 1> parts{std::span<const std::uint8_t>(copy.data(), f.size())};
        if (!hmac_sha1(ptk_.kck, parts, mac)) {
            return false;
        }
        std::uint8_t diff = 0;  // constant time
        for (std::size_t i = 0; i < 16; ++i) diff |= static_cast<std::uint8_t>(mac[i] ^ f[eapol::mic + i]);
        return diff == 0;
    }

    /// An EAPOL-Key frame from the station with a MIC.
    std::size_t reply(std::uint8_t version, std::uint16_t ki, const std::array<std::uint8_t, 8>& counter,
                      std::span<const std::uint8_t> nonce, std::span<const std::uint8_t> key_data,
                      std::span<std::uint8_t> out) noexcept {
        const std::size_t n = eapol::data + key_data.size();
        if (out.size() < n) {
            return dropped(Drop::crypto);
        }
        std::fill_n(out.begin(), n, 0);
        out[0] = version;
        out[1] = 3;
        out[2] = static_cast<std::uint8_t>((n - eapol::header) >> 8);
        out[3] = static_cast<std::uint8_t>(n - eapol::header);
        out[4] = 2;
        ki |= eapol::info::version_aes;
        out[eapol::key_info] = static_cast<std::uint8_t>(ki >> 8);
        out[eapol::key_info + 1] = static_cast<std::uint8_t>(ki);
        std::ranges::copy(counter, out.begin() + eapol::replay);
        std::ranges::copy(nonce, out.begin() + eapol::nonce);
        out[eapol::data_length] = static_cast<std::uint8_t>(key_data.size() >> 8);
        out[eapol::data_length + 1] = static_cast<std::uint8_t>(key_data.size());
        std::ranges::copy(key_data, out.begin() + eapol::data);
        std::array<std::uint8_t, 20> mac;
        const std::array<std::span<const std::uint8_t>, 1> parts{std::span<const std::uint8_t>(out.data(), n)};
        if (!hmac_sha1(ptk_.kck, parts, mac)) {
            return dropped(Drop::crypto);
        }
        std::copy_n(mac.begin(), 16, out.begin() + eapol::mic);
        return n;
    }

    Pmk pmk_{};
    MacAddress aa_{};
    MacAddress spa_{};
    std::span<const std::uint8_t> own_rsn_;
    std::span<const std::uint8_t> ap_rsn_;
    std::array<std::uint8_t, 32> anonce_{};
    std::array<std::uint8_t, 32> snonce_{};
    std::array<std::uint8_t, 8> replay_{};
    bool have_replay_ = false;
    PairwiseKeys ptk_{};
    GroupKey gtk_{};
    unsigned group_updates_ = 0;
    State state_ = State::idle;
    Drop drop_ = Drop::none;
};

}  // namespace rtos::wifi
