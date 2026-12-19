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
//   * power save (11.2.3, power_save.hpp; with a PowerRadio and PowerSaveConfig::mode not none):
//     once the link is up and has been quiet for awake_ms, a Null frame with PM 1 tells the AP to
//     buffer the station's frames, and the radio's receiver goes off. It comes on wake_lead_ms
//     before the next beacon the station listens to (min_modem: every DTIM; max_modem: up to
//     listen_interval beacons apart, on DTIMs where the period allows), reads the TIM and sleeps
//     again - unless the AP holds unicast frames (PS-Poll for each, or a Null frame with PM 0) or
//     group frames follow the DTIM (received until one without More Data). Sending wakes the
//     station: data frames go out with PM 0, the AP sends at once from then on, until the station
//     has been quiet for awake_ms again. A missed beacon is waited for again at the next wake-up;
//     after resync_after in a row the receiver stays on until a beacon comes.
//     A Null frame with PM 1 whose ACK does not come is followed by one with PM 0 (the AP may
//     have it and buffer); a beacon whose TIM names the station while it is awake does the same.
//     Asleep for keepalive_ms without sending, the station sends a Null frame with PM 1 after a
//     beacon (the AP's idle timer) and listens a moment longer: an AP that no longer knows the
//     station answers with a deauthentication.
//   * link loss: besides a deauthentication or disassociation, the link fails (loss_reason()) when
//     nothing came from the AP for beacon_timeout_ms, when the AP's TSF went backwards (it
//     restarted and has forgotten the station; its beacons alone look like before), or when the AP
//     acknowledged none of the station's Null frames with PM 1 for beacon_timeout_ms. Joining
//     again is the caller's (web::DualWifiControl).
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
#include "rtos/wifi/power_save.hpp"
#include "rtos/wifi/station.hpp"
#include "rtos/wifi/wpa_crypto.hpp"

namespace rtos::wifi {

/// A radio that also receives: `receive(f)` calls `f(std::span<const std::uint8_t>)` for each
/// frame received since the last call and returns how many there were. A radio may pass a second
/// argument, the frame's age in microseconds (how long ago it was received): power save times
/// the beacons with it.
template <class R>
concept ReceivingRadio = FrameRadio<R> && requires(R& r, void (*f)(std::span<const std::uint8_t>)) {
    { r.receive(f) } -> std::convertible_to<std::size_t>;
};

using Clock = std::uint32_t (*)() noexcept;
using RandomFill = void (*)(std::span<std::uint8_t> out) noexcept;

template <ReceivingRadio Radio, net::PacketAllocator Pool, std::size_t RxQueue = 8, PowerSaveConfig Ps = PowerSaveConfig{}>
class Link {
    static_assert(RxQueue >= 1);
    static_assert(Ps.listen_interval >= 1 && Ps.poll_tries >= 1 && Ps.resync_after >= 1);

public:
    /// Whether this link saves power: a mode other than none and a radio that can sleep.
    static constexpr bool power_save = Ps.mode != PowerSave::none && PowerRadio<Radio>;
    enum class State : std::uint8_t { idle, joining, handshake, up, failed };

    /// How long the 4-way handshake may take after the association before the link gives up.
    static constexpr std::uint32_t handshake_timeout_ms = 5000;
    /// How long the link waits after message 4 before it reports up (and the stack sends). The AP
    /// installs its pairwise key only once message 4 has arrived; a protected frame right behind
    /// message 4 can reach it before that and is dropped (board against an AVM AP, 2026-12-15: the
    /// DHCP discover 2 ms after message 4 went unanswered in 4 of 5 joins, the client's retry
    /// came 3 s later). Frames received meanwhile are delivered.
    static constexpr std::uint32_t key_settle_ms = 100;
    /// Nothing from the AP, or no ACK from it, for this long: the link is lost (0: never).
    static constexpr std::uint32_t beacon_timeout_ms = rtos::config::wifi::beacon_timeout_ms;
    /// So many Null frames in a row without an ACK at least, before missing ACKs count as a loss.
    static constexpr std::uint32_t min_unacknowledged = 10;
    static constexpr std::size_t max_frame = 1600;

    /// Why an established link ended by itself.
    enum class Loss : std::uint8_t {
        none,
        ended_by_bss,     ///< deauthentication, disassociation (station().status(): the reason code)
        beacon_timeout,   ///< nothing from the AP for beacon_timeout_ms
        bss_restarted,    ///< the AP's TSF went backwards
        unacknowledged,   ///< the AP acknowledged nothing for beacon_timeout_ms
    };

    Link(Radio& radio, Pool& pool, const MacAddress& own, Clock clock, RandomFill random) noexcept
        : radio_(radio), pool_(pool), station_(radio, own), own_(own), clock_(clock), random_(random) {
        if constexpr (power_save) {
            station_.set_listen_interval(Ps.announced_listen_interval());
        }
    }

    Link(const Link&) = delete;
    Link& operator=(const Link&) = delete;

    /// Joins `bss` (open or WPA2-PSK CCMP); `pmk` is ignored for an open BSS. false: not supported.
    bool join(const Bss& bss, const Pmk& pmk) noexcept {
        ps_stop();
        clear_keys();
        beacons_.reset();
        tsf_us_ = 0;
        loss_ = Loss::none;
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
        ps_stop();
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
        if (beacon_timeout_ms != 0 && state_ == State::up && now - heard_at_ >= beacon_timeout_ms) {
            lose(Loss::beacon_timeout);
        }
        if constexpr (power_save) {
            ps_service(now);
        }
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        if (state_ == State::up) {
            std::uint32_t at = beacon_timeout_ms != 0 ? heard_at_ + beacon_timeout_ms : 0;
            if constexpr (power_save) {
                const std::uint32_t ps = ps_deadline();
                if (ps != 0 && (at == 0 || static_cast<std::int32_t>(ps - at) < 0)) {
                    at = ps;
                }
            }
            return at == 0 && beacon_timeout_ms != 0 ? 1 : at;
        }
        if constexpr (power_save) {
            if (ps_ != PsState::off) {
                return ps_deadline();
            }
        }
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
        std::uint32_t losses = 0;             ///< links that ended by themselves (loss_reason())
        std::uint32_t beacons = 0;            ///< the AP's beacons received while associated
        /// Beacons that did not arrive, from the gaps in the received ones' timestamps. With power
        /// save this includes those the station slept through.
        std::uint32_t beacon_gaps = 0;
    };
    /// Why the last link ended (Loss::none: it has not, or leave() ended it).
    [[nodiscard]] Loss loss_reason() const noexcept { return loss_; }
    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] const Station<Radio>& station() const noexcept { return station_; }
    [[nodiscard]] const Supplicant& supplicant() const noexcept { return supplicant_; }
    [[nodiscard]] const CcmpKey& pairwise_key() const noexcept { return pairwise_; }
    [[nodiscard]] const CcmpKey& group_key() const noexcept { return group_; }

    // ---- power save -----------------------------------------------------------------------------
    enum class PsState : std::uint8_t {
        off,         ///< no power save (link down, or none configured)
        awake,       ///< PM 0 at the AP: frames come at once
        entering,    ///< the Null frame with PM 1 is on its way
        dozing,      ///< receiver off until the next beacon the station listens to
        listening,   ///< receiver on, waiting for that beacon
        retrieving,  ///< after the beacon: the frames the TIM announced (PS-Poll, group frames)
    };
    struct PowerStats {
        std::uint32_t sleeps = 0;          ///< receiver switched off
        std::uint32_t beacons = 0;         ///< beacons received while listening
        std::uint32_t missed = 0;          ///< beacons not received while listening
        std::uint32_t ps_polls = 0;
        std::uint32_t polled_frames = 0;   ///< unicast frames a PS-Poll brought
        std::uint32_t group_waits = 0;     ///< DTIM beacons with group frames
        std::uint32_t tx_wakes = 0;        ///< woken by a frame to send
        std::uint32_t null_failures = 0;   ///< Null frames with PM 1 not acknowledged
        std::uint32_t resyncs = 0;         ///< receiver kept on after resync_after missed beacons
        std::uint32_t pm_mismatches = 0;   ///< awake, but the TIM showed the AP buffering for the station
        std::uint32_t keepalives = 0;      ///< Null frames sent after keepalive_ms without sending
        std::uint64_t asleep_ms = 0;       ///< receiver off in total
    };
    [[nodiscard]] PsState ps_state() const noexcept { return ps_; }
    [[nodiscard]] const PowerStats& power_stats() const noexcept { return ps_stats_; }
    [[nodiscard]] const BeaconClock& beacon_clock() const noexcept { return beacons_; }
    /// Milliseconds the receiver has been off, the current sleep included.
    [[nodiscard]] std::uint64_t asleep_ms() const noexcept {
        return ps_stats_.asleep_ms + (receiver_off_ ? clock_() - off_since_ : 0);
    }

private:
    void pump() noexcept {
        radio_.receive([this](std::span<const std::uint8_t> f, std::uint32_t age_us = 0) { on_frame(f, age_us); });
    }

    void on_frame(std::span<const std::uint8_t> f, std::uint32_t age_us = 0) noexcept {
        if (station_.state() == Station<Radio>::State::associated && f.size() >= header_bytes &&
            f[0] == subtype::beacon && std::equal(bss_.bssid.begin(), bss_.bssid.end(), f.begin() + 16)) {
            const auto b = parse_beacon_timing(f);
            if (!b || !on_bss_beacon(*b)) {
                return;
            }
            if constexpr (power_save) {
                if (ps_ != PsState::off) {
                    ps_on_beacon(*b, age_us);
                }
            }
            return;
        }
        const auto before = station_.state();
        auto d = station_.on_frame(f, clock_());
        const auto after = station_.state();
        if (before != after) {
            on_station_change(after);
        }
        if (!d) {
            return;
        }
        heard_at_ = clock_();
        if constexpr (power_save) {
            ps_on_data((d->destination[0] & 1) == 0, more_data(f));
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
            heard_at_ = associated_at_;
            unacknowledged_ = 0;
            state_ = rsn_ ? State::handshake : State::up;
        } else if (s == S::failed) {
            if (state_ == State::up) {
                loss_ = Loss::ended_by_bss;
                ++stats_.losses;
            }
            clear_keys();
            state_ = State::failed;
        }
    }

    /// A beacon of the station's BSS. false: it shows that the link is gone.
    bool on_bss_beacon(const BeaconTiming& b) noexcept {
        const std::uint64_t last = std::exchange(tsf_us_, b.timestamp_us);
        heard_at_ = clock_();
        ++stats_.beacons;
        if (last == 0) {
            return true;
        }
        // The TSF only counts up (11.1.3); a small step back may be a correction. An AP that
        // restarted starts again near 0 and knows no station.
        if (b.timestamp_us + 1'000'000 < last) {
            if (state_ == State::up) {
                lose(Loss::bss_restarted);
                return false;
            }
            return true;
        }
        if (const std::uint64_t bi = b.beacon_interval_tu * 1024u; bi != 0 && b.timestamp_us > last) {
            const std::uint64_t n = b.timestamp_us / bi - last / bi;
            stats_.beacon_gaps += n > 1 ? static_cast<std::uint32_t>(n - 1) : 0;
        }
        return true;
    }

    /// The link is gone without the BSS having said so: a deauthentication, should it still know
    /// the station, and down.
    void lose(Loss why) noexcept {
        leave();
        loss_ = why;
        ++stats_.losses;
        state_ = State::failed;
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
        if constexpr (power_save) {
            ps_before_send();
        }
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

    // ---- power save (see the top of the file) ---------------------------------------------------
    static bool reached(std::uint32_t now, std::uint32_t t) noexcept { return static_cast<std::int32_t>(now - t) >= 0; }

    [[nodiscard]] bool ps_allowed() noexcept {
        if constexpr (requires(Radio& r) { { r.power_save_allowed() } -> std::same_as<bool>; }) {
            return radio_.power_save_allowed();
        } else {
            return true;
        }
    }

    void receiver_on() noexcept {
        if (receiver_off_) {
            (void)radio_.set_receiver(true);
            receiver_off_ = false;
            ps_stats_.asleep_ms += clock_() - off_since_;
        }
    }
    void receiver_off() noexcept {
        if (!receiver_off_ && radio_.set_receiver(false)) {
            receiver_off_ = true;
            off_since_ = clock_();
            ++ps_stats_.sleeps;
        }
    }

    /// The link went down or another join starts: the receiver on, no power save.
    void ps_stop() noexcept {
        if constexpr (power_save) {
            receiver_on();
            ps_ = PsState::off;
            poll_pending_ = false;
            group_open_ = false;
        }
    }

    /// Sends a power management frame to the AP: a Null frame with `pm`, or a PS-Poll.
    bool ps_transmit_null(bool pm) noexcept {
        std::array<std::uint8_t, header_bytes> f{};
        const std::size_t n = station_.build_null(f, pm);
        return n != 0 && radio_.transmit(std::span<const std::uint8_t>(f.data(), n));
    }
    void ps_send_poll(std::uint32_t now) noexcept {
        std::array<std::uint8_t, 16> f{};
        const std::size_t n = build_ps_poll(f, own_, bss_.bssid, station_.aid());
        (void)radio_.transmit(std::span<const std::uint8_t>(f.data(), n));
        ++poll_tries_;
        ++ps_stats_.ps_polls;
        poll_pending_ = true;
        poll_deadline_ = now + Ps.poll_wait_ms;
    }

    /// Awake with PM 0 at the AP: a Null frame tells it (it sends what it holds at once).
    void ps_wake_with_null(std::uint32_t now) noexcept {
        receiver_on();
        (void)ps_transmit_null(false);
        poll_pending_ = false;
        ps_ = PsState::awake;
        awake_until_ = now + Ps.awake_ms;
    }

    /// The milliseconds clock value of station time `t_us` (rounded down when `up` is false).
    [[nodiscard]] static std::uint32_t ms_at(std::uint32_t now, std::uint32_t t_us, bool up) noexcept {
        const auto d = static_cast<std::int32_t>(t_us - now * 1000u);
        const std::int32_t ms = d >= 0 ? (d + (up ? 999 : 0)) / 1000 : -((-d + (up ? 0 : 999)) / 1000);
        return now + static_cast<std::uint32_t>(ms);
    }

    /// The TBTT of the next beacon to listen to, after `now`.
    [[nodiscard]] std::uint32_t next_listen(std::uint32_t now) const noexcept {
        const std::uint32_t bi = beacons_.interval_us();
        const std::uint8_t p = beacons_.dtim_period();
        bool dtim = true;
        std::uint32_t step = p;
        if constexpr (Ps.mode == PowerSave::max_modem) {
            dtim = p <= Ps.listen_interval;
            step = dtim ? (Ps.listen_interval / p) * p : Ps.listen_interval;
        }
        std::uint32_t earliest = now * 1000u + (Ps.wake_lead_ms + 1) * 1000u;
        if (listened_) {
            const std::uint32_t by_step = listen_tbtt_ + step * bi - bi / 2;
            if (static_cast<std::int32_t>(by_step - earliest) > 0) {
                earliest = by_step;
            }
        }
        return beacons_.next(earliest, dtim);
    }

    /// Receiver off until wake_lead_ms before the next beacon to listen to.
    void ps_doze(std::uint32_t now) noexcept {
        poll_pending_ = false;
        group_open_ = false;
        listen_tbtt_ = next_listen(now);
        listened_ = true;
        const std::uint32_t wake = ms_at(now, listen_tbtt_ - Ps.wake_lead_ms * 1000u, false);
        if (static_cast<std::int32_t>(wake - now) < 2) {  // too close to switch off
            ps_ = PsState::listening;
            ps_deadline_ = ms_at(now, listen_tbtt_ + Ps.beacon_wait_ms * 1000u, true);
            return;
        }
        receiver_off();
        ps_ = PsState::dozing;
        ps_deadline_ = wake;
    }

    void ps_service(std::uint32_t now) noexcept {
        if (state_ != State::up) {
            ps_stop();
            return;
        }
        if (ps_ == PsState::off) {
            ps_ = PsState::awake;
            awake_until_ = now + Ps.startup_awake_ms;
            last_tx_ = now;
            listened_ = false;
            return;
        }
        if (ps_ != PsState::awake && !ps_allowed()) {  // the radio has another user now
            ps_wake_with_null(now);
            return;
        }
        switch (ps_) {
            case PsState::off:
                break;
            case PsState::awake:
                if (beacons_.valid() && reached(now, awake_until_) && ps_allowed() && radio_.tx_idle() &&
                    ps_transmit_null(true)) {
                    last_tx_ = now;
                    ps_ = PsState::entering;
                    ps_deadline_ = now + 50;
                }
                break;
            case PsState::entering:
                if (radio_.tx_idle()) {
                    if (radio_.tx_acked()) {
                        unacknowledged_ = 0;
                        if (std::exchange(keepalive_, false)) {
                            // an AP that forgot the station deauthenticates it now: hear that
                            ps_ = PsState::retrieving;
                            poll_pending_ = false;
                            group_open_ = true;
                            group_until_ = now + Ps.group_wait_ms;
                        } else {
                            ps_doze(now);
                        }
                    } else {
                        keepalive_ = false;
                        if (unacknowledged_++ == 0) {
                            unacknowledged_since_ = now;
                        }
                        if (beacon_timeout_ms != 0 && unacknowledged_ >= min_unacknowledged &&
                            now - unacknowledged_since_ >= beacon_timeout_ms) {
                            lose(Loss::unacknowledged);
                            return;
                        }
                        // Not acknowledged: perhaps only the ACK got lost and the AP buffers the
                        // station's frames while the station stays awake and never reads the TIM
                        // (board, 2026-12-17: 310 in 20 minutes, OPC UA sessions dropped, HTTPS
                        // 3.7 s). A Null frame with PM 0 tells the AP the station is awake.
                        ++ps_stats_.null_failures;
                        (void)ps_transmit_null(false);
                        last_tx_ = now;
                        ps_ = PsState::awake;
                        awake_until_ = now + Ps.awake_ms;
                    }
                } else if (reached(now, ps_deadline_)) {
                    ps_ = PsState::awake;
                    awake_until_ = now + Ps.awake_ms;
                }
                break;
            case PsState::dozing:
                if (reached(now, ps_deadline_)) {
                    receiver_on();
                    ps_ = PsState::listening;
                    ps_deadline_ = ms_at(now, listen_tbtt_ + Ps.beacon_wait_ms * 1000u, true);
                }
                break;
            case PsState::listening:
                if (!resyncing_ && reached(now, ps_deadline_)) {
                    ++ps_stats_.missed;
                    if (++missed_ >= Ps.resync_after) {
                        resyncing_ = true;  // stays on until a beacon comes
                        ++ps_stats_.resyncs;
                    } else {
                        ps_doze(now);
                    }
                }
                break;
            case PsState::retrieving:
                if (poll_pending_ && reached(now, poll_deadline_)) {
                    if (poll_tries_ < Ps.poll_tries) {
                        ps_send_poll(now);
                    } else {
                        ps_wake_with_null(now);  // the AP does not answer PS-Polls: PM 0 instead
                        break;
                    }
                }
                if (group_open_ && reached(now, group_until_)) {
                    group_open_ = false;
                }
                if (!poll_pending_ && !group_open_) {
                    ps_doze(now);
                }
                break;
        }
    }

    [[nodiscard]] std::uint32_t ps_deadline() const noexcept {
        std::uint32_t at = 0;
        switch (ps_) {
            case PsState::off:       // service() starts power save
            case PsState::entering:  // the Null frame's TX status
                at = clock_() + 1;
                break;
            case PsState::awake: at = beacons_.valid() ? awake_until_ : 0; break;  // else a beacon first
            case PsState::dozing: at = ps_deadline_; break;
            case PsState::listening: at = resyncing_ ? 0 : ps_deadline_; break;
            case PsState::retrieving:
                at = poll_pending_ ? poll_deadline_ : group_until_;
                if (poll_pending_ && group_open_ && static_cast<std::int32_t>(group_until_ - at) < 0) {
                    at = group_until_;
                }
                break;
        }
        return at == 0 && ps_ != PsState::awake && ps_ != PsState::listening ? 1 : at;
    }

    void ps_on_beacon(const BeaconTiming& beacon, std::uint32_t age_us) noexcept {
        const BeaconTiming* b = &beacon;
        const std::uint32_t now = clock_();
        const std::uint8_t count = b->tim ? b->tim->dtim_count : 0;
        const std::uint8_t period = b->tim ? b->tim->dtim_period : 1;
        beacons_.on_beacon(now * 1000u - age_us, b->timestamp_us, b->beacon_interval_tu, count, period);
        if (ps_ == PsState::awake && b->tim && b->tim->has(station_.aid())) {
            // The AP buffers for a station it thinks asleep (a Null frame with PM 1 arrived, its
            // ACK did not): PM 0 again, it sends what it holds.
            ++ps_stats_.pm_mismatches;
            ps_wake_with_null(now);
            last_tx_ = now;
            return;
        }
        if (ps_ != PsState::listening) {
            return;
        }
        ++ps_stats_.beacons;
        missed_ = 0;
        resyncing_ = false;
        const bool group = b->tim && b->tim->group && b->tim->dtim_count == 0;
        const bool unicast = b->tim && b->tim->has(station_.aid());
        ps_ = PsState::retrieving;
        poll_pending_ = false;
        group_open_ = group;
        if (group) {
            ++ps_stats_.group_waits;
            group_until_ = now + Ps.group_wait_ms;
        }
        if (unicast) {
            if constexpr (Ps.ps_poll) {
                poll_tries_ = 0;
                ps_send_poll(now);
            } else {
                ps_wake_with_null(now);
                return;
            }
        }
        if (!group && !unicast) {
            if (reached(now, last_tx_ + Ps.keepalive_ms) && radio_.tx_idle() && ps_transmit_null(true)) {
                // nothing sent for keepalive_ms: the AP's idle timer
                ++ps_stats_.keepalives;
                last_tx_ = now;
                keepalive_ = true;
                ps_ = PsState::entering;  // dozes a moment after the frame is out
                ps_deadline_ = now + 50;
                return;
            }
            ps_doze(now);
        }
    }

    void ps_on_data(bool unicast, bool more) noexcept {
        const std::uint32_t now = clock_();
        if (unicast) {
            unacknowledged_ = 0;  // the AP hears the station: it answers it
            if (ps_ == PsState::awake) {
                awake_until_ = now + Ps.awake_ms;
            } else if (ps_ == PsState::retrieving && poll_pending_) {
                ++ps_stats_.polled_frames;
                poll_pending_ = false;
                if (more) {
                    poll_tries_ = 0;
                    ps_send_poll(now);
                }
            }
        } else if (group_open_) {
            if (more) {
                group_until_ = now + Ps.group_wait_ms;
            } else {
                group_open_ = false;
            }
        }
        if (ps_ == PsState::retrieving && !poll_pending_ && !group_open_) {
            ps_doze(now);
        }
    }

    /// A data frame goes out with PM 0: the station is awake from then on.
    void ps_before_send() noexcept {
        const std::uint32_t now = clock_();
        if (ps_ == PsState::off) {
            return;
        }
        if (ps_ != PsState::awake) {
            receiver_on();
            ps_ = PsState::awake;
            poll_pending_ = false;
            group_open_ = false;
            ++ps_stats_.tx_wakes;
        }
        awake_until_ = now + Ps.awake_ms;
        last_tx_ = now;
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
    // link loss
    Loss loss_ = Loss::none;
    std::uint32_t heard_at_ = 0;  ///< the last beacon or data frame from the AP
    std::uint64_t tsf_us_ = 0;    ///< the last beacon's timestamp (0: none since the join)
    std::uint32_t unacknowledged_ = 0;  ///< Null frames with PM 1 in a row without an ACK
    std::uint32_t unacknowledged_since_ = 0;
    // power save
    bool keepalive_ = false;     ///< the Null frame under way is a keep-alive
    PsState ps_ = PsState::off;
    std::uint32_t last_tx_ = 0;  // the last frame the station sent (keep-alive)
    BeaconClock beacons_;
    PowerStats ps_stats_{};
    bool receiver_off_ = false;
    bool listened_ = false;      ///< listen_tbtt_ holds the last beacon listened to
    bool poll_pending_ = false;
    bool group_open_ = false;
    bool resyncing_ = false;
    std::uint8_t missed_ = 0;     ///< beacons missed in a row
    std::uint8_t poll_tries_ = 0;
    std::uint32_t off_since_ = 0;
    std::uint32_t awake_until_ = 0;
    std::uint32_t ps_deadline_ = 0;
    std::uint32_t poll_deadline_ = 0;
    std::uint32_t group_until_ = 0;
    std::uint32_t listen_tbtt_ = 0;  ///< station time (us) of the beacon listened to
};

}  // namespace rtos::wifi
