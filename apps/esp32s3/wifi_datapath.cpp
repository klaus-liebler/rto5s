// SPDX-License-Identifier: MIT
//
// ESP32-S3 Wi-Fi, phase 1 of docs/esp32s3-wifi-open.md: Espressif's libraries start the radio
// (station mode, monitor mode for open receive filters, channel 6), then rto5s's own driver
// (port/esp32s3/wifi/datapath.hpp) takes the receive list, TX queue 0 and the Wi-Fi interrupt.
// The firmware sends 20 probe requests of its own, at ten rates from 1 Mb/s to MCS 7 with short
// guard interval (two each), and receives for two seconds:
//
//   - every probe request completes (TX done interrupt),
//   - probe responses to the station are reported per request (on the board they depend on the
//     access points in range: not a check),
//   - frames arrive in the own receive list (on the board: what is on the air on channel 6; in
//     QEMU: the beacons of the simulated access point of ESP32S3_WIFI_RX_PCAP),
//   - the libraries see no frame any more (their promiscuous callback stays silent).
//
// Ends with "SELFTEST RESULT: PASS/FAIL (k/n)".
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/esp32s3/wifi/datapath.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;

extern "C" {
int esp_wifi_set_promiscuous(bool enable);
int esp_wifi_set_promiscuous_rx_cb(void (*cb)(void* buf, int type));
int esp_wifi_set_channel(std::uint8_t primary, int second);  // WIFI_SECOND_CHAN_NONE = 0
}

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 12;
};
using Kernel = rtos::Kernel<rtos::port::xtensa::XtensaPort, Config>;

struct WifiConfig {
    static constexpr std::size_t heap_bytes = 96 * 1024;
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
namespace mf = wifi::mac_format;
constexpr std::array<mf::Rate, 10> rates{mf::Rate::dsss_1,  mf::Rate::cck_11_short, mf::Rate::ofdm_6,
                                         mf::Rate::ofdm_24, mf::Rate::ofdm_54,      mf::Rate::mcs0,
                                         mf::Rate::mcs3,    mf::Rate::mcs7,         mf::Rate::mcs0_sgi,
                                         mf::Rate::mcs7_sgi};
constexpr unsigned probe_requests = 2 * rates.size();

wifi::Datapath<Kernel, wifi::DatapathConfig{.rx_buffers = 8, .rate = mf::Rate::dsss_1}> datapath;

unsigned passed = 0;
unsigned failed = 0;

void report(std::string_view name, bool ok) {
    con::write(ok ? "[datapath] PASS " : "[datapath] FAIL ");
    con::write_dec(passed + failed + 1);
    con::write(" ");
    con::write(name);
    con::write("\n");
    (ok ? passed : failed)++;
}

// ---- what the libraries still see --------------------------------------------------------------
volatile std::uint32_t library_frames = 0;
void on_library_frame(void*, int) { library_frames = library_frames + 1; }

// ---- reception ---------------------------------------------------------------------------------
struct RxCounts {
    std::uint32_t frames = 0;
    std::uint32_t beacons = 0;
    std::uint32_t probe_responses_to_us = 0;
    std::uint32_t protected_to_us = 0;  // data frames with the Protected bit to the station
    std::int8_t best_rssi = -128;
};
RxCounts rx;
std::array<std::uint8_t, 6> own_mac{};

void on_frame(const wifi::RxInfo& info, std::span<const std::uint8_t> frame) {
    ++rx.frames;
    const std::uint8_t fc = frame[0];
    if (fc == 0x80) {
        ++rx.beacons;
        if (info.rssi_dbm > rx.best_rssi) {
            rx.best_rssi = info.rssi_dbm;
        }
    } else if (fc == 0x50 && std::equal(own_mac.begin(), own_mac.end(), frame.begin() + 4)) {
        ++rx.probe_responses_to_us;
    } else if ((fc & 0x0C) == 0x08 && (frame[1] & 0x40) != 0 &&
               std::equal(own_mac.begin(), own_mac.end(), frame.begin() + 4)) {
        ++rx.protected_to_us;
    }
}

/// A probe request for any SSID from the station's address, sequence number n.
std::array<std::uint8_t, 32> probe_request(unsigned n) {
    std::array<std::uint8_t, 32> f{
        0x40, 0x00, 0x00, 0x00,                          // probe request, duration
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff,              // DA broadcast
        0, 0, 0, 0, 0, 0,                                // SA: the station
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff,              // BSSID wildcard
        0x00, 0x00,                                      // sequence control
        0x00, 0x00,                                      // SSID: wildcard
        0x01, 0x04, 0x02, 0x04, 0x0b, 0x16,              // supported rates 1, 2, 5.5, 11 Mb/s
    };
    for (unsigned i = 0; i < 6; ++i) {
        f[10 + i] = own_mac[i];
    }
    f[22] = static_cast<std::uint8_t>(n << 4);
    f[23] = static_cast<std::uint8_t>(n >> 4);
    return f;
}

Kernel::Thread main_thread;
alignas(16) std::array<std::byte, 16384> main_stack;

void main_entry(void*) {
    Adapter::start(kernel);
    const wifi::wpa_crypto_funcs_t crypto{.size = sizeof(wifi::wpa_crypto_funcs_t), .version = wifi::crypto_version};
    const wifi::wifi_init_config_t config = wifi::default_init_config(&g_wifi_osi_funcs, crypto);
    report("esp_wifi_init_internal returns ESP_OK", wifi::esp_wifi_init_internal(&config) == 0);
    (void)wifi::esp_wifi_internal_set_log_level(static_cast<int>(WifiConfig::log_level));
    report("esp_wifi_set_mode(STA)", wifi::esp_wifi_set_mode(wifi::wifi_mode_sta) == 0);
    report("esp_wifi_start returns ESP_OK", wifi::esp_wifi_start() == 0);
    (void)esp_wifi_set_promiscuous_rx_cb(&on_library_frame);
    report("monitor mode and channel 6 (libraries)",
           esp_wifi_set_promiscuous(true) == 0 && esp_wifi_set_channel(6, 0) == 0);
    (void)g_wifi_osi_funcs._read_mac(own_mac.data(), 0);
    kernel.sleep(100);

    datapath.take_over<Adapter>(kernel, main_thread, notify_slot);
    const std::uint32_t library_frames_at_take_over = library_frames;

    unsigned sent = 0;
    unsigned seq = 0;
    // one probe request at rate R; true when its TX done interrupt came
    const auto send = [&]<mf::Rate R>() {
        const auto frame = probe_request(seq++);
        const std::uint32_t answers_before = rx.probe_responses_to_us;
        if (!datapath.transmit<R>(frame)) {
            return false;
        }
        for (unsigned waited = 0; waited < 10 && datapath.tx_busy(); ++waited) {
            (void)datapath.wait(10);
            datapath.receive(on_frame);
        }
        const bool done = !datapath.tx_busy();
        kernel.sleep(50);
        datapath.receive(on_frame);
        con::write(done ? "[datapath] TX done, rate " : "[datapath] TX pending, rate ");
        con::write_hex(mf::code(R));
        con::write(", probe responses ");
        con::write_dec(rx.probe_responses_to_us - answers_before);
        con::write("\n");
        return done;
    };
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        ((sent += send.template operator()<rates[I]>() ? 1u : 0u), ...);
        ((sent += send.template operator()<rates[I]>() ? 1u : 0u), ...);
    }(std::make_index_sequence<rates.size()>{});
    report("20 probe requests at 10 rates sent, each with a TX done interrupt", sent == probe_requests);

    // Regression: the MAC neither waits for an ACK nor retries unless the slot carries an ACK
    // policy (bits 25..24); without one a unicast frame the AP never received counted as sent
    // (board, 2026-12-14: an absent address got status 0, with policy 1 status 5 seven times).
    // The data path must send unicast frames with the policy and send them again itself.
    const auto unicast = [&](const std::array<std::uint8_t, 6>& to) {
        std::array<std::uint8_t, 32> f{0x08, 0x01};  // data, ToDS
        for (std::size_t i = 0; i < 6; ++i) {
            f[4 + i] = to[i];
            f[10 + i] = own_mac[i];
            f[16 + i] = to[i];
        }
        const auto before = datapath.tx_stats();
        if (!datapath.transmit(f)) {
            return decltype(before){};
        }
        for (unsigned waited = 0; waited < 20 && datapath.tx_busy(); ++waited) {
            (void)datapath.wait(10);
            datapath.receive(on_frame);
        }
        const auto after = datapath.tx_stats();
        return decltype(before){after.acknowledged - before.acknowledged, after.retries - before.retries,
                                after.lost - before.lost, after.errors - before.errors};
    };
    const auto to_ap = unicast({0x02, 0x00, 0x00, 0x00, 0xA9, 0x01});  // the pcap's access point
    const auto to_nobody = unicast({0x02, 0x00, 0x00, 0x00, 0x00, 0x99});
    con::write("[datapath] unicast to the AP: acknowledged ");
    con::write_dec(to_ap.acknowledged);
    con::write(", retries ");
    con::write_dec(to_ap.retries);
    con::write("; to an absent station: retries ");
    con::write_dec(to_nobody.retries);
    con::write(", lost ");
    con::write_dec(to_nobody.lost);
    con::write("\n");
    report("a unicast frame the AP acknowledges is sent once",
           to_ap.acknowledged == 1 && to_ap.retries == 0 && to_ap.lost == 0);
    report("a unicast frame without ACK is sent again and then counted lost",
           to_nobody.retries == decltype(datapath)::max_tx_tries - 1 && to_nobody.lost == 1 &&
               to_nobody.acknowledged == 0);

    for (unsigned t = 0; t < 2000; t += 50) {
        (void)datapath.wait(50);
        datapath.receive(on_frame);
    }
    con::write("[datapath] received ");
    con::write_dec(rx.frames);
    con::write(" frames, ");
    con::write_dec(rx.beacons);
    con::write(" beacons (best ");
    con::write_dec(static_cast<std::uint32_t>(-rx.best_rssi));
    con::write(" dBm below 0), ");
    con::write_dec(rx.probe_responses_to_us);
    con::write(" probe responses to the station\n");
    con::write("[datapath] interrupts ");
    con::write_dec(datapath.interrupts());
    for (const std::uintptr_t r : {wifi::mac_hw::rx_control, wifi::mac_hw::rx_descriptor, std::uintptr_t{0x6003'3090},
                                   std::uintptr_t{0x6003'3C34}, wifi::mac_hw::int_status}) {
        con::write(", ");
        con::write_hex(static_cast<std::uint32_t>(r));
        con::write("=");
        con::write_hex(*reinterpret_cast<volatile std::uint32_t*>(r));
    }
    con::write("\n");
    for (std::size_t i = 0; i < 8; ++i) {
        con::write("RXD ");
        con::write_hex(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(datapath.rx_descriptor_address(i))));
        for (std::size_t w = 0; w < 3; ++w) {
            con::write(" ");
            con::write_hex(datapath.rx_descriptor_word(i, w));
        }
        con::write("\n");
    }
    report("frames in the own receive list", rx.frames > 0);
    report("the libraries see no frame after the take-over", library_frames == library_frames_at_take_over);
    // Regression: the libraries leave the MAC discarding protected unicast frames to the station
    // (MAC 0x800 bit 16, crypto engine off); take_over() must clear it or software CCMP gets no
    // unicast frame (board, 2026-12-14: pings to the station were lost, broadcasts arrived)
    con::write("[datapath] protected frames to the station: ");
    con::write_dec(rx.protected_to_us);
    con::write("\n");
    report("protected unicast frames to the station arrive", rx.protected_to_us > 0);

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
    con::write("\nrto5s Wi-Fi data path - ESP32-S3\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(main_thread, {.name = "main", .entry = &main_entry, .stack = main_stack, .priority = 20});
    kernel.start();
}
