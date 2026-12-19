// SPDX-License-Identifier: MIT
//
// Station power save (include/rtos/wifi/power_save.hpp, link.hpp) against a scripted access point
// that does what IEEE Std 802.11-2020 11.2.3 asks of an AP: it tracks the station's Power
// Management bit, buffers its unicast frames while it dozes and announces them in the TIM, hands
// one out per PS-Poll (More Data while more are left), buffers group frames until the next DTIM
// beacon and sends them behind it. Time runs in 1 ms steps; the station's radio hears only what
// is sent while its receiver is on.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <span>
#include <vector>

#include "rtos/net/driver.hpp"
#include "rtos/net/packet.hpp"
#include "rtos/wifi/link.hpp"
#include "rtos/wifi/power_save.hpp"

namespace {

namespace w = rtos::wifi;
namespace net = rtos::net;
using Bytes = std::vector<std::uint8_t>;

constexpr w::MacAddress sta{0x02, 0x00, 0x00, 0x00, 0x53, 0x01};
constexpr w::MacAddress bssid{0x02, 0x00, 0x00, 0x00, 0xA0, 0x01};
constexpr w::MacAddress host{0x0A, 0, 0, 0, 0, 0x07};
constexpr std::uint16_t aid = 1;

std::uint32_t now_ms = 1000;
std::uint32_t clock_ms() noexcept { return now_ms; }
void fill_random(std::span<std::uint8_t> out) noexcept { std::ranges::fill(out, std::uint8_t{0x5A}); }

void put(Bytes& f, const w::MacAddress& a) { f.insert(f.end(), a.begin(), a.end()); }

// ---- frame helpers --------------------------------------------------------------------------------

TEST(WifiPowerSaveFrames, NullPsPollAndTim) {
    std::array<std::uint8_t, 24> n{};
    ASSERT_EQ(w::build_null_data(n, sta, bssid, true, 5), 24u);
    EXPECT_EQ(n[0], 0x48);  // data, subtype 4 (Null)
    EXPECT_EQ(n[1], 0x11);  // ToDS, PM
    EXPECT_TRUE(std::equal(bssid.begin(), bssid.end(), n.begin() + 4));
    EXPECT_TRUE(std::equal(sta.begin(), sta.end(), n.begin() + 10));
    ASSERT_EQ(w::build_null_data(n, sta, bssid, false, 6), 24u);
    EXPECT_EQ(n[1], 0x01);

    std::array<std::uint8_t, 16> p{};
    ASSERT_EQ(w::build_ps_poll(p, sta, bssid, 0x123), 16u);
    EXPECT_EQ(p[0], 0xA4);  // control, subtype 10
    EXPECT_EQ(p[1], 0x10);  // PM
    EXPECT_EQ(p[2] | p[3] << 8, 0xC123);  // AID with bits 15, 14
    EXPECT_TRUE(std::equal(bssid.begin(), bssid.end(), p.begin() + 4));
    EXPECT_TRUE(std::equal(sta.begin(), sta.end(), p.begin() + 10));

    // a beacon: timestamp 0x0102030405060708, interval 100 TU, TIM: count 1, period 3, group bit,
    // offset 2 (octets 2..3: AIDs 16..31), AID 17 and 30 set
    Bytes b{0x80, 0, 0, 0};
    put(b, w::broadcast);
    put(b, bssid);
    put(b, bssid);
    b.insert(b.end(), {0, 0, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 100, 0, 0x01, 0x04});
    b.insert(b.end(), {0, 3, 'a', 'b', 'c', 5, 5, 1, 3, 0x03, 0x02, 0x40});
    const auto t = w::parse_beacon_timing(b);
    ASSERT_TRUE(t && t->tim);
    EXPECT_EQ(t->timestamp_us, 0x0102030405060708u);
    EXPECT_EQ(t->beacon_interval_tu, 100);
    EXPECT_EQ(t->tim->dtim_count, 1);
    EXPECT_EQ(t->tim->dtim_period, 3);
    EXPECT_TRUE(t->tim->group);
    EXPECT_EQ(t->tim->offset, 2);
    EXPECT_TRUE(t->tim->has(17));
    EXPECT_TRUE(t->tim->has(30));
    EXPECT_FALSE(t->tim->has(16));
    EXPECT_FALSE(t->tim->has(1));   // below the partial bitmap
    EXPECT_FALSE(t->tim->has(40));  // beyond it
    EXPECT_FALSE(t->tim->has(0));
    EXPECT_FALSE(w::parse_beacon_timing(std::span<const std::uint8_t>(b).first(30)));
}

TEST(WifiPowerSaveFrames, BeaconClock) {
    w::BeaconClock c;
    constexpr std::uint32_t bi = 100 * 1024;
    // a beacon 700 us after its TBTT at TSF 50 x bi, received at station time 1'000'000 (+ the
    // 700 us): DTIM count 2 of period 3
    c.on_beacon(1'000'700, 50ull * bi + 700, 100, 2, 3);
    ASSERT_TRUE(c.valid());
    EXPECT_EQ(c.next(1'000'000, false), 1'000'000u);
    EXPECT_EQ(c.next(1'000'001, false), 1'000'000u + bi);
    EXPECT_EQ(c.next(1'000'001, true), 1'000'000u + 2 * bi);  // the DTIM: count 2 -> two beacons on
    EXPECT_TRUE(c.is_dtim(1'000'000u + 2 * bi));
    EXPECT_FALSE(c.is_dtim(1'000'000u + 3 * bi));
    EXPECT_TRUE(c.is_dtim(1'000'000u + 5 * bi));
    EXPECT_EQ(c.next(1'000'000u - 3 * bi, true), 1'000'000u - bi);  // backwards as well
    // a late beacon moves the TBTT only a little, an early one at once
    c.on_beacon(1'000'000 + bi + 3200, 51ull * bi, 100, 1, 3);
    EXPECT_EQ(c.next(1'000'001, false), 1'000'000u + 200);
    c.on_beacon(1'000'000 + 2 * bi - 100, 52ull * bi, 100, 0, 3);
    EXPECT_EQ(c.next(1'000'001, false), 1'000'000u + bi - 100);
    EXPECT_EQ(c.resyncs(), 0u);
    // the AP restarted: another phase, the clock starts over
    c.on_beacon(1'000'000 + 3 * bi + 40'000, 7ull * bi, 100, 0, 3);
    EXPECT_EQ(c.resyncs(), 1u);
    EXPECT_EQ(c.next(1'000'000 + 3 * bi, true), 1'000'000u + 3 * bi + 40'000);
    // across the 32-bit wrap of the station clock
    w::BeaconClock d;
    d.on_beacon(0xFFFF'FF00u, 10ull * bi, 100, 0, 1);
    EXPECT_EQ(d.next(0xFFFF'FF01u, true), 0xFFFF'FF00u + bi);
}

// ---- a station radio that can sleep, and the AP ---------------------------------------------------

struct SleepyRadio {
    std::vector<Bytes> sent;
    std::deque<Bytes> inbox;
    bool on = true;
    bool refuse_off = false;
    std::uint32_t switched_off = 0;
    std::uint32_t off_ms = 0;  ///< counted by the test loop
    bool transmit(std::span<const std::uint8_t> f) {
        EXPECT_TRUE(on) << "transmit with the receiver off";
        sent.emplace_back(f.begin(), f.end());
        last.assign(f.begin(), f.end());
        return true;
    }
    template <class F>
    std::size_t receive(F&& f) {
        std::size_t n = 0;
        while (!inbox.empty()) {
            const Bytes frame = std::move(inbox.front());
            inbox.pop_front();
            f(std::span<const std::uint8_t>(frame), std::uint32_t{0});
            ++n;
        }
        return n;
    }
    bool set_receiver(bool r) {
        if (!r && refuse_off) {
            return false;
        }
        if (!r && on) {
            ++switched_off;
        }
        on = r;
        return true;
    }
    bool tx_idle() { return true; }
    /// The AP gets every frame; with lose_pm1_acks the station never sees the ACK of a Null frame
    /// with PM 1 (the AP's ACK lost on the air).
    bool lose_pm1_acks = false;
    Bytes last;  ///< the last frame sent
    bool tx_acked() {
        return !(lose_pm1_acks && last.size() > 1 && last[0] == 0x48 && (last[1] & w::fc_power_management) != 0);
    }
};
static_assert(w::PowerRadio<SleepyRadio> && w::ReceivingRadio<SleepyRadio>);

/// An open AP with power save buffering (11.2.3.2..11.2.3.7), beacon interval 100 TU.
struct PsAp {
    SleepyRadio* station = nullptr;
    std::uint8_t dtim_period = 3;
    std::int64_t tsf_offset_us = 123'456;  // the AP's TSF against the station's clock
    std::uint32_t jitter_us = 0;           // beacons go out this late
    bool beaconing = true;
    bool answer_ps_poll = true;
    bool ps = false;  // the station's PM as the AP knows it
    bool associated = false;
    std::deque<Bytes> unicast;  // buffered for the station
    std::deque<Bytes> group;    // buffered until the next DTIM
    std::uint64_t beacons = 0;
    std::uint32_t lost = 0;      // frames (not beacons) sent while the station's receiver was off
    std::uint32_t delivered = 0;
    std::uint16_t listen_interval = 0;
    std::uint32_t ps_polls = 0;
    std::uint16_t sequence = 0;
    std::uint64_t last_tsf = 0;
    std::uint32_t deauth_at = 0;  ///< a forgotten station's frame is answered then (class 3 error)

    static constexpr std::uint64_t bi = 100 * 1024;
    [[nodiscard]] std::uint64_t tsf() const { return static_cast<std::uint64_t>(std::int64_t{now_ms} * 1000 + tsf_offset_us); }

    void air(Bytes f) {
        const bool beacon_frame = f[0] == w::subtype::beacon;
        if (station->on) {
            station->inbox.push_back(std::move(f));
            ++delivered;
        } else if (!beacon_frame) {
            ++lost;  // a frame the station should have had
        }
    }
    Bytes management(std::uint8_t subtype, std::initializer_list<std::uint8_t> body) {
        Bytes f{subtype, 0, 0, 0};
        put(f, sta);
        put(f, bssid);
        put(f, bssid);
        f.insert(f.end(), {static_cast<std::uint8_t>(sequence << 4), static_cast<std::uint8_t>(sequence >> 4)});
        ++sequence;
        f.insert(f.end(), body);
        return f;
    }
    static Bytes data(const w::MacAddress& to, std::uint8_t payload) {
        Bytes f{0x08, 0x02, 0, 0};
        put(f, to);
        put(f, bssid);
        put(f, host);
        f.insert(f.end(), {0x20, 0x00});
        f.insert(f.end(), w::llc_snap.begin(), w::llc_snap.end());
        f.insert(f.end(), {0x08, 0x00, payload});
        return f;
    }
    /// A frame from the network to the station (unicast) or to everyone.
    void deliver_unicast(std::uint8_t payload) {
        if (ps) {
            unicast.push_back(data(sta, payload));
        } else {
            air(data(sta, payload));
        }
    }
    void deliver_group(std::uint8_t payload) {
        if (ps) {
            group.push_back(data(w::broadcast, payload));
        } else {
            air(data(w::broadcast, payload));
        }
    }
    void send_buffered_unicast() {
        Bytes f = std::move(unicast.front());
        unicast.pop_front();
        if (!unicast.empty()) {
            f[1] |= w::fc_more_data;
        }
        air(std::move(f));
    }

    /// One millisecond: the station's frames, then a beacon if a TBTT passed.
    void step() {
        for (const Bytes& f : station->sent) {
            on_frame(f);
        }
        station->sent.clear();
        if (deauth_at != 0 && now_ms >= deauth_at) {
            deauth_at = 0;
            air(management(0xC0, {7, 0}));
        }
        const std::uint64_t t = tsf();
        if (beaconing && last_tsf != 0 && t / bi != last_tsf / bi) {
            beacon(t / bi);
        }
        last_tsf = t;
    }
    void on_frame(const Bytes& f) {
        if (f[0] == w::subtype::authentication) {
            air(management(0xB0, {0, 0, 2, 0, 0, 0}));
        } else if (f[0] == w::subtype::association_request) {
            listen_interval = static_cast<std::uint16_t>(f[26] | f[27] << 8);
            associated = true;
            air(management(0x10, {0x21, 0x04, 0, 0, aid, 0xC0}));
        } else if (f[0] == 0xA4) {  // PS-Poll
            ++ps_polls;
            EXPECT_EQ((f[2] | f[3] << 8) & 0x3FFF, aid);
            if (answer_ps_poll && !unicast.empty()) {
                send_buffered_unicast();
            }
        } else if ((f[0] & 0x0C) == 0x08 && !associated) {
            deauth_at = now_ms + 3;
        } else if ((f[0] & 0x0C) == 0x08) {  // data: PM bit
            ps = (f[1] & w::fc_power_management) != 0;
            if (!ps) {
                while (!unicast.empty()) send_buffered_unicast();
            }
        }
    }
    void beacon(std::uint64_t index) {
        ++beacons;
        const auto count = static_cast<std::uint8_t>((dtim_period - index % dtim_period) % dtim_period);
        const std::uint64_t timestamp = index * bi + jitter_us;
        Bytes b{0x80, 0, 0, 0};
        put(b, w::broadcast);
        put(b, bssid);
        put(b, bssid);
        b.insert(b.end(), {0, 0});
        for (int i = 0; i < 8; ++i) b.push_back(static_cast<std::uint8_t>(timestamp >> (8 * i)));
        b.insert(b.end(), {100, 0, 0x01, 0x04, 0, 2, 'p', 's'});
        const bool group_now = count == 0 && !group.empty();
        b.insert(b.end(), {5, 4, count, dtim_period, static_cast<std::uint8_t>(group_now ? 1 : 0),
                           static_cast<std::uint8_t>(unicast.empty() ? 0 : 1u << aid)});
        air(std::move(b));
        if (group_now) {
            while (!group.empty()) {
                Bytes f = std::move(group.front());
                group.pop_front();
                if (!group.empty()) f[1] |= w::fc_more_data;
                air(std::move(f));
            }
        }
    }
};

using Pool = net::PacketPool<16>;
constexpr w::PowerSaveConfig min_modem{.mode = w::PowerSave::min_modem, .listen_interval = 3, .awake_ms = 100,
                                       .wake_lead_ms = 3, .beacon_wait_ms = 10, .ps_poll = true};

template <w::PowerSaveConfig Ps>
struct Bench {
    using Link = w::Link<SleepyRadio, Pool, 8, Ps>;
    static_assert(Link::power_save && net::NetDriver<Link>);

    SleepyRadio radio;
    Pool pool;
    Link link{radio, pool, sta, clock_ms, fill_random};
    PsAp ap;
    std::vector<Bytes> received;  // Ethernet frames for the stack

    Bench() {
        now_ms = 1000;
        ap.station = &radio;
    }
    void step() {
        ap.step();
        link.service();
        while (net::PacketRef p = link.receive()) {
            const auto* d = reinterpret_cast<const std::uint8_t*>(p->data());
            received.emplace_back(d, d + p->size());
        }
        ap.step();  // the station's answers within the same millisecond
        if (!radio.on) ++radio.off_ms;
        ++now_ms;
    }
    void run(std::uint32_t ms) {
        for (std::uint32_t i = 0; i < ms; ++i) step();
    }
    void connect() {
        w::Bss bss{};
        bss.bssid = bssid;
        bss.ssid = {'p', 's'};
        bss.ssid_length = 2;
        bss.security = w::Security::open;
        ASSERT_TRUE(link.join(bss, w::Pmk{}));
        run(5);
        ASSERT_TRUE(link.link_up());
    }
    bool send(std::uint8_t payload) {
        net::PacketRef p = pool.allocate(0);
        Bytes e(host.begin(), host.end());
        e.insert(e.end(), sta.begin(), sta.end());
        e.insert(e.end(), {0x08, 0x00, payload});
        p->append(std::as_bytes(std::span<const std::uint8_t>(e)));
        return link.transmit(std::move(p));
    }
};

// ---- the station's power save ---------------------------------------------------------------------

TEST(WifiPowerSave, SleepsBetweenDtimBeacons) {
    Bench<min_modem> b;
    b.connect();
    EXPECT_EQ(b.ap.listen_interval, 10);  // min_modem: the default
    b.run(2500);  // startup_awake_ms, then the Null frame with PM 1
    EXPECT_TRUE(b.ap.ps);
    const auto sleeps = b.link.power_stats().sleeps;
    const std::uint32_t off_before = b.radio.off_ms;
    b.run(6144);  // 60 beacons, 20 DTIMs
    const auto& s = b.link.power_stats();
    EXPECT_GE(s.sleeps - sleeps, 19u);
    EXPECT_LE(s.sleeps - sleeps, 21u);
    EXPECT_EQ(s.missed, 0u);
    EXPECT_EQ(s.null_failures, 0u);
    EXPECT_EQ(b.link.beacon_clock().dtim_period(), 3);
    // awake a few ms per DTIM (lead, the ms grid, the beacon): over 90 % off
    EXPECT_GT(b.radio.off_ms - off_before, 6144u * 90 / 100);
    EXPECT_TRUE(b.link.link_up());
}

TEST(WifiPowerSave, BufferedUnicastComesWithPsPolls) {
    Bench<min_modem> b;
    b.connect();
    b.run(3000);
    ASSERT_TRUE(b.ap.ps);
    ASSERT_FALSE(b.radio.on);
    b.ap.deliver_unicast(1);
    b.ap.deliver_unicast(2);
    b.ap.deliver_unicast(3);
    EXPECT_EQ(b.ap.unicast.size(), 3u);
    b.run(320);  // at most one DTIM interval (307 ms) and the polls
    EXPECT_TRUE(b.ap.unicast.empty());
    EXPECT_EQ(b.ap.ps_polls, 3u);  // one per frame: More Data on the first two
    ASSERT_EQ(b.received.size(), 3u);
    EXPECT_EQ(b.received[2].back(), 3);
    EXPECT_EQ(b.link.power_stats().polled_frames, 3u);
    EXPECT_TRUE(b.ap.ps);  // PS-Poll keeps PM 1
    b.run(400);
    EXPECT_EQ(b.ap.lost, 0u);
    EXPECT_FALSE(b.radio.on);  // asleep again
}

TEST(WifiPowerSave, GroupFramesAfterTheDtim) {
    Bench<min_modem> b;
    b.connect();
    b.run(3000);
    ASSERT_TRUE(b.ap.ps);
    b.ap.deliver_group(7);
    b.ap.deliver_group(8);
    b.run(320);
    ASSERT_EQ(b.received.size(), 2u);
    EXPECT_EQ(b.received[1].back(), 8);
    EXPECT_GE(b.link.power_stats().group_waits, 1u);
    EXPECT_EQ(b.ap.lost, 0u);
}

TEST(WifiPowerSave, SendingWakesTheStation) {
    Bench<min_modem> b;
    b.connect();
    b.run(3000);
    ASSERT_FALSE(b.radio.on);
    ASSERT_TRUE(b.send(0x42));
    EXPECT_TRUE(b.radio.on);  // before the frame went out
    b.ap.step();
    EXPECT_FALSE(b.ap.ps);    // the data frame had PM 0
    // the answer comes at once, not with the next beacon
    b.ap.deliver_unicast(9);
    b.step();
    ASSERT_EQ(b.received.size(), 1u);
    EXPECT_EQ(b.link.power_stats().tx_wakes, 1u);
    b.run(90);
    EXPECT_TRUE(b.radio.on);  // awake_ms after the last frame received
    b.run(400);
    EXPECT_TRUE(b.ap.ps);     // then PM 1 again
    EXPECT_FALSE(b.radio.on);
    EXPECT_EQ(b.ap.lost, 0u);
}

TEST(WifiPowerSave, MissedBeaconsAndResync) {
    Bench<min_modem> b;
    b.connect();
    b.run(3000);
    ASSERT_TRUE(b.ap.ps);
    // the AP falls silent for 2 s: every wake-up misses; after resync_after the receiver stays on
    b.ap.beaconing = false;
    b.run(2000);
    EXPECT_GE(b.link.power_stats().missed, 4u);
    EXPECT_EQ(b.link.power_stats().resyncs, 1u);
    EXPECT_TRUE(b.radio.on);
    // it beacons again with another phase (restarted): the station learns it and sleeps again
    b.ap.tsf_offset_us += 37'000;
    b.ap.last_tsf = 0;
    b.ap.beaconing = true;
    const auto missed = b.link.power_stats().missed;
    b.run(2000);
    EXPECT_FALSE(b.radio.on);
    b.ap.deliver_unicast(5);
    b.run(1000);
    ASSERT_EQ(b.received.size(), 1u);
    EXPECT_LE(b.link.power_stats().missed - missed, 1u);
    EXPECT_EQ(b.ap.lost, 0u);
}

TEST(WifiPowerSave, LateBeaconsAreStillHeard) {
    Bench<min_modem> b;
    b.ap.jitter_us = 4'000;  // every beacon 4 ms late (a busy medium)
    b.connect();
    b.run(3000);
    const auto before = b.link.power_stats();
    b.run(3072);
    EXPECT_EQ(b.link.power_stats().missed, before.missed);
    EXPECT_GE(b.link.power_stats().beacons - before.beacons, 9u);
}

constexpr w::PowerSaveConfig max_modem{.mode = w::PowerSave::max_modem, .listen_interval = 3, .awake_ms = 100,
                                       .wake_lead_ms = 3, .beacon_wait_ms = 10, .ps_poll = true};

TEST(WifiPowerSave, MaxModemListensEveryListenInterval) {
    Bench<max_modem> b;
    b.ap.dtim_period = 1;
    b.connect();
    EXPECT_EQ(b.ap.listen_interval, 3);  // announced in the association request
    b.run(3000);
    const auto before = b.link.power_stats();
    b.run(3072);  // 30 beacons: 10 wake-ups
    const auto& s = b.link.power_stats();
    EXPECT_GE(s.beacons - before.beacons, 9u);
    EXPECT_LE(s.beacons - before.beacons, 11u);
    EXPECT_EQ(s.missed, 0u);
}

TEST(WifiPowerSave, MaxModemKeepsToDtimsThatFit) {
    Bench<max_modem> b;
    b.ap.dtim_period = 2;  // listen interval 3: every second beacon (the DTIMs), no group frame lost
    b.connect();
    b.run(3000);
    const auto before = b.link.power_stats();
    b.ap.deliver_group(1);
    b.run(2048);  // 20 beacons, 10 DTIMs
    EXPECT_EQ(b.link.power_stats().beacons - before.beacons, 10u);
    ASSERT_EQ(b.received.size(), 1u);
}

constexpr w::PowerSaveConfig null_wake{.mode = w::PowerSave::min_modem, .listen_interval = 3, .awake_ms = 100,
                                       .wake_lead_ms = 3, .beacon_wait_ms = 10, .ps_poll = false};

TEST(WifiPowerSave, NullFrameInsteadOfPsPoll) {
    Bench<null_wake> b;
    b.connect();
    b.run(3000);
    b.ap.deliver_unicast(1);
    b.ap.deliver_unicast(2);
    b.run(320);
    EXPECT_EQ(b.ap.ps_polls, 0u);
    ASSERT_EQ(b.received.size(), 2u);
    b.run(500);
    EXPECT_TRUE(b.ap.ps);
    EXPECT_FALSE(b.radio.on);
}

TEST(WifiPowerSave, UnansweredPsPollFallsBackToNull) {
    Bench<min_modem> b;
    b.connect();
    b.run(3000);
    b.ap.answer_ps_poll = false;
    b.ap.deliver_unicast(1);
    b.run(320 + 3 * 20);
    EXPECT_EQ(b.ap.ps_polls, 3u);  // poll_tries
    ASSERT_EQ(b.received.size(), 1u);  // the Null frame with PM 0 got it
    EXPECT_EQ(b.ap.lost, 0u);
}

TEST(WifiPowerSave, RefusedSleepKeepsWorking) {
    Bench<min_modem> b;
    b.radio.refuse_off = true;  // another user of the radio (an open access point, a scan)
    b.connect();
    b.run(3000);
    EXPECT_TRUE(b.radio.on);
    b.ap.deliver_unicast(4);
    b.run(320);
    ASSERT_EQ(b.received.size(), 1u);
}

// The combination: a Null frame with PM 1 reaches the AP (it buffers from then on), its ACK is lost
// (the station stays awake and does not read the TIM), and the station keeps sending Null frames
// with PM 1 whose ACKs get lost as well. Without the fix the AP's frames for the station stayed
// buffered for as long as that lasted (board, 2026-12-17: 310 unacknowledged Null frames in 20
// minutes, OPC UA sessions dropped, HTTPS 3.7 s instead of 0.3 s).
TEST(WifiPowerSave, LostAckOfNullFrameDoesNotStrandFrames) {
    Bench<min_modem> b;
    b.connect();
    b.radio.lose_pm1_acks = true;
    b.run(3000);
    b.ap.deliver_unicast(7);
    b.run(400);  // a DTIM beacon at the latest
    ASSERT_EQ(b.received.size(), 1u);
    EXPECT_EQ(b.received[0].back(), 7);
    EXPECT_GT(b.link.power_stats().null_failures, 0u);
    EXPECT_EQ(b.ap.lost, 0u);
}

// The AP's own state check: if it still holds frames for a station that believes itself awake,
// the TIM tells the station so, and a Null frame with PM 0 gets them.
TEST(WifiPowerSave, TimWhileAwakeWakesTheAp) {
    Bench<min_modem> b;
    b.connect();
    b.run(3000);
    ASSERT_FALSE(b.radio.on);
    ASSERT_TRUE(b.send(1));  // awake, PM 0
    b.run(5);
    b.ap.ps = true;          // as if a later frame with PM 1 had reached the AP unnoticed
    b.ap.deliver_unicast(5);
    b.run(350);
    ASSERT_EQ(b.received.size(), 1u);
    EXPECT_GE(b.link.power_stats().pm_mismatches + b.link.power_stats().polled_frames, 1u);
}

TEST(WifiPowerSave, KeepAliveWhileAsleep) {
    Bench<min_modem> b;
    b.connect();
    b.run(3000);
    const std::size_t before = b.link.power_stats().keepalives;
    b.run(25'000);
    EXPECT_GE(b.link.power_stats().keepalives - before, 2u);  // every 10 s without sending
    EXPECT_TRUE(b.ap.ps);
    EXPECT_FALSE(b.radio.on);
}

// ---- link loss --------------------------------------------------------------------------------------

TEST(WifiLinkLoss, SilentApTimesOut) {
    Bench<min_modem> b;
    using Link = decltype(b)::Link;
    b.connect();
    b.run(3000);
    b.ap.beaconing = false;
    b.run(5500);
    EXPECT_TRUE(b.link.link_up());  // an AP may be away for a while (a channel scan, interference)
    b.run(1000);
    EXPECT_EQ(b.link.state(), Link::State::failed);
    EXPECT_EQ(b.link.loss_reason(), Link::Loss::beacon_timeout);
    EXPECT_EQ(b.link.stats().losses, 1u);
    EXPECT_TRUE(b.radio.on);  // ready to scan and join
    // it comes back: a new join works, the old loss is forgotten
    b.ap.beaconing = true;
    b.ap.last_tsf = 0;
    b.connect();
    EXPECT_EQ(b.link.loss_reason(), Link::Loss::none);
    b.run(10'000);
    EXPECT_TRUE(b.link.link_up());
}

constexpr w::PowerSaveConfig always_on{.mode = w::PowerSave::none};

TEST(WifiLinkLoss, SilentApTimesOutWithoutPowerSave) {
    SleepyRadio radio;
    Pool pool;
    now_ms = 1000;
    PsAp ap;
    ap.station = &radio;
    w::Link<SleepyRadio, Pool, 8, always_on> link{radio, pool, sta, clock_ms, fill_random};
    const auto run = [&](std::uint32_t ms) {
        for (std::uint32_t i = 0; i < ms; ++i) {
            ap.step();
            link.service();
            ++now_ms;
        }
    };
    w::Bss bss{};
    bss.bssid = bssid;
    bss.security = w::Security::open;
    ASSERT_TRUE(link.join(bss, w::Pmk{}));
    run(10'000);
    ASSERT_TRUE(link.link_up());
    EXPECT_GE(link.stats().beacons, 95u);
    EXPECT_EQ(link.stats().beacon_gaps, 0u);
    ap.beaconing = false;
    run(500);
    ap.beaconing = true;
    run(500);
    EXPECT_GE(link.stats().beacon_gaps, 4u);
    EXPECT_LE(link.stats().beacon_gaps, 5u);
    ap.beaconing = false;
    const std::uint32_t deadline = link.next_deadline();  // the runtime wakes for the timeout
    EXPECT_GT(deadline, now_ms);
    EXPECT_LE(deadline, now_ms + 6000);
    run(6100);
    EXPECT_FALSE(link.link_up());
    EXPECT_EQ(link.loss_reason(), decltype(link)::Loss::beacon_timeout);
}

// The combination: the AP restarts within the beacon timeout, beacons with the same BSSID, SSID and
// channel as before, and the station sleeps between the beacons without sending. The AP has
// forgotten the station, but its beacons alone kept the link up: board against hostapd,
// 2026-12-18, "connected" for at least 55 s, no ping answered until a reset.
TEST(WifiLinkLoss, RestartedApIsNoticedByItsTsf) {
    Bench<min_modem> b;
    using Link = decltype(b)::Link;
    b.connect();
    b.run(5000);
    ASSERT_FALSE(b.radio.on);
    b.ap.beaconing = false;
    b.run(2000);
    b.ap.associated = false;
    b.ap.ps = false;
    b.ap.tsf_offset_us = -std::int64_t{now_ms} * 1000 + 5'000;  // the TSF starts at 0 again
    b.ap.last_tsf = 0;
    b.ap.beaconing = true;
    b.run(400);
    EXPECT_EQ(b.link.state(), Link::State::failed);
    EXPECT_EQ(b.link.loss_reason(), Link::Loss::bss_restarted);
}

// The combination: the AP drops the station while it sleeps (the deauthentication is not heard) and
// keeps its TSF, and the station only sends keep-alives. The AP answers those with a
// deauthentication (class 3 error) a few ms after the ACK, when the receiver was off again.
TEST(WifiLinkLoss, DeauthenticationAfterAKeepAliveIsHeard) {
    Bench<min_modem> b;
    using Link = decltype(b)::Link;
    b.connect();
    b.run(3000);
    ASSERT_FALSE(b.radio.on);
    b.ap.associated = false;
    b.run(12'000);
    EXPECT_EQ(b.link.state(), Link::State::failed);
    EXPECT_EQ(b.link.loss_reason(), Link::Loss::ended_by_bss);
    EXPECT_EQ(b.link.station().status(), 7);
}

TEST(WifiLinkLoss, NoAcknowledgementsForTheTimeout) {
    Bench<min_modem> b;
    using Link = decltype(b)::Link;
    b.connect();
    b.radio.lose_pm1_acks = true;
    b.run(7000);  // awake for the first 2 s
    EXPECT_TRUE(b.link.link_up());
    b.run(2000);
    EXPECT_EQ(b.link.loss_reason(), Link::Loss::unacknowledged);
    EXPECT_FALSE(b.link.link_up());
}

}  // namespace
