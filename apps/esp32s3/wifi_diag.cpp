// SPDX-License-Identifier: MIT
//
// ESP32-S3 Wi-Fi reception diagnosis on the own data path (no Espressif Wi-Fi libraries above the
// PHY): what the radio receives, how well, and how well it is heard. Board firmware; it needs no
// credentials - it only listens and sends probe requests.
//
//   1. Survey: every channel 1..13 for `survey_dwell_ms` (two wildcard probe requests at the
//      start). Per channel: frames delivered and dropped (RX state of the MAC), management / control
//      / data, noise floor, rates. Then every network heard: channel, security, RSSI min/avg/max,
//      beacons received against the beacons its interval promises (reception rate), probe
//      responses.
//   2. Focus on one network (RTOS_WIFI_DIAG_SSID if given and heard, else the strongest) on its
//      channel, `focus_rounds` rounds of `focus_ms`: beacon reception rate, gaps in the beacons'
//      sequence numbers, RSSI and noise histogram, RX errors by state; then `probes` unicast probe
//      requests to its BSSID: the MAC's TX result (acknowledged, retries, lost) and the probe
//      responses that came back - both directions of the link.
//
// Output: plain text on UART0, ends with "DIAG DONE".
#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/rng.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/esp32s3/wifi/datapath.hpp"
#include "rtos/port/esp32s3/wifi/mac_init.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"
#include "rtos/wifi/frame.hpp"

#ifndef RTOS_WIFI_DIAG_LIBPHY
#define RTOS_WIFI_DIAG_LIBPHY 0
#endif
#ifndef RTOS_WIFI_DIAG_SSID
#define RTOS_WIFI_DIAG_SSID ""
#endif

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;
namespace w = rtos::wifi;

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 12;
};
using Kernel = rtos::Kernel<rtos::port::xtensa::XtensaPort, Config>;

struct WifiConfig {
    static constexpr std::size_t heap_bytes = 0;
    static constexpr std::uint8_t base_priority = 4;
    static constexpr std::uint8_t lowest_priority = 15;
    static constexpr unsigned log_level = 2;
    static constexpr unsigned max_tx_power_dbm = 20;
};

constexpr s3::clock::ClockTree clocks{};

constexpr std::uint8_t channels = 13;
constexpr std::uint32_t survey_dwell_ms = 400;
constexpr std::uint32_t focus_ms = 10'000;
constexpr unsigned focus_rounds = 3;
constexpr unsigned probes = 50;
constexpr std::uint32_t probe_spacing_ms = 40;

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)
RTOS_ESP32S3_WIFI_BIND(kernel, WifiConfig)

namespace {

using Adapter = rtos_esp32s3_wifi_adapter;
wifi::Datapath<Kernel, wifi::DatapathConfig{.rx_buffers = 16}> datapath;

void print(const char* format, ...) {
    std::array<char, 200> line;
    va_list args;
    va_start(args, format);
    const int n = std::vsnprintf(line.data(), line.size(), format, args);
    va_end(args);
    con::write(std::string_view(line.data(), n < 0 ? 0 : std::min<std::size_t>(n, line.size() - 1)));
}

/// Min, max, sum of a signed quantity.
struct Range {
    int min = 127, max = -128;
    std::int64_t sum = 0;
    std::uint32_t n = 0;
    void add(int v) {
        min = std::min(min, v);
        max = std::max(max, v);
        sum += v;
        ++n;
    }
    [[nodiscard]] int avg() const { return n == 0 ? 0 : static_cast<int>(sum / static_cast<std::int64_t>(n)); }
};

/// What one channel delivered.
struct ChannelStats {
    std::uint32_t management = 0, control = 0, data = 0;
    std::uint32_t delivered = 0, dropped = 0;
    Range noise;
    std::array<std::uint32_t, 32> rates{};  // legacy rate codes; HT counted under 31
};

/// One network heard.
struct Heard {
    w::Bss bss{};
    std::uint32_t beacons = 0;
    std::uint32_t probe_responses = 0;
    std::uint32_t seq_gaps = 0;   ///< beacons missed by sequence number
    std::uint32_t off_channel = 0;  ///< beacons heard while tuned to another channel
    std::uint16_t last_seq = 0xFFFF;
    Range rssi;
    std::uint32_t first_us = 0, last_us = 0;  ///< RX timestamps of the first and last beacon
};
std::array<Heard, 40> heard;
std::size_t heard_count = 0;

Heard* find(const w::MacAddress& bssid) {
    for (std::size_t i = 0; i < heard_count; ++i) {
        if (heard[i].bss.bssid == bssid) return &heard[i];
    }
    return nullptr;
}

std::uint8_t current_channel = 0;
std::optional<w::MacAddress> watch;  // focus: count probe responses addressed to us from it
std::uint32_t watched_responses = 0;
w::MacAddress own{};

void take(const wifi::RxInfo& info, std::span<const std::uint8_t> f, ChannelStats& cs) {
    ++cs.delivered;
    cs.noise.add(info.noise_floor_dbm);
    ++cs.rates[info.sig_mode == 0 ? info.rate : 31];
    const std::uint8_t type = (f[0] >> 2) & 3;
    (type == 0 ? cs.management : type == 1 ? cs.control : cs.data)++;
    if (type != 0 || (f[0] != w::subtype::beacon && f[0] != w::subtype::probe_response) || f.size() < 24) {
        return;
    }
    auto bss = w::parse_bss(f);
    if (!bss) return;
    if (bss->channel == 0) bss->channel = current_channel;
    Heard* h = find(bss->bssid);
    if (h == nullptr) {
        if (heard_count == heard.size()) return;
        h = &heard[heard_count++];
        *h = Heard{};
    }
    h->bss = *bss;
    h->rssi.add(info.rssi_dbm);
    const auto seq = static_cast<std::uint16_t>((f[22] | f[23] << 8) >> 4);
    if (f[0] == w::subtype::beacon && bss->channel != current_channel) {
        ++h->off_channel;  // heard on a neighbouring channel (20 MHz wide, 5 MHz apart)
    } else if (f[0] == w::subtype::beacon) {
        if (h->beacons != 0 && h->last_seq != 0xFFFF) {
            const std::uint16_t step = static_cast<std::uint16_t>((seq - h->last_seq) & 0xFFF);
            if (step > 1 && step < 64) h->seq_gaps += step - 1u;  // larger steps: other frames in between
        }
        h->last_seq = seq;
        if (h->beacons == 0) h->first_us = info.timestamp_us;
        h->last_us = info.timestamp_us;
        ++h->beacons;
    } else {
        ++h->probe_responses;
        if (watch && *watch == bss->bssid && std::equal(own.begin(), own.end(), f.begin() + 4)) ++watched_responses;
    }
}

/// Listens on the current channel for `ms`, draining the data path.
void listen(std::uint32_t ms, ChannelStats& cs) {
    const rtos::Tick t0 = kernel.now();
    while (kernel.now() - t0 < ms) {
        (void)datapath.wait(5);
        datapath.receive([&](const wifi::RxInfo& info, std::span<const std::uint8_t> f) { take(info, f, cs); });
    }
}

bool transmit(std::span<const std::uint8_t> frame) {
    for (unsigned waited = 0; waited < 20 && datapath.tx_busy(); ++waited) (void)datapath.wait(1);
    return datapath.transmit(frame);
}

std::uint16_t sequence = 0;
void probe(const w::MacAddress* to, std::string_view ssid = {}) {
    std::array<std::uint8_t, 96> f{};
    const std::size_t n = w::build_probe_request(f, own, ssid, sequence++);
    if (to != nullptr) {  // unicast: receiver and BSSID are the network's, the MAC waits for the ACK
        std::copy(to->begin(), to->end(), f.begin() + 4);
        std::copy(to->begin(), to->end(), f.begin() + 16);
    }
    (void)transmit(std::span<const std::uint8_t>(f.data(), n));
}

const char* security_name(w::Security s) {
    switch (s) {
        case w::Security::open: return "open";
        case w::Security::wpa2_psk: return "wpa2";
        case w::Security::wpa2_wpa3: return "wpa2/3";
        default: return "other";
    }
}

void print_rates(const ChannelStats& cs) {
    static constexpr std::array<const char*, 32> names = [] {
        std::array<const char*, 32> a{};
        a.fill(nullptr);
        a[0] = "1M";  a[1] = "2M";  a[2] = "5.5M"; a[3] = "11M"; a[5] = "2Ms"; a[6] = "5.5Ms"; a[7] = "11Ms";
        a[8] = "48M"; a[9] = "24M"; a[10] = "12M"; a[11] = "6M"; a[12] = "54M"; a[13] = "36M"; a[14] = "18M";
        a[15] = "9M"; a[31] = "HT";
        return a;
    }();
    for (std::size_t r = 0; r < cs.rates.size(); ++r) {
        if (cs.rates[r] != 0) print(" %s:%lu", names[r] ? names[r] : "?", static_cast<unsigned long>(cs.rates[r]));
    }
}

void print_rx_states(const auto& st) {
    print("  RX states:");
    for (std::size_t s = 0; s < st.by_state.size(); ++s) {
        if (st.by_state[s] != 0) print(" %u:%lu", static_cast<unsigned>(s), static_cast<unsigned long>(st.by_state[s]));
    }
    print("  (0 and 245 delivered)\n");
}

/// Beacons a network promises in `us` microseconds.
std::uint32_t expected_beacons(const Heard& h, std::uint32_t us) {
    const std::uint32_t interval_us = h.bss.beacon_interval_tu * 1024u;
    return interval_us == 0 ? 0 : us / interval_us;
}

void survey() {
    print("\n== survey: channels 1..%u, %lu ms each, 2 wildcard probe requests ==\n", channels,
          static_cast<unsigned long>(survey_dwell_ms));
    print("ch  frames  dropped  mgmt  ctrl  data  noise(min/avg/max dBm)  rates\n");
    for (std::uint8_t ch = 1; ch <= channels; ++ch) {
        if (!datapath.set_channel(ch)) {
            print("%2u  channel change failed\n", ch);
            continue;
        }
        current_channel = ch;
        datapath.receive([](const wifi::RxInfo&, std::span<const std::uint8_t>) {});  // the old channel's
        datapath.clear_rx_stats();
        ChannelStats cs;
        probe(nullptr);
        probe(nullptr);
        listen(survey_dwell_ms, cs);
        const auto& st = datapath.rx_stats();
        print("%2u  %6lu  %7lu  %4lu  %4lu  %4lu  %4d/%4d/%4d          ", ch, static_cast<unsigned long>(cs.delivered),
              static_cast<unsigned long>(st.dropped), static_cast<unsigned long>(cs.management),
              static_cast<unsigned long>(cs.control), static_cast<unsigned long>(cs.data), cs.noise.n ? cs.noise.min : 0,
              cs.noise.avg(), cs.noise.n ? cs.noise.max : 0);
        print_rates(cs);
        print("\n");
        if (st.dropped != 0) print_rx_states(st);
    }
    std::sort(heard.begin(), heard.begin() + static_cast<std::ptrdiff_t>(heard_count),
              [](const Heard& a, const Heard& b) { return a.rssi.max > b.rssi.max; });
    print("\n%u networks   (beacons on its channel: received/expected in the dwell, rate; heard on neighbours)\n",
          static_cast<unsigned>(heard_count));
    print("ch  bssid              security  rssi(min/avg/max)  beacons      nb   probe-resp  ssid\n");
    for (std::size_t i = 0; i < heard_count; ++i) {
        const Heard& h = heard[i];
        const std::uint32_t expected = expected_beacons(h, survey_dwell_ms * 1000);
        const auto& b = h.bss.bssid;
        print("%2u  %02x:%02x:%02x:%02x:%02x:%02x  %-8s  %4d/%4d/%4d     %3lu/%-3lu %3lu%%  %3lu  %4lu        '", h.bss.channel,
              b[0], b[1], b[2], b[3], b[4], b[5], security_name(h.bss.security), h.rssi.min, h.rssi.avg(), h.rssi.max,
              static_cast<unsigned long>(h.beacons), static_cast<unsigned long>(expected),
              static_cast<unsigned long>(expected ? std::min<std::uint32_t>(h.beacons * 100 / expected, 999) : 0),
              static_cast<unsigned long>(h.off_channel), static_cast<unsigned long>(h.probe_responses));
        con::write(h.bss.ssid_view().empty() ? std::string_view("<hidden>") : h.bss.ssid_view());
        print("'\n");
    }
}

void focus(const Heard& target) {
    const w::Bss bss = target.bss;
    print("\n== focus: '%.*s' on channel %u, %u rounds of %lu ms, then %u unicast probe requests ==\n",
          static_cast<int>(bss.ssid_length), bss.ssid.data(), bss.channel, focus_rounds,
          static_cast<unsigned long>(focus_ms), probes);
    (void)datapath.set_channel(bss.channel);
    current_channel = bss.channel;
    for (unsigned round = 1; round <= focus_rounds; ++round) {
        heard_count = 0;
        datapath.receive([](const wifi::RxInfo&, std::span<const std::uint8_t>) {});
        datapath.clear_rx_stats();
        ChannelStats cs;
        const std::uint32_t t0 = s3::systimer::now32();
        listen(focus_ms, cs);
        const std::uint32_t us = s3::systimer::now32() - t0;
        (void)us;
        const auto& st = datapath.rx_stats();
        const Heard* h = find(bss.bssid);
        print("round %u: channel frames %lu, dropped %lu, noise %d/%d/%d dBm\n", round,
              static_cast<unsigned long>(cs.delivered), static_cast<unsigned long>(st.dropped),
              cs.noise.n ? cs.noise.min : 0, cs.noise.avg(), cs.noise.n ? cs.noise.max : 0);
        if (h == nullptr) {
            print("  the network was not heard at all\n");
        } else {
            const std::uint32_t expected = expected_beacons(*h, focus_ms * 1000);
            print("  beacons %lu of %lu expected (%lu%%), sequence gaps %lu, interval %u TU, RSSI %d/%d/%d dBm\n",
                  static_cast<unsigned long>(h->beacons), static_cast<unsigned long>(expected),
                  static_cast<unsigned long>(expected ? h->beacons * 100 / expected : 0),
                  static_cast<unsigned long>(h->seq_gaps), h->bss.beacon_interval_tu, h->rssi.min, h->rssi.avg(),
                  h->rssi.max);
        }
        print("  rates:");
        print_rates(cs);
        print("\n");
        print_rx_states(st);
    }
    // both directions: unicast probe requests (the MAC waits for the network's ACK and repeats)
    const auto before = datapath.tx_stats();
    watch = bss.bssid;
    watched_responses = 0;
    ChannelStats cs;
    for (unsigned i = 0; i < probes; ++i) {
        probe(&bss.bssid, bss.ssid_view());
        listen(probe_spacing_ms, cs);
    }
    listen(200, cs);
    watch.reset();
    const auto after = datapath.tx_stats();
    print("unicast probes: %u sent; MAC: acknowledged %lu, retries %lu, lost %lu, errors %lu; probe responses %lu (%lu%%)\n",
          probes, static_cast<unsigned long>(after.acknowledged - before.acknowledged),
          static_cast<unsigned long>(after.retries - before.retries), static_cast<unsigned long>(after.lost - before.lost),
          static_cast<unsigned long>(after.errors - before.errors), static_cast<unsigned long>(watched_responses),
          static_cast<unsigned long>(watched_responses * 100 / probes));
}

Kernel::Thread main_thread;
alignas(16) std::array<std::byte, 16384> main_stack;

void main_entry(void*) {
    Adapter::start(kernel);
    Adapter::start_radio();
    own = Adapter::mac_address(0);
    if (!wifi::mac_init::start(own, Adapter::mac_address(1))) {
        print("MAC set-up failed\n");
        return;
    }
    datapath.take_over<Adapter>(kernel, main_thread, 0);
    print("station %02x:%02x:%02x:%02x:%02x:%02x\n", own[0], own[1], own[2], own[3], own[4], own[5]);
    survey();
    const Heard* target = nullptr;
    constexpr std::string_view wanted = RTOS_WIFI_DIAG_SSID;
    for (std::size_t i = 0; i < heard_count && !wanted.empty(); ++i) {
        if (heard[i].bss.ssid_view() == wanted) {
            target = &heard[i];
            break;
        }
    }
    if (target == nullptr && heard_count != 0) target = &heard[0];  // the strongest
    if (target != nullptr) {
        const Heard t = *target;
        focus(t);
    } else {
        print("no network heard\n");
    }
    const auto& tx = datapath.tx_stats();
    print("\nMAC TX total: acknowledged %lu, retries %lu, lost %lu, errors %lu; interrupts %lu\nDIAG DONE\n",
          static_cast<unsigned long>(tx.acknowledged), static_cast<unsigned long>(tx.retries),
          static_cast<unsigned long>(tx.lost), static_cast<unsigned long>(tx.errors),
          static_cast<unsigned long>(datapath.interrupts()));
    con::flush();
}

}  // namespace

int main() {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    con::write(RTOS_WIFI_DIAG_LIBPHY ? "\nrto5s Wi-Fi reception diagnosis - ESP32-S3, Espressif's libphy\n"
                                     : "\nrto5s Wi-Fi reception diagnosis - ESP32-S3, the own PHY\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(main_thread, {.name = "main", .entry = &main_entry, .stack = main_stack, .priority = 20});
    kernel.start();
}
