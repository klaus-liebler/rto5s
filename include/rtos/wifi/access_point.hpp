// SPDX-License-Identifier: MIT
//
// A Wi-Fi access point (SoftAP) as an rto5s NetDriver (net/driver.hpp): the counterpart of
// link.hpp's station, for the set-up mode of a device - stations join it, the device's own
// services (DHCP server, web server) answer them. IEEE Std 802.11-2020 11.3 (authentication,
// association), 12.7.6/12.7.7 through authenticator.hpp, CCMP through ccmp.hpp.
//
//   * beacons every beacon interval (service()); probe requests for the SSID or any SSID get a
//     probe response.
//   * Open System authentication, then association with the SSID and - for WPA2-PSK - an RSN
//     element that offers PSK and CCMP; up to `MaxStations` stations, each with an association
//     ID. For WPA2 the 4-way handshake follows at once; a message without an answer is repeated
//     after `eapol_retry_ms`, and a station whose handshake fails is deauthenticated.
//   * receive: data frames from an associated station (ToDS) become Ethernet frames for the
//     stack: to the access point itself, or to a group address. Frames between two stations are
//     relayed (intra-BSS, 4.5.4.1), group frames relayed to the BSS and delivered.
//   * transmit: an Ethernet frame to a station becomes a FromDS data frame protected with its
//     pairwise key; a group frame goes out once, with the group key.
//
// The device's MAC address is the BSSID. Independent of the chip: radio, millisecond clock and
// random source are parameters, as with Link. No heap: frame buffers and the station table are
// members.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include "rtos/net/address.hpp"
#include "rtos/net/packet.hpp"
#include "rtos/wifi/ap_frame.hpp"
#include "rtos/wifi/authenticator.hpp"
#include "rtos/wifi/ccmp.hpp"
#include "rtos/wifi/frame.hpp"
#include "rtos/wifi/link.hpp"
#include "rtos/wifi/wpa_crypto.hpp"

namespace rtos::wifi {

template <ReceivingRadio Radio, net::PacketAllocator Pool, std::size_t MaxStations = 4, std::size_t RxQueue = 8>
class AccessPoint {
    static_assert(MaxStations >= 1 && MaxStations <= 2007);
    static_assert(RxQueue >= 1);

public:
    static constexpr std::size_t max_frame = 1600;
    static constexpr std::uint32_t eapol_retry_ms = 1000;

    enum class Peer : std::uint8_t { free, authenticated, handshake, up };
    /// What the access point knows about one station.
    struct StationInfo {
        MacAddress mac{};
        Peer state = Peer::free;
        std::uint16_t aid = 0;
    };

    struct Stats {
        std::uint32_t beacons = 0;
        std::uint32_t associations = 0;
        std::uint32_t rejected = 0;            ///< association refused: SSID, RSN element, table full
        std::uint32_t handshake_failures = 0;
        std::uint32_t rx_frames = 0;           ///< Ethernet frames handed to the stack
        std::uint32_t rx_undecryptable = 0;
        std::uint32_t rx_unprotected = 0;      ///< unprotected data from a station with keys
        std::uint32_t rx_queue_full = 0;
        std::uint32_t relayed = 0;             ///< frames between stations
        std::uint32_t tx_frames = 0;
        std::uint32_t tx_dropped = 0;          ///< unknown station, not up, too large
    };

    AccessPoint(Radio& radio, Pool& pool, const MacAddress& bssid, Clock clock, RandomFill random) noexcept
        : radio_(radio), pool_(pool), clock_(clock), random_(random) {
        identity_.bssid = bssid;
    }
    AccessPoint(const AccessPoint&) = delete;
    AccessPoint& operator=(const AccessPoint&) = delete;

    /// Opens the BSS `ssid` on `channel`: WPA2-PSK with `passphrase` (8..63 characters), open with
    /// an empty one. The SSID is copied. false: SSID or passphrase out of range.
    bool start(std::string_view ssid, std::string_view passphrase, std::uint8_t channel) noexcept {
        stop();
        if (ssid.empty() || ssid.size() > max_ssid) {
            return false;
        }
        std::copy(ssid.begin(), ssid.end(), ssid_.begin());
        identity_.ssid = std::string_view(ssid_.data(), ssid.size());
        identity_.channel = channel;
        identity_.rsn = !passphrase.empty();
        if (identity_.rsn) {
            if (!pmk_from_passphrase(passphrase, identity_.ssid, pmk_)) {
                return false;
            }
            new_group_key(1);
        }
        running_ = true;
        next_beacon_ = clock_();
        return true;
    }

    /// Deauthenticates every station and stops beaconing.
    void stop() noexcept {
        if (running_) {
            for (auto& s : stations_) {
                if (s.info.state != Peer::free) {
                    drop(s, 3);
                }
            }
        }
        running_ = false;
        group_ = CcmpKey();
        wipe(pmk_);
        wipe(group_tk_);
    }

    /// A new group key, sent to every station that is up (group key handshake).
    void rekey() noexcept {
        if (!running_ || !identity_.rsn) {
            return;
        }
        new_group_key(group_.key_id() == 1 ? 2 : 1);
        for (auto& s : stations_) {
            if (s.info.state == Peer::up) {
                send_eapol(s, s.auth.rekey(group_info(), eapol_));
                s.sent_at = clock_();
            }
        }
    }

    // ---- NetDriver ----------------------------------------------------------------------------
    [[nodiscard]] net::MacAddress mac() const noexcept {
        const auto& m = identity_.bssid;
        return net::MacAddress::from(m[0], m[1], m[2], m[3], m[4], m[5]);
    }
    [[nodiscard]] bool link_up() const noexcept { return running_; }

    bool transmit(net::PacketRef frame) noexcept {
        if (!running_ || frame->size() < 14 || frame->size() - 14 > max_frame - 64) {
            ++stats_.tx_dropped;
            return true;
        }
        const auto* e = reinterpret_cast<const std::uint8_t*>(frame->data());
        MacAddress destination, source;
        std::copy_n(e, 6, destination.begin());
        std::copy_n(e + 6, 6, source.begin());
        const auto ethertype = static_cast<std::uint16_t>(e[12] << 8 | e[13]);
        const std::span<const std::uint8_t> payload(e + 14, frame->size() - 14);
        if ((destination[0] & 1) != 0) {
            return send_group(destination, source, ethertype, payload);
        }
        Entry* s = find(destination);
        if (s == nullptr || s->info.state != Peer::up) {
            ++stats_.tx_dropped;
            return true;
        }
        return send_to(*s, source, ethertype, payload, true);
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

    // ---- NetService: beacons and handshake retries ---------------------------------------------
    void service() noexcept {
        pump();
        if (!running_) {
            return;
        }
        const std::uint32_t now = clock_();
        if (static_cast<std::int32_t>(now - next_beacon_) >= 0) {
            const std::size_t n = build_beacon(tx_plain_, identity_, broadcast, std::uint64_t{now} * 1000, next_sequence());
            if (radio_.transmit(std::span<const std::uint8_t>(tx_plain_.data(), n))) {
                ++stats_.beacons;
            }
            // the next TBTT (11.1.3.2): a multiple of the beacon interval of the TSF (the clock in
            // microseconds). A station in power save computes the TBTTs from the timestamps
            // (timestamp mod interval = how late the beacon is); a fixed 102 ms step would put
            // every beacon further off them: it missed most (tests/wifi_dual_test.cpp WifiDualPowerSave).
            const std::uint64_t bi = identity_.beacon_interval_tu * 1024u;
            const std::uint64_t next_tbtt = (std::uint64_t{now} * 1000 / bi + 1) * bi;
            next_beacon_ = static_cast<std::uint32_t>((next_tbtt + 999) / 1000);
        }
        for (auto& s : stations_) {
            const auto st = s.auth.state();
            const bool waiting = st == Authenticator::State::message1_sent || st == Authenticator::State::message3_sent ||
                                 st == Authenticator::State::group_sent;
            if (s.info.state == Peer::free || !waiting || now - s.sent_at < eapol_retry_ms) {
                continue;
            }
            const std::size_t n = s.auth.retry(eapol_);
            if (n == 0) {
                ++stats_.handshake_failures;
                drop(s, 15);  // 4-way handshake timeout (9.4.1.7)
                continue;
            }
            send_eapol(s, n);
            s.sent_at = now;
        }
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        if (!running_) {
            return 0;
        }
        return next_beacon_ == 0 ? 1 : next_beacon_;
    }

    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] bool running() const noexcept { return running_; }
    [[nodiscard]] std::uint8_t channel() const noexcept { return identity_.channel; }
    [[nodiscard]] const ApIdentity& identity() const noexcept { return identity_; }
    /// The station table (free entries included).
    [[nodiscard]] std::array<StationInfo, MaxStations> stations() const noexcept {
        std::array<StationInfo, MaxStations> out{};
        for (std::size_t i = 0; i < MaxStations; ++i) out[i] = stations_[i].info;
        return out;
    }
    [[nodiscard]] std::size_t station_count() const noexcept {
        return static_cast<std::size_t>(
            std::ranges::count_if(stations_, [](const Entry& e) { return e.info.state != Peer::free; }));
    }

private:
    struct Entry {
        StationInfo info{};
        Authenticator auth{};
        CcmpKey pairwise{};
        std::array<std::uint8_t, 64> rsn{};
        std::uint8_t rsn_length = 0;
        std::uint32_t sent_at = 0;
    };

    void new_group_key(std::uint8_t index) noexcept {
        random_(group_tk_);  // kept for the handshakes, which hand it to the stations
        group_ = CcmpKey(group_tk_, index, 0);
    }

    [[nodiscard]] GroupKey group_info() const noexcept {
        GroupKey g;
        std::copy(group_tk_.begin(), group_tk_.end(), g.key.begin());
        g.length = 16;
        g.index = group_.key_id();
        const std::uint64_t pn = group_.next_tx_pn();
        for (std::size_t i = 0; i < 6; ++i) g.rsc[i] = static_cast<std::uint8_t>(pn >> (8 * i));
        return g;
    }

    Entry* find(const MacAddress& m) noexcept {
        for (auto& s : stations_) {
            if (s.info.state != Peer::free && s.info.mac == m) {
                return &s;
            }
        }
        return nullptr;
    }

    std::uint16_t next_sequence() noexcept {
        sequence_ = static_cast<std::uint16_t>((sequence_ + 1) & 0xFFF);
        return sequence_;
    }

    void transmit_management(std::size_t n) noexcept {
        (void)radio_.transmit(std::span<const std::uint8_t>(mgmt_.data(), n));
    }

    /// Deauthenticates and forgets a station.
    void drop(Entry& s, std::uint16_t reason) noexcept {
        transmit_management(build_deauthentication_from_ap(mgmt_, s.info.mac, identity_.bssid, reason, next_sequence()));
        forget(s);
    }
    void forget(Entry& s) noexcept { s = Entry{}; }

    void pump() noexcept {
        radio_.receive([this](std::span<const std::uint8_t> f) { on_frame(f); });
    }

    void on_frame(std::span<const std::uint8_t> f) noexcept {
        if (!running_) {
            return;
        }
        if (const auto h = parse_management(f)) {
            on_management(f, *h);
            return;
        }
        auto d = parse_data_to_ap(f);
        if (!d || d->bssid != identity_.bssid) {
            return;
        }
        Entry* s = find(d->source);
        if (s == nullptr || s->info.state == Peer::authenticated) {
            return;  // class 3 frame from a station that is not associated (11.3.3)
        }
        if (d->is_protected) {
            const std::size_t n = s->pairwise.decrypt(f, rx_plain_);
            if (n == 0) {
                ++stats_.rx_undecryptable;
                return;
            }
            d = parse_data_to_ap(std::span<const std::uint8_t>(rx_plain_.data(), n));
            if (!d) {
                return;
            }
        } else if (identity_.rsn && d->ethertype != ethertype_eapol) {
            ++stats_.rx_unprotected;
            return;
        }
        if (d->ethertype == ethertype_eapol) {
            on_eapol(*s, d->payload);
            return;
        }
        if (s->info.state != Peer::up || d->ethertype == 0) {
            return;
        }
        if ((d->destination[0] & 1) != 0) {
            (void)send_group(d->destination, d->source, d->ethertype, d->payload);
            ++stats_.relayed;
            deliver(d->destination, d->source, d->ethertype, d->payload);
            return;
        }
        if (d->destination == identity_.bssid) {
            deliver(d->destination, d->source, d->ethertype, d->payload);
            return;
        }
        if (Entry* to = find(d->destination); to != nullptr && to->info.state == Peer::up) {
            (void)send_to(*to, d->source, d->ethertype, d->payload, true);
            ++stats_.relayed;
        }
    }

    void on_management(std::span<const std::uint8_t> f, const Header& h) noexcept {
        if (h.subtype == subtype::probe_request) {
            const auto p = parse_probe_request(f);
            if (p && (p->ssid.empty() || p->ssid == identity_.ssid)) {
                transmit_management(build_beacon(mgmt_, identity_, p->station, std::uint64_t{clock_()} * 1000,
                                                 next_sequence()));
            }
            return;
        }
        if (h.receiver != identity_.bssid || h.bssid != identity_.bssid) {
            return;
        }
        Entry* s = find(h.transmitter);
        if (parse_leave(f)) {
            if (s != nullptr) {
                forget(*s);
            }
            return;
        }
        if (const auto a = parse_authentication(f)) {
            if (a->transaction != 1) {
                return;
            }
            if (a->algorithm != 0) {
                transmit_management(
                    build_authentication_response(mgmt_, h.transmitter, identity_.bssid, 13, next_sequence()));
                return;  // 13: authentication algorithm not supported
            }
            if (s != nullptr) {
                forget(*s);  // a new authentication ends the old association
            }
            s = free_entry();
            const std::uint16_t status = s == nullptr ? 17 : status_success;  // 17: too many stations
            if (s != nullptr) {
                s->info.mac = h.transmitter;
                s->info.state = Peer::authenticated;
            }
            transmit_management(build_authentication_response(mgmt_, h.transmitter, identity_.bssid, status, next_sequence()));
            return;
        }
        if (const auto r = parse_association_request(f)) {
            if (s == nullptr) {
                // not authenticated (11.3.3): class 2 frame -> deauthentication, reason 6
                transmit_management(build_deauthentication_from_ap(mgmt_, h.transmitter, identity_.bssid, 6, next_sequence()));
                return;
            }
            const std::uint16_t status = association_status(*r);
            if (status != status_success) {
                ++stats_.rejected;
                transmit_management(build_association_response(mgmt_, identity_, h.transmitter, status, 0, next_sequence()));
                forget(*s);
                return;
            }
            s->info.aid = static_cast<std::uint16_t>(s - stations_.data() + 1);
            s->pairwise = CcmpKey();
            transmit_management(build_association_response(mgmt_, identity_, h.transmitter, status_success, s->info.aid,
                                                           next_sequence()));
            ++stats_.associations;
            if (!identity_.rsn) {
                s->info.state = Peer::up;
                return;
            }
            std::copy(r->rsn.begin(), r->rsn.end(), s->rsn.begin());
            s->rsn_length = static_cast<std::uint8_t>(r->rsn.size());
            s->info.state = Peer::handshake;
            std::array<std::uint8_t, 32> anonce;
            random_(anonce);
            const std::size_t n = s->auth.start(pmk_, identity_.bssid, s->info.mac, rsn_ap,
                                                std::span<const std::uint8_t>(s->rsn.data(), s->rsn_length), anonce,
                                                group_info(), eapol_);
            send_eapol(*s, n);
            s->sent_at = clock_();
        }
    }

    /// 0, or why the association is refused (9.4.1.9).
    std::uint16_t association_status(const AssociationRequest& r) const noexcept {
        if (r.ssid != identity_.ssid) {
            return 1;  // unspecified failure
        }
        if (!identity_.rsn) {
            return status_success;
        }
        if (r.rsn.size() < 2 || r.rsn.size() > 64) {
            return 43;  // invalid AKMP: WPA2 required
        }
        // pairwise and group CCMP, AKM PSK (the first suites the station lists are enough here:
        // the access point offers nothing else)
        const auto akm = detail::rsn_akms(r.rsn.subspan(2), false);
        constexpr std::array<std::uint8_t, 4> ccmp{0x00, 0x0F, 0xAC, 4};
        const auto body = r.rsn.subspan(2);
        if (body.size() < 8 || !std::ranges::equal(body.subspan(2, 4), ccmp)) {
            return 41;  // invalid group cipher
        }
        if (!akm.psk) {
            return 43;
        }
        const std::size_t pairwise = load_le16(body, 6);
        bool has_ccmp = false;
        for (std::size_t i = 0; i < pairwise && 8 + 4 * i + 4 <= body.size(); ++i) {
            has_ccmp = has_ccmp || std::ranges::equal(body.subspan(8 + 4 * i, 4), ccmp);
        }
        return has_ccmp ? status_success : 42;  // 42: invalid pairwise cipher
    }

    Entry* free_entry() noexcept {
        for (auto& s : stations_) {
            if (s.info.state == Peer::free) {
                return &s;
            }
        }
        return nullptr;
    }

    void on_eapol(Entry& s, std::span<const std::uint8_t> payload) noexcept {
        const std::size_t n = s.auth.on_eapol(payload, eapol_);
        if (s.auth.state() == Authenticator::State::failed) {
            ++stats_.handshake_failures;
            drop(s, 2);  // previous authentication no longer valid
            return;
        }
        if (n != 0) {
            send_eapol(s, n);
            s.sent_at = clock_();
            return;
        }
        if (s.auth.state() == Authenticator::State::complete && s.info.state == Peer::handshake) {
            s.pairwise = CcmpKey(std::span<const std::uint8_t, 16>(s.auth.pairwise().tk), 0, 0);
            s.info.state = Peer::up;
        }
    }

    /// EAPOL to a station: protected once its pairwise key is in (the group key handshake).
    void send_eapol(Entry& s, std::size_t n) noexcept {
        if (n == 0) {
            return;
        }
        (void)send_to(s, identity_.bssid, ethertype_eapol, std::span<const std::uint8_t>(eapol_.data(), n),
                      s.pairwise.valid());
    }

    bool send_to(Entry& s, const MacAddress& source, std::uint16_t ethertype, std::span<const std::uint8_t> payload,
                 bool protect) noexcept {
        if (header_bytes + 8 + payload.size() > tx_plain_.size()) {
            ++stats_.tx_dropped;
            return true;
        }
        const std::size_t n =
            build_data_from_ap(tx_plain_, identity_.bssid, s.info.mac, source, ethertype, payload, next_sequence());
        return seal_and_send(std::span<const std::uint8_t>(tx_plain_.data(), n), protect && identity_.rsn ? &s.pairwise : nullptr);
    }

    bool send_group(const MacAddress& destination, const MacAddress& source, std::uint16_t ethertype,
                    std::span<const std::uint8_t> payload) noexcept {
        if (header_bytes + 8 + payload.size() > tx_plain_.size()) {
            ++stats_.tx_dropped;
            return true;
        }
        const std::size_t n =
            build_data_from_ap(tx_plain_, identity_.bssid, destination, source, ethertype, payload, next_sequence());
        return seal_and_send(std::span<const std::uint8_t>(tx_plain_.data(), n), identity_.rsn ? &group_ : nullptr);
    }

    bool seal_and_send(std::span<const std::uint8_t> out, CcmpKey* key) noexcept {
        if (key != nullptr) {
            const std::size_t m = key->encrypt(out, tx_sealed_);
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

    void deliver(const MacAddress& destination, const MacAddress& source, std::uint16_t ethertype,
                 std::span<const std::uint8_t> payload) noexcept {
        if (count_ == RxQueue) {
            ++stats_.rx_queue_full;
            return;
        }
        net::PacketRef p = pool_.allocate(0);
        if (!p || p->tailroom() < 14 + payload.size()) {
            ++stats_.rx_queue_full;
            return;
        }
        auto* e = reinterpret_cast<std::uint8_t*>(p->append(14));
        std::copy(destination.begin(), destination.end(), e);
        std::copy(source.begin(), source.end(), e + 6);
        e[12] = static_cast<std::uint8_t>(ethertype >> 8);
        e[13] = static_cast<std::uint8_t>(ethertype);
        p->append(std::as_bytes(payload));
        queue_[(head_ + count_) % RxQueue] = std::move(p);
        ++count_;
        ++stats_.rx_frames;
    }

    Radio& radio_;
    Pool& pool_;
    Clock clock_;
    RandomFill random_;
    ApIdentity identity_{};
    std::array<char, max_ssid> ssid_{};
    Pmk pmk_{};
    bool running_ = false;
    std::uint32_t next_beacon_ = 0;
    std::uint16_t sequence_ = 0;
    CcmpKey group_{};
    std::array<std::uint8_t, 16> group_tk_{};
    std::array<Entry, MaxStations> stations_{};
    Stats stats_{};
    std::array<net::PacketRef, RxQueue> queue_{};
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    std::array<std::uint8_t, 256> eapol_{};
    std::array<std::uint8_t, 128> mgmt_{};
    std::array<std::uint8_t, max_frame> rx_plain_{};
    std::array<std::uint8_t, max_frame> tx_plain_{};
    std::array<std::uint8_t, max_frame + ccmp_overhead> tx_sealed_{};
};

}  // namespace rtos::wifi
