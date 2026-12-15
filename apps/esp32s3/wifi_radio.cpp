// SPDX-License-Identifier: MIT
//
// ESP32-S3 Wi-Fi, phase 3 of docs/esp32s3-wifi-open.md: the radio without Espressif's MAC
// libraries. libphy starts the PHY and tunes the channels (phase 4 replaces it); the MAC set-up
// (mac_init.hpp), the frame path (datapath.hpp) and the scan (include/rtos/wifi) are rto5s's own.
// libnet80211, libpp, libcore, libcoexist and wpa_supplicant are not linked (rtos_esp32s3_wifi_radio).
//
//   - the MAC reports ready after the set-up,
//   - every probe request completes (TX done interrupt), two per channel 1..13,
//   - beacons arrive in the own receive list (regression: after the reset MAC 0x088 holds a stale
//     list, 0x3FCC8000 on the board; without the set-up clearing it, take_over() adopted
//     descriptors from that RAM and the first frame crashed on the board; QEMU models the reset
//     value and receives nothing then),
//   - the scan finds a BSS (QEMU: the simulated access point of ESP32S3_WIFI_RX_PCAP),
//   - beacons are heard on their own channel, and none further than 4 channels away (the channel
//     switch tunes; 2.4 GHz channels 5 MHz apart overlap: on the board a strong access point is
//     heard on the neighbouring channels too),
//   - neither libnet80211 nor libpp is in the image.
//
// Ends with "SELFTEST RESULT: PASS/FAIL (k/n)".
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/esp32s3/wifi/datapath.hpp"
#include "rtos/port/esp32s3/wifi/mac_init.hpp"
#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"
#include "rtos/wifi/frame.hpp"
#include "rtos/wifi/scan.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;

// Resolved only if the libraries were linked (libpp's task, libnet80211's start of the hardware).
extern "C" {
[[gnu::weak]] void ppTask(void*);
[[gnu::weak]] int wifi_hw_start(int);
}

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 8;
};
using Kernel = rtos::Kernel<rtos::port::xtensa::XtensaPort, Config>;

struct WifiConfig {
    static constexpr std::size_t heap_bytes = 0;  // nothing allocates without the libraries
    static constexpr std::uint8_t base_priority = 4;
    static constexpr std::uint8_t lowest_priority = 15;
    static constexpr unsigned log_level = 2;  // errors, warnings
    static constexpr unsigned max_tx_power_dbm = 20;
};

constexpr s3::clock::ClockTree clocks{};

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)
RTOS_ESP32S3_WIFI_BIND(kernel, WifiConfig)

namespace {

using Adapter = rtos_esp32s3_wifi_adapter;

constexpr std::size_t notify_slot = 0;
namespace w = rtos::wifi;
constexpr std::uint8_t channels = 13;  // 2.4 GHz, Europe
constexpr rtos::Tick dwell_ms = 150;   // per channel: probe requests, then listen

wifi::Datapath<Kernel, wifi::DatapathConfig{.rx_buffers = 8}> datapath;
w::ScanTable<24> table;

unsigned passed = 0;
unsigned failed = 0;

void report(std::string_view name, bool ok) {
    con::write(ok ? "[radio] PASS " : "[radio] FAIL ");
    con::write_dec(passed + failed + 1);
    con::write(" ");
    con::write(name);
    con::write("\n");
    (ok ? passed : failed)++;
}

std::uint8_t current_channel = 0;
std::uint32_t beacons = 0;
std::uint32_t on_channel = 0;   // beacons whose DS element names the tuned channel
std::uint32_t far_off = 0;      // ... a channel more than 4 away

void on_frame(const wifi::RxInfo& info, std::span<const std::uint8_t> frame) {
    if (frame.size() > 36 && frame[0] == 0x80) {
        ++beacons;
        for (std::size_t i = 36; i + 2 < frame.size(); i += 2 + frame[i + 1]) {
            if (frame[i] == 3 && frame[i + 1] == 1) {
                const int distance = frame[i + 2] > current_channel ? frame[i + 2] - current_channel
                                                                     : current_channel - frame[i + 2];
                on_channel += distance == 0 ? 1 : 0;
                far_off += distance > 4 ? 1 : 0;
                break;
            }
        }
    }
    (void)table.add(frame, info.rssi_dbm, current_channel);
}

/// libphy's state, 32 bytes per line as a hash ("PHYPARAM <stage> <offset> <hash>"):
/// tools/wifi_phy_trace_check.py compares these lines of the run with Espressif's libphy and of
/// the run with the own PHY functions (their effect on the state, not only on the registers).
void dump_phy_param(const char* stage) {
    for (std::size_t at = 0; at < sizeof phy_param; at += 32) {
        std::uint32_t h = 2166136261u;
        for (std::size_t i = at; i < at + 32 && i < sizeof phy_param; ++i) {
            h = (h ^ phy_param[i]) * 16777619u;
        }
        con::write("PHYPARAM ");
        con::write(stage);
        con::write(" ");
        con::write_hex(static_cast<std::uint32_t>(at));
        con::write(" ");
        con::write_hex(h);
        // the words as well: tools/wifi_phy_trace_check.py compares the lines, a human the values
        for (std::size_t i = at; i + 4 <= at + 32 && i + 4 <= sizeof phy_param; i += 4) {
            std::uint32_t w;
            std::memcpy(&w, phy_param + i, sizeof w);
            con::write(" ");
            con::write_hex(w);
        }
        con::write("\n");
    }
}

Kernel::Thread main_thread;
alignas(16) std::array<std::byte, 8192> main_stack;

void main_entry(void*) {
    Adapter::start(kernel);
    Adapter::start_radio();
    dump_phy_param("start");
    const w::MacAddress own = Adapter::mac_address(0);
    report("the MAC reports ready after the own set-up", wifi::mac_init::start(own, Adapter::mac_address(1)));
    datapath.take_over<Adapter>(kernel, main_thread, notify_slot);

    std::uint16_t seq = 0;
    std::array<std::uint8_t, 80> request{};
    unsigned sent = 0;
    for (std::uint8_t ch = 1; ch <= channels; ++ch) {
        (void)datapath.set_channel(ch);
        current_channel = ch;
        datapath.receive([](const wifi::RxInfo&, std::span<const std::uint8_t>) {});  // the old channel's
        for (unsigned n = 0; n < 2; ++n) {
            const std::size_t len = w::build_probe_request(request, own, "", seq++);
            sent += datapath.transmit(std::span<const std::uint8_t>(request.data(), len)) ? 1 : 0;
            for (unsigned waited = 0; waited < 10 && datapath.tx_busy(); ++waited) {
                (void)datapath.wait(2);
                datapath.receive(on_frame);
            }
        }
        for (rtos::Tick t = 0; t < dwell_ms; t += 10) {
            (void)datapath.wait(10);
            datapath.receive(on_frame);
        }
    }
    const auto tx = datapath.tx_stats();
    report("every probe request completes (TX done)", sent == 2u * channels && tx.acknowledged == sent);
    con::write("[radio] ");
    con::write_dec(beacons);
    con::write(" beacons, ");
    con::write_dec(table.sorted().size());
    con::write(" BSS\n");
    report("beacons arrive in the own receive list", beacons > 0);
    report("the scan finds a BSS", !table.sorted().empty());
    report("beacons are heard on their own channel, none more than 4 channels away",
           on_channel > 0 && far_off == 0);
    dump_phy_param("scan");
    report("neither libnet80211 nor libpp is linked", ppTask == nullptr && wifi_hw_start == nullptr);

    con::write(failed == 0 ? "SELFTEST RESULT: PASS (" : "SELFTEST RESULT: FAIL (");
    con::write_dec(passed);
    con::write("/");
    con::write_dec(passed + failed);
    con::write(")\n");
    con::flush();
}

}  // namespace

int main() {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    con::write("\nrto5s Wi-Fi radio without the MAC libraries - ESP32-S3\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(main_thread, {.name = "main", .entry = &main_entry, .stack = main_stack, .priority = 20});
    kernel.start();
}
