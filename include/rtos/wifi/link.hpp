// SPDX-License-Identifier: MIT
//
// A Wi-Fi station as an rto5s NetDriver (net/driver.hpp): the upper MAC of station.hpp, the
// WPA2 supplicant of handshake.hpp and CCMP of ccmp.hpp between a frame radio and the network
// stack's Ethernet frames.
//
//   * receive: frames come from the radio (`radio.receive(f)` calls f once per frame, a frame
//     without FCS). Management frames go to the station; EAPOL frames to the supplicant, whose
//     replies go out at once; every other data frame from the BSS becomes an Ethernet frame
//     (destination, source, ethertype from LLC/SNAP, payload; IEEE Std 802.11-2020 5.1.4 and
//     IEEE Std 802.1H) in a packet buffer, queued for the stack. With an RSN BSS, data frames
//     must be protected once the keys are in: an unprotected one is dropped, except EAPOL (the
//     AP repeats message 3 unprotected when message 4 got lost: board, 2026-12-14; the
//     supplicant checks MIC and replay counter).
//   * transmit: an Ethernet frame becomes a data frame to the AP (ToDS, LLC/SNAP), protected
//     with the pairwise key once it is in.
//   * keys: the pairwise and the group key go in after message 4 is sent (12.7.6.5), a new
//     group key after the group key handshake. The link is up from then on (for an open BSS:
//     from the association) until the AP ends the association or leave() is called.
//
// Independent of the chip and the clock: the radio, a millisecond clock and a random source are
// parameters. Called from the network thread only (receive, transmit, service). No heap: the
// frame buffers (3 x 1600 bytes) and RxQueue packet references are members.
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include "rtos/net/address.hpp"
#include "rtos/net/packet.hpp"
#include "rtos/wifi/ccmp.hpp"
#include "rtos/wifi/frame.hpp"
#include "rtos/wifi/handshake.hpp"
#include "rtos/wifi/station.hpp"
#include "rtos/wifi/wpa_crypto.hpp"

namespace rtos::wifi {

/// A radio that also receives: `receive(f)` calls `f(std::span<const std::uint8_t>)` for each
/// frame received since the last call and returns how many there were.
template <class R>
concept ReceivingRadio = FrameRadio<R> && requires(R& r, void (*f)(std::span<const std::uint8_t>)) {
    { r.receive(f) } -> std::convertible_to<std::size_t>;
};

using Clock = std::uint32_t (*)() noexcept;
using RandomFill = void (*)(std::span<std::uint8_t> out) noexcept;

template <ReceivingRadio Radio, net::PacketAllocator Pool, std::size_t RxQueue = 8>
class Link {
    static_assert(RxQueue >= 1);

public:
    enum class State : std::uint8_t { idle, joining, handshake, up, failed };

    /// How long the 4-way handshake may take after the association before the link gives up.
    static constexpr std::uint32_t handshake_timeout_ms = 5000;
    /// How long the link waits after message 4 before it reports up (and the stack sends). The AP
    /// installs its pairwise key only once message 4 has arrived; a protected frame right behind
    /// message 4 can reach it before that and is dropped (board against an AVM AP, 2026-12-15: the
    /// DHCP discover 2 ms after message 4 went unanswered in 4 of 5 joins, the client's retry
    /// came 3 s later). Frames received meanwhile are delivered.
    static constexpr std::uint32_t key_settle_ms = 100;
    static constexpr std::size_t max_frame = 1600;

    Link(Radio& radio, Pool& pool, const MacAddress& own, Clock clock, RandomFill random) noexcept
        : radio_(radio), pool_(pool), station_(radio, own), own_(own), clock_(clock), random_(random) {}

    Link(const Link&) = delete;
    Link& operator=(const Link&) = delete;

    /// Joins `bss` (open or WPA2-PSK CCMP); `pmk` is ignored for an open BSS. false: not supported.
    bool join(const Bss& bss, const Pmk& pmk) noexcept {
        clear_keys();
        bss_ = bss;
        rsn_ = bss.security != Security::open;
        if (!station_.join(bss, clock_())) {
            state_ = State::failed;
            return false;
        }
        if (rsn_) {
            supplicant_.start(pmk, bss.bssid, own_, station_.own_rsn(),
                              std::span<const std::uint8_t>(bss_.rsn_element.data(), bss_.rsn_length));
        }
        state_ = State::joining;
        return true;
    }

    /// Leaves the BSS (deauthentication); the link goes down.
    void leave() noexcept {
        station_.leave();
        clear_keys();
        state_ = State::idle;
    }

    // ---- NetDriver ----------------------------------------------------------------------------
    [[nodiscard]] net::MacAddress mac() const noexcept {
        return net::MacAddress::from(own_[0], own_[1], own_[2], own_[3], own_[4], own_[5]);
    }
    [[nodiscard]] bool link_up() const noexcept { return state_ == State::up; }

    bool transmit(net::PacketRef frame) noexcept {
        if (state_ != State::up || frame->size() < 14 || frame->size() - 14 > max_frame - 64) {
            ++stats_.tx_dropped;
            return true;  // as a cable would: the frame is gone
        }
        const auto* e = reinterpret_cast<const std::uint8_t*>(frame->data());
        MacAddress destination;
        std::copy_n(e, 6, destination.begin());
        const auto ethertype = static_cast<std::uint16_t>(e[12] << 8 | e[13]);
        return send(destination, ethertype, std::span<const std::uint8_t>(e + 14, frame->size() - 14));
    }

    net::PacketRef receive() noexcept {
        if (count_ == 0) {
            pump();
        }
        if (count_ == 0) {
            return {};
        }
        net::PacketRef p = std::move(queue_[head_]);
        head_ = (head_ + 1) % RxQueue;
        --count_;
        return p;
    }

    // ---- NetService: the station's and the handshake's timers ----------------------------------
    void service() noexcept {
        pump();
        const std::uint32_t now = clock_();
        station_.poll(now);
        if (state_ == State::joining && station_.state() == Station<Radio>::State::failed) {
            state_ = State::failed;
        }
        if (state_ == State::handshake && pairwise_.valid() && now - keys_at_ >= key_settle_ms) {
            state_ = State::up;
        }
        if (state_ == State::handshake && !pairwise_.valid() && now - associated_at_ >= handshake_timeout_ms) {
            ++stats_.handshake_failures;
            leave();
            state_ = State::failed;
        }
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        if (state_ == State::handshake && pairwise_.valid()) {
            const std::uint32_t at = keys_at_ + key_settle_ms;
            return at == 0 ? 1 : at;
        }
        if (state_ == State::joining || state_ == State::handshake) {
            const std::uint32_t at = clock_() + Station<Radio>::timeout_ms / 4;
            return at == 0 ? 1 : at;
        }
        return 0;
    }

    struct Stats {
        std::uint32_t rx_frames = 0;          ///< Ethernet frames handed to the stack
        std::uint32_t rx_undecryptable = 0;   ///< MIC, key ID or replay
        std::uint32_t rx_unprotected = 0;     ///< unprotected data frames once the keys are in
        std::uint32_t rx_queue_full = 0;      ///< queue or packet pool full
        std::uint32_t tx_frames = 0;
        std::uint32_t tx_dropped = 0;         ///< link down, frame too large, encryption failed
        std::uint32_t eapol_replies = 0;
        std::uint32_t group_rekeys = 0;
        std::uint32_t handshake_failures = 0;
    };
    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] const Station<Radio>& station() const noexcept { return station_; }
    [[nodiscard]] const Supplicant& supplicant() const noexcept { return supplicant_; }
    [[nodiscard]] const CcmpKey& pairwise_key() const noexcept { return pairwise_; }
    [[nodiscard]] const CcmpKey& group_key() const noexcept { return group_; }

private:
    void pump() noexcept {
        radio_.receive([this](std::span<const std::uint8_t> f) { on_frame(f); });
    }

    void on_frame(std::span<const std::uint8_t> f) noexcept {
        const auto before = station_.state();
        auto d = station_.on_frame(f, clock_());
        const auto after = station_.state();
        if (before != after) {
            on_station_change(after);
        }
        if (!d) {
            return;
        }
        const bool was_protected = d->is_protected;
        if (was_protected) {
            CcmpKey& key = (d->destination[0] & 1) != 0 ? group_ : pairwise_;
            const std::size_t n = key.decrypt(f, rx_plain_);
            if (n == 0) {
                ++stats_.rx_undecryptable;
                return;
            }
            d = parse_data_from_ap(std::span<const std::uint8_t>(rx_plain_.data(), n));
            if (!d) {
                return;
            }
        } else if (rsn_ && pairwise_.valid() && d->ethertype != ethertype_eapol) {
            ++stats_.rx_unprotected;
            return;
        }
        if (d->ethertype == ethertype_eapol) {
            on_eapol(d->payload, was_protected);
            return;
        }
        if ((state_ != State::up && !(state_ == State::handshake && pairwise_.valid())) || d->ethertype == 0) {
            return;
        }
        deliver(*d);
    }

    void on_station_change(typename Station<Radio>::State s) noexcept {
        using S = typename Station<Radio>::State;
        if (s == S::associated) {
            associated_at_ = clock_();
            state_ = rsn_ ? State::handshake : State::up;
        } else if (s == S::failed) {
            clear_keys();
            state_ = State::failed;
        }
    }

    /// An EAPOL frame. The reply goes out as protected as the frame came in: the AP repeats
    /// message 3 unprotected when message 4 got lost (it has no pairwise key before message 4),
    /// so that message 4 must go out unprotected again; the group key handshake comes protected.
    void on_eapol(std::span<const std::uint8_t> payload, bool was_protected) noexcept {
        if (!rsn_) {
            return;
        }
        std::array<std::uint8_t, 32> nonce;
        random_(nonce);
        const unsigned updates = supplicant_.group_updates();
        const std::size_t n = supplicant_.on_eapol(payload, nonce, eapol_reply_);
        wipe(std::span<std::uint8_t>(nonce));
        if (n != 0 &&
            send(bss_.bssid, ethertype_eapol, std::span<const std::uint8_t>(eapol_reply_.data(), n), was_protected)) {
            ++stats_.eapol_replies;
        }
        if (supplicant_.state() == Supplicant::State::failed) {
            ++stats_.handshake_failures;
            leave();
            state_ = State::failed;
            return;
        }
        if (supplicant_.state() != Supplicant::State::complete) {
            return;
        }
        if (!pairwise_.valid()) {  // message 4 is out: the keys go in (12.7.6.5)
            pairwise_ = CcmpKey(std::span<const std::uint8_t, 16>(supplicant_.pairwise().tk), 0, 0);
            install_group();
            keys_at_ = clock_();  // up after key_settle_ms (service())
        } else if (supplicant_.group_updates() != updates) {
            install_group();
            ++stats_.group_rekeys;
        }
    }

    void install_group() noexcept {
        const GroupKey& g = supplicant_.group();
        std::uint64_t rsc = 0;
        for (std::size_t i = g.rsc.size(); i-- > 0;) {
            rsc = rsc << 8 | g.rsc[i];
        }
        group_ = CcmpKey(std::span<const std::uint8_t, 16>(g.key.data(), 16), g.index, rsc);
    }

    void clear_keys() noexcept {
        pairwise_ = CcmpKey();
        group_ = CcmpKey();
    }

    bool send(const MacAddress& destination, std::uint16_t ethertype, std::span<const std::uint8_t> payload,
              bool protect = true) noexcept {
        const std::size_t n = station_.build_data(tx_plain_, destination, ethertype, payload);
        if (n == 0) {
            ++stats_.tx_dropped;
            return true;
        }
        std::span<const std::uint8_t> out(tx_plain_.data(), n);
        if (protect && rsn_ && pairwise_.valid()) {
            const std::size_t m = pairwise_.encrypt(out, tx_sealed_);
            if (m == 0) {
                ++stats_.tx_dropped;
                return true;
            }
            out = std::span<const std::uint8_t>(tx_sealed_.data(), m);
        }
        if (!radio_.transmit(out)) {
            return false;
        }
        ++stats_.tx_frames;
        return true;
    }

    void deliver(const DataFrame& d) noexcept {
        if (count_ == RxQueue) {
            ++stats_.rx_queue_full;
            return;
        }
        net::PacketRef p = pool_.allocate(0);
        if (!p || p->tailroom() < 14 + d.payload.size()) {
            ++stats_.rx_queue_full;
            return;
        }
        auto* e = reinterpret_cast<std::uint8_t*>(p->append(14));
        std::copy(d.destination.begin(), d.destination.end(), e);
        std::copy(d.source.begin(), d.source.end(), e + 6);
        e[12] = static_cast<std::uint8_t>(d.ethertype >> 8);
        e[13] = static_cast<std::uint8_t>(d.ethertype);
        p->append(std::as_bytes(d.payload));
        queue_[(head_ + count_) % RxQueue] = std::move(p);
        ++count_;
        ++stats_.rx_frames;
    }

    Radio& radio_;
    Pool& pool_;
    Station<Radio> station_;
    MacAddress own_;
    Clock clock_;
    RandomFill random_;
    Bss bss_{};
    bool rsn_ = false;
    State state_ = State::idle;
    std::uint32_t associated_at_ = 0;
    std::uint32_t keys_at_ = 0;  // message 4 out, keys in
    Supplicant supplicant_;
    CcmpKey pairwise_;
    CcmpKey group_;
    Stats stats_{};
    std::array<net::PacketRef, RxQueue> queue_{};
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    std::array<std::uint8_t, 256> eapol_reply_{};
    std::array<std::uint8_t, max_frame> rx_plain_{};
    std::array<std::uint8_t, max_frame> tx_plain_{};
    std::array<std::uint8_t, max_frame + ccmp_overhead> tx_sealed_{};
};

}  // namespace rtos::wifi
