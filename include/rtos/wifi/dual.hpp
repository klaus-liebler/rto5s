// SPDX-License-Identifier: MIT
//
// One radio, two roles: the station (Link) and the access point (AccessPoint) of the own upper MAC
// share a radio, as ESP-IDF's APSTA mode does - the device keeps its set-up access point open
// while it joins another network. Chip independent: the application gives a radio that receives
// with the signal strength and tunes channels (concept DualRadio; the ESP32-S3's own data path in
// apps/esp32s3/webmanager.cpp, the simulated air in tests/wifi_dual_test.cpp).
//
//   rtos::wifi::Dual<Radio, Pool> wifi{radio, sta_pool, ap_pool, sta_mac, ap_mac, clock, random};
//   stack.attach(wifi.station()); stack.attach(wifi.access_point());
//   net::NetRuntime runtime{stack, net::service<"wifi">(wifi), ...};  // one NetService for both roles and the scan
//
// - Received frames are sorted to the roles by their receiver address: the station's, the access
//   point's (BSSID); group frames, beacons and probe responses by their BSSID or transmitter (the
//   station's network or the own access point); probe requests to the access point; every beacon
//   and probe response also into the scan table. The radio receives everything (monitor mode):
//   the rest is dropped. Each role has its own
//   queue, so neither starves the other.
// - One channel: the access point follows the station. join() tunes to the network's channel; an
//   open access point on another channel restarts there (its clients join again - the 802.11
//   channel switch announcement would keep them, a later step).
// - scan_start(ssid): probe requests (naming `ssid`, if given) on channels 1..channels,
//   `scan_dwell_ms` each, without blocking;
//   then back to the working channel. The access point beacons on, off its channel for that time.
// - Power save (link.hpp, power_save.hpp): with a radio that can sleep (PowerRadio) the station
//   switches the receiver off between beacons - only while the access point is closed and no scan
//   runs; both switch it on again.
#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

#include "rtos/net/packet.hpp"
#include "rtos/wifi/access_point.hpp"
#include "rtos/wifi/frame.hpp"
#include "rtos/wifi/link.hpp"
#include "rtos/wifi/scan.hpp"

namespace rtos::wifi {

/// A radio for both roles: `receive(f)` calls `f(frame, rssi_dbm)` for every frame received since
/// the last call; `set_channel(ch)` tunes (2.4 GHz channel number).
template <class R>
concept DualRadio = FrameRadio<R> && requires(R& r, void (*f)(std::span<const std::uint8_t>, std::int8_t), std::uint8_t ch) {
    { r.receive(f) } -> std::convertible_to<std::size_t>;
    { r.set_channel(ch) } -> std::same_as<bool>;
};

struct DualConfig {
    std::size_t queue_frames = 6;   ///< per role
    std::size_t max_stations = 4;   ///< of the access point
    std::size_t rx_queue = 8;       ///< packets per role, for the stack
    std::size_t scan_entries = 16;
    std::uint8_t channels = 13;     ///< 2.4 GHz, Europe
    std::uint32_t scan_dwell_ms = 150;  ///< per channel: a beacon interval (102 ms) and the answers
    std::uint8_t scan_probes = 2;       ///< probe requests per channel
    PowerSaveConfig power_save{};       ///< the station's (rto5s_config::wifi by default)
};

template <DualRadio Radio, net::PacketAllocator Pool, DualConfig Config = DualConfig{}>
class Dual {
    static_assert(Config.queue_frames >= 1 && Config.channels >= 1 && Config.channels <= 14);
    class View;

public:
    static constexpr std::size_t max_frame = 1600;
    using Sta = Link<View, Pool, Config.rx_queue, Config.power_save>;
    using Ap = AccessPoint<View, Pool, Config.max_stations, Config.rx_queue>;

    struct Stats {
        std::uint32_t to_station = 0;
        std::uint32_t to_access_point = 0;
        std::uint32_t foreign = 0;      ///< for neither address (monitor mode)
        std::uint32_t queue_full = 0;
        std::uint32_t too_large = 0;
        std::uint32_t scans = 0;
    };

    Dual(Radio& radio, Pool& sta_pool, Pool& ap_pool, const MacAddress& sta_mac, const MacAddress& ap_mac, Clock clock,
         RandomFill random) noexcept
        : radio_(radio), sta_mac_(sta_mac), ap_mac_(ap_mac), clock_(clock),
          sta_(sta_view_, sta_pool, sta_mac, clock, random), ap_(ap_view_, ap_pool, ap_mac, clock, random) {}
    Dual(const Dual&) = delete;
    Dual& operator=(const Dual&) = delete;

    [[nodiscard]] Sta& station() noexcept { return sta_; }
    [[nodiscard]] Ap& access_point() noexcept { return ap_; }
    [[nodiscard]] const Sta& station() const noexcept { return sta_; }
    [[nodiscard]] const Ap& access_point() const noexcept { return ap_; }
    [[nodiscard]] std::uint8_t channel() const noexcept { return channel_; }
    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    /// The roles' millisecond clock.
    [[nodiscard]] std::uint32_t now() const noexcept { return clock_(); }

    /// Opens the access point; on the station's channel while it is in a network, else on
    /// `channel`. The SSID and the passphrase are copied (a later channel change restarts it).
    bool ap_start(std::string_view ssid, std::string_view passphrase, std::uint8_t channel) noexcept {
        if (ssid.size() > ap_ssid_.size() - 1 || passphrase.size() > ap_pass_.size() - 1) {
            return false;
        }
        std::ranges::fill(ap_ssid_, '\0');
        std::ranges::fill(ap_pass_, '\0');
        std::ranges::copy(ssid, ap_ssid_.begin());
        std::ranges::copy(passphrase, ap_pass_.begin());
        receiver_on();
        if (sta_.state() == Sta::State::idle || sta_.state() == Sta::State::failed) {
            tune(channel);
        }
        return ap_.start(ap_ssid(), ap_pass(), channel_);
    }
    void ap_stop() noexcept {
        ap_.stop();
        std::ranges::fill(ap_pass_, '\0');
    }

    /// Joins `bss` as the station (Link::join) on its channel; the access point follows.
    bool join(const Bss& bss, const Pmk& pmk) noexcept {
        scanning_ = false;
        bssid_ = bss.bssid;
        tune(bss.channel);
        if (ap_.running() && ap_.channel() != channel_) {
            (void)ap_.start(ap_ssid(), ap_pass(), channel_);
        }
        return sta_.join(bss, pmk);
    }
    void leave() noexcept { sta_.leave(); }

    // ---- scan ----------------------------------------------------------------------------------
    /// Starts a scan. With `ssid`, the probe requests name it: an access point answers a probe for
    /// its SSID also when it hides it or ignores wildcard probes, and the answer comes at once
    /// instead of with the next beacon (the join of a known network).
    bool scan_start(std::string_view ssid = {}) noexcept {
        if (scanning_ || ssid.size() > max_ssid) {
            return scanning_;
        }
        receiver_on();
        std::ranges::fill(scan_ssid_, '\0');
        std::ranges::copy(ssid, scan_ssid_.begin());
        scan_ssid_length_ = static_cast<std::uint8_t>(ssid.size());
        table_.clear();
        home_ = channel_;
        scanning_ = true;
        scan_channel_ = 0;
        next_scan_step_ = clock_();
        ++stats_.scans;
        return true;
    }
    [[nodiscard]] bool scan_busy() const noexcept { return scanning_; }
    /// The last scan's networks, strongest first.
    [[nodiscard]] std::span<const Bss> scan_results() noexcept { return table_.sorted(); }

    // ---- NetService: the radio, both roles, the scan -------------------------------------------
    void service() noexcept {
        drain();
        if (scanning_ && static_cast<std::int32_t>(clock_() - next_scan_step_) >= 0) {
            step_scan();
        }
        sta_.service();
        ap_.service();
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        std::uint32_t at = 0;
        const auto earliest = [&](std::uint32_t t) {
            if (t != 0 && (at == 0 || static_cast<std::int32_t>(t - at) < 0)) {
                at = t;
            }
        };
        earliest(sta_.next_deadline());
        earliest(ap_.next_deadline());
        if (scanning_) {
            earliest(next_scan_step_ == 0 ? 1 : next_scan_step_);
        }
        return at;
    }

private:
    enum class Role : std::uint8_t { station, access_point };

    /// What each role sees as its radio.
    class View {
    public:
        View(Dual& d, Role role) noexcept : dual_(d), role_(role) {}
        bool transmit(std::span<const std::uint8_t> frame) noexcept { return dual_.radio_.transmit(frame); }
        template <class F>
        std::size_t receive(F&& f) {
            dual_.drain();
            Queue& q = dual_.queue(role_);
            std::size_t n = 0;
            const std::uint32_t now_us = dual_.clock_() * 1000u;
            while (q.count != 0) {
                const Slot& s = q.slots[q.head];
                q.head = (q.head + 1) % Config.queue_frames;
                --q.count;
                const std::span<const std::uint8_t> frame(s.bytes.data(), s.length);
                if constexpr (std::is_invocable_v<F, std::span<const std::uint8_t>, std::uint32_t>) {
                    f(frame, now_us - s.rx_us);  // its age
                } else {
                    f(frame);
                }
                ++n;
            }
            return n;
        }

        // power save of the station (PowerRadio), when the radio can
        bool set_receiver(bool on) noexcept
            requires PowerRadio<Radio>
        {
            if (on) {
                dual_.receiver_on();
                return true;
            }
            return dual_.receiver_off();
        }
        bool tx_idle() noexcept
            requires PowerRadio<Radio>
        {
            return dual_.radio_.tx_idle();
        }
        bool tx_acked() noexcept
            requires PowerRadio<Radio>
        {
            return dual_.radio_.tx_acked();
        }
        /// Not while the access point is open or a scan runs: they need the receiver.
        bool power_save_allowed() noexcept
            requires PowerRadio<Radio>
        {
            return !dual_.ap_.running() && !dual_.scanning_;
        }

    private:
        Dual& dual_;
        Role role_;
    };

    struct Slot {
        std::array<std::uint8_t, max_frame> bytes;
        std::uint16_t length = 0;
        std::uint32_t rx_us = 0;  ///< when it was received: clock (ms) x 1000 less its age
    };
    struct Queue {
        std::array<Slot, Config.queue_frames> slots;
        std::size_t head = 0;
        std::size_t count = 0;
    };
    Queue& queue(Role r) noexcept { return r == Role::station ? sta_queue_ : ap_queue_; }

    [[nodiscard]] std::string_view ap_ssid() const noexcept { return ap_ssid_.data(); }
    [[nodiscard]] std::string_view ap_pass() const noexcept { return ap_pass_.data(); }

    void receiver_on() noexcept {
        if constexpr (PowerRadio<Radio>) {
            if (receiver_off_) {
                (void)radio_.set_receiver(true);
                receiver_off_ = false;
            }
        }
    }
    bool receiver_off() noexcept {
        if constexpr (PowerRadio<Radio>) {
            if (!receiver_off_ && !ap_.running() && !scanning_) {
                receiver_off_ = radio_.set_receiver(false);
            }
        }
        return receiver_off_;
    }

    void tune(std::uint8_t ch) noexcept {
        receiver_on();
        if (ch != 0 && ch != channel_ && radio_.set_channel(ch)) {
            channel_ = ch;
        }
    }

    void step_scan() noexcept {
        if (scan_channel_ == Config.channels) {
            scanning_ = false;
            tune(home_);
            return;
        }
        ++scan_channel_;
        if (radio_.set_channel(scan_channel_)) {
            channel_ = scan_channel_;
            std::array<std::uint8_t, 96> probe{};
            for (std::uint8_t i = 0; i < Config.scan_probes; ++i) {
                const std::size_t n = build_probe_request(
                    probe, sta_mac_, std::string_view(scan_ssid_.data(), scan_ssid_length_), sequence_++);
                (void)radio_.transmit(std::span<const std::uint8_t>(probe.data(), n));
            }
        }
        next_scan_step_ = clock_() + Config.scan_dwell_ms;
    }

    void drain() noexcept {
        radio_.receive(
            [this](std::span<const std::uint8_t> f, std::int8_t rssi, std::uint32_t age_us = 0) { sort(f, rssi, age_us); });
    }

    void sort(std::span<const std::uint8_t> f, std::int8_t rssi, std::uint32_t age_us) noexcept {
        if (f.size() < 16 || (f[0] & 0x0C) == 0x04) {  // too short, or a control frame
            return;
        }
        const bool management = (f[0] & 0x0C) == 0x00;
        // address 2 (transmitter) and 3 (BSSID): only the station's own network reaches it
        const auto at = [&](std::size_t offset, const MacAddress& a) {
            return std::equal(a.begin(), a.end(), f.begin() + static_cast<std::ptrdiff_t>(offset));
        };
        if (management && (f[0] == subtype::beacon || f[0] == subtype::probe_response)) {
            (void)table_.add(f, rssi, channel_);
            if (at(16, bssid_)) {
                push(Role::station, f, age_us);
            }
            return;
        }
        if (management && f[0] == subtype::probe_request) {
            push(Role::access_point, f, age_us);
            return;
        }
        if (at(4, ap_mac_)) {
            push(Role::access_point, f, age_us);
        } else if (at(4, sta_mac_)) {
            push(Role::station, f, age_us);
        } else if ((f[4] & 1) != 0) {  // group address
            if (management ? at(16, bssid_) : (f[1] & 0x02) != 0 && at(10, bssid_)) {
                push(Role::station, f, age_us);  // from the station's network
            } else if (at(16, ap_mac_)) {
                push(Role::access_point, f, age_us);
            } else {
                ++stats_.foreign;
            }
        } else {
            ++stats_.foreign;
        }
    }

    void push(Role r, std::span<const std::uint8_t> f, std::uint32_t age_us) noexcept {
        if (f.size() > max_frame) {
            ++stats_.too_large;
            return;
        }
        if (r == Role::station ? sta_.state() == Sta::State::idle : !ap_.running()) {
            return;
        }
        Queue& q = queue(r);
        if (q.count == Config.queue_frames) {
            ++stats_.queue_full;
            return;
        }
        Slot& s = q.slots[(q.head + q.count) % Config.queue_frames];
        std::ranges::copy(f, s.bytes.begin());
        s.length = static_cast<std::uint16_t>(f.size());
        s.rx_us = clock_() * 1000u - age_us;
        ++q.count;
        ++(r == Role::station ? stats_.to_station : stats_.to_access_point);
    }

    Radio& radio_;
    MacAddress sta_mac_;
    MacAddress ap_mac_;
    MacAddress bssid_{};  ///< the station's network
    Clock clock_;
    View sta_view_{*this, Role::station};
    View ap_view_{*this, Role::access_point};
    Queue sta_queue_{};
    Queue ap_queue_{};
    Sta sta_;
    Ap ap_;
    ScanTable<Config.scan_entries> table_;
    std::array<char, 33> ap_ssid_{};
    std::array<char, 64> ap_pass_{};
    std::uint8_t channel_ = 0;
    std::uint8_t home_ = 0;
    std::array<char, max_ssid + 1> scan_ssid_{};
    std::uint8_t scan_ssid_length_ = 0;
    std::uint8_t scan_channel_ = 0;
    bool scanning_ = false;
    bool receiver_off_ = false;  ///< the station's power save switched it off
    std::uint32_t next_scan_step_ = 0;
    std::uint16_t sequence_ = 0;
    Stats stats_{};
};

}  // namespace rtos::wifi
