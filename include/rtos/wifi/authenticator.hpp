// SPDX-License-Identifier: MIT
//
// The authenticator's side of the WPA2-Personal key handshakes (IEEE Std 802.11-2020 12.7.6,
// 12.7.7) for AKM PSK and CCMP-128, key descriptor version 2 - the counterpart of handshake.hpp's
// Supplicant, for the access point (access_point.hpp). One per associated station. Heap-free.
//
//   message 1  ANonce                                     (replay counter r)
//   message 2  <- SNonce, the station's RSN element, MIC  PTK derived; MIC, counter r and the RSN
//                                                         element of the association request checked
//   message 3  install, MIC, key data (wrapped): the AP's RSN element, the GTK KDE (r+1)
//   message 4  <- MIC                                     keys ready
//   group 1    MIC, key data: GTK KDE                     (a new group key)
//   group 2    <- MIC
//
// Key data is padded with 0xDD 0x00... to a multiple of 8 bytes, at least one byte (12.7.2), and
// wrapped with the KEK (RFC 3394). A message without answer is sent again by retry() with a new
// replay counter, at most `attempts` times; then the handshake has failed (the access point ends
// the association).
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/wifi/handshake.hpp"
#include "rtos/wifi/wpa_crypto.hpp"

namespace rtos::wifi {

class Authenticator {
public:
    enum class State : std::uint8_t { idle, message1_sent, message3_sent, complete, group_sent, failed };
    enum class Drop : std::uint8_t { none, malformed, unexpected, replayed, bad_mic, rsn_mismatch, crypto };
    static constexpr unsigned attempts = 4;

    /// Starts the 4-way handshake with station `spa` and writes message 1 into `out` (its length).
    /// `ap_rsn` (the beacon's RSN element) and `sta_rsn` (the association request's) are kept by
    /// reference; `gtk` is the group key the station gets in message 3, its rsc the next packet
    /// number of the group key.
    std::size_t start(const Pmk& pmk, const MacAddress& aa, const MacAddress& spa, std::span<const std::uint8_t> ap_rsn,
                      std::span<const std::uint8_t> sta_rsn, std::span<const std::uint8_t, 32> anonce,
                      const GroupKey& gtk, std::span<std::uint8_t> out) noexcept {
        pmk_ = pmk;
        aa_ = aa;
        spa_ = spa;
        ap_rsn_ = ap_rsn;
        sta_rsn_ = sta_rsn;
        std::ranges::copy(anonce, anonce_.begin());
        gtk_ = gtk;
        replay_ = 0;
        tries_ = 0;
        drop_ = Drop::none;
        have_ptk_ = false;
        state_ = State::message1_sent;
        return message1(out);
    }

    /// Takes an EAPOL frame from the station; writes the next message into `out` and returns its
    /// length (0: none - message 4 or group message 2 completes, or the frame was dropped).
    std::size_t on_eapol(std::span<const std::uint8_t> f, std::span<std::uint8_t> out) noexcept {
        drop_ = Drop::none;
        if (f.size() < eapol::data || f[1] != 3 || f[4] != 2) {
            return dropped(Drop::malformed);
        }
        const std::size_t body = static_cast<std::size_t>(f[2]) << 8 | f[3];
        const std::size_t key_data = static_cast<std::size_t>(f[eapol::data_length]) << 8 | f[eapol::data_length + 1];
        if (eapol::header + body > f.size() || eapol::data + key_data > eapol::header + body) {
            return dropped(Drop::malformed);
        }
        f = f.first(eapol::header + body);
        const auto ki = static_cast<std::uint16_t>(f[eapol::key_info] << 8 | f[eapol::key_info + 1]);
        if ((ki & eapol::info::version_mask) != eapol::info::version_aes || (ki & eapol::info::ack) != 0 ||
            (ki & eapol::info::mic) == 0 || (ki & (eapol::info::request | eapol::info::error)) != 0) {
            return dropped(Drop::unexpected);
        }
        if (counter_of(f) != replay_) {
            return dropped(Drop::replayed);  // an answer to an older message
        }
        const bool pairwise = (ki & eapol::info::pairwise) != 0;
        if (state_ == State::message1_sent && pairwise && (ki & eapol::info::secure) == 0) {
            return message2(f, f.subspan(eapol::data, key_data), out);
        }
        if (state_ == State::message3_sent && pairwise && (ki & eapol::info::secure) != 0) {
            if (!mic_ok(f)) {
                return dropped(Drop::bad_mic);
            }
            state_ = State::complete;
            return 0;
        }
        if (state_ == State::group_sent && !pairwise && (ki & eapol::info::secure) != 0) {
            if (!mic_ok(f)) {
                return dropped(Drop::bad_mic);
            }
            state_ = State::complete;
            return 0;
        }
        return dropped(Drop::unexpected);
    }

    /// The last message again (new replay counter), or 0 after `attempts` messages: failed.
    std::size_t retry(std::span<std::uint8_t> out) noexcept {
        if (state_ != State::message1_sent && state_ != State::message3_sent && state_ != State::group_sent) {
            return 0;
        }
        if (tries_ >= attempts) {
            state_ = State::failed;
            return 0;
        }
        switch (state_) {
            case State::message1_sent: return message1(out);
            case State::message3_sent: return message3(out);
            default: return group_message1(out);
        }
    }

    /// A new group key for the station (group key handshake, 12.7.7); 0 unless complete.
    std::size_t rekey(const GroupKey& gtk, std::span<std::uint8_t> out) noexcept {
        if (state_ != State::complete) {
            return 0;
        }
        gtk_ = gtk;
        tries_ = 0;
        state_ = State::group_sent;
        return group_message1(out);
    }

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] Drop last_drop() const noexcept { return drop_; }
    [[nodiscard]] const PairwiseKeys& pairwise() const noexcept { return ptk_; }
    /// The pairwise key is known (message 2 was valid): the station installs it after message 3.
    [[nodiscard]] bool keys_derived() const noexcept { return have_ptk_; }

private:
    std::size_t dropped(Drop d) noexcept {
        drop_ = d;
        return 0;
    }
    static std::uint64_t counter_of(std::span<const std::uint8_t> f) noexcept {
        std::uint64_t c = 0;
        for (std::size_t i = 0; i < 8; ++i) c = c << 8 | f[eapol::replay + i];
        return c;
    }

    std::size_t message1(std::span<std::uint8_t> out) noexcept {
        ++tries_;
        return frame(eapol::info::pairwise | eapol::info::ack, anonce_, 0, {}, false, out);
    }

    std::size_t message2(std::span<const std::uint8_t> f, std::span<const std::uint8_t> key_data,
                         std::span<std::uint8_t> out) noexcept {
        std::array<std::uint8_t, 32> snonce;
        std::copy_n(f.begin() + eapol::nonce, 32, snonce.begin());
        std::array<std::uint8_t, 6 + 6 + 32 + 32> data;
        const bool aa_first = std::ranges::lexicographical_compare(aa_, spa_);
        std::ranges::copy(aa_first ? aa_ : spa_, data.begin());
        std::ranges::copy(aa_first ? spa_ : aa_, data.begin() + 6);
        const bool anonce_first = std::ranges::lexicographical_compare(anonce_, snonce);
        std::ranges::copy(anonce_first ? anonce_ : snonce, data.begin() + 12);
        std::ranges::copy(anonce_first ? snonce : anonce_, data.begin() + 44);
        std::array<std::uint8_t, 48> ptk;
        if (!prf_sha1(pmk_, "Pairwise key expansion", data, ptk)) {
            return dropped(Drop::crypto);
        }
        PairwiseKeys candidate;
        std::copy_n(ptk.begin(), 16, candidate.kck.begin());
        std::copy_n(ptk.begin() + 16, 16, candidate.kek.begin());
        std::copy_n(ptk.begin() + 32, 16, candidate.tk.begin());
        wipe(ptk);
        const PairwiseKeys previous = ptk_;
        ptk_ = candidate;
        if (!mic_ok(f)) {
            ptk_ = previous;  // a wrong passphrase, or a forged frame
            return dropped(Drop::bad_mic);
        }
        // the RSN element must be the one of the association request (12.7.6.3)
        if (key_data.size() < 2 || key_data[0] != element::rsn ||
            !std::ranges::equal(key_data.first(std::min<std::size_t>(key_data.size(), key_data[1] + 2u)), sta_rsn_)) {
            state_ = State::failed;
            return dropped(Drop::rsn_mismatch);
        }
        have_ptk_ = true;
        tries_ = 0;
        state_ = State::message3_sent;
        return message3(out);
    }

    std::size_t message3(std::span<std::uint8_t> out) noexcept {
        ++tries_;
        std::array<std::uint8_t, 128> plain{};
        std::size_t n = 0;
        if (ap_rsn_.size() > 64) {
            return dropped(Drop::crypto);
        }
        std::ranges::copy(ap_rsn_, plain.begin());
        n = ap_rsn_.size();
        n = put_gtk(plain, n);
        return frame(eapol::info::pairwise | eapol::info::install | eapol::info::ack | eapol::info::mic |
                         eapol::info::secure | eapol::info::encrypted,
                     anonce_, gtk_rsc(), std::span<const std::uint8_t>(plain.data(), n), true, out);
    }

    std::size_t group_message1(std::span<std::uint8_t> out) noexcept {
        ++tries_;
        std::array<std::uint8_t, 64> plain{};
        const std::size_t n = put_gtk(plain, 0);
        return frame(eapol::info::ack | eapol::info::mic | eapol::info::secure | eapol::info::encrypted, {}, gtk_rsc(),
                     std::span<const std::uint8_t>(plain.data(), n), true, out);
    }

    /// The GTK KDE (00-0F-AC:1: key ID, reserved, GTK) and the padding.
    std::size_t put_gtk(std::span<std::uint8_t> plain, std::size_t n) const noexcept {
        plain[n++] = element::vendor;
        plain[n++] = static_cast<std::uint8_t>(6 + gtk_.length);
        plain[n++] = 0x00;
        plain[n++] = 0x0F;
        plain[n++] = 0xAC;
        plain[n++] = 1;
        plain[n++] = gtk_.index & 0x03;
        plain[n++] = 0;
        std::copy_n(gtk_.key.begin(), gtk_.length, plain.begin() + static_cast<std::ptrdiff_t>(n));
        n += gtk_.length;
        const std::size_t pad = 8 - n % 8;
        plain[n] = element::vendor;
        std::fill_n(plain.begin() + static_cast<std::ptrdiff_t>(n + 1), pad - 1, 0);
        return n + pad;
    }

    [[nodiscard]] std::uint64_t gtk_rsc() const noexcept {
        std::uint64_t rsc = 0;
        for (std::size_t i = gtk_.rsc.size(); i-- > 0;) rsc = rsc << 8 | gtk_.rsc[i];
        return rsc;
    }

    /// An EAPOL-Key frame of the authenticator with the next replay counter.
    std::size_t frame(std::uint16_t ki, std::span<const std::uint8_t> nonce, std::uint64_t rsc,
                      std::span<const std::uint8_t> plain_key_data, bool mic, std::span<std::uint8_t> out) noexcept {
        const std::size_t wrapped = plain_key_data.empty() ? 0 : plain_key_data.size() + 8;
        const std::size_t n = eapol::data + wrapped;
        if (out.size() < n) {
            return dropped(Drop::crypto);
        }
        std::fill_n(out.begin(), n, 0);
        out[0] = 2;  // 802.1X-2004
        out[1] = 3;
        out[2] = static_cast<std::uint8_t>((n - eapol::header) >> 8);
        out[3] = static_cast<std::uint8_t>(n - eapol::header);
        out[4] = 2;
        ki |= eapol::info::version_aes;
        out[eapol::key_info] = static_cast<std::uint8_t>(ki >> 8);
        out[eapol::key_info + 1] = static_cast<std::uint8_t>(ki);
        out[eapol::key_length + 1] = 16;  // CCMP-128
        ++replay_;
        for (std::size_t i = 0; i < 8; ++i) out[eapol::replay + i] = static_cast<std::uint8_t>(replay_ >> (56 - 8 * i));
        std::ranges::copy(nonce, out.begin() + eapol::nonce);
        for (std::size_t i = 0; i < 6; ++i) out[eapol::rsc + i] = static_cast<std::uint8_t>(rsc >> (8 * i));
        out[eapol::data_length] = static_cast<std::uint8_t>(wrapped >> 8);
        out[eapol::data_length + 1] = static_cast<std::uint8_t>(wrapped);
        if (wrapped != 0 && !aes_key_wrap(std::span<const std::uint8_t, 16>(ptk_.kek), plain_key_data,
                                          out.subspan(eapol::data, wrapped))) {
            return dropped(Drop::crypto);
        }
        if (mic) {
            std::array<std::uint8_t, 20> mac;
            const std::array<std::span<const std::uint8_t>, 1> parts{std::span<const std::uint8_t>(out.data(), n)};
            if (!hmac_sha1(ptk_.kck, parts, mac)) {
                return dropped(Drop::crypto);
            }
            std::copy_n(mac.begin(), 16, out.begin() + eapol::mic);
        }
        return n;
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

    Pmk pmk_{};
    MacAddress aa_{};
    MacAddress spa_{};
    std::span<const std::uint8_t> ap_rsn_;
    std::span<const std::uint8_t> sta_rsn_;
    std::array<std::uint8_t, 32> anonce_{};
    GroupKey gtk_{};
    PairwiseKeys ptk_{};
    bool have_ptk_ = false;
    std::uint64_t replay_ = 0;
    unsigned tries_ = 0;
    State state_ = State::idle;
    Drop drop_ = Drop::none;
};

}  // namespace rtos::wifi
