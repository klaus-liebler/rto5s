// SPDX-License-Identifier: MIT
//
// ESP32-S3 Wi-Fi, phase 2 of docs/esp32s3-wifi-open.md: a scan of rto5s's own. The libraries
// start the radio and scan once (for comparison), then the own driver (datapath.hpp) takes the
// receive list and TX queue 0, and the own upper MAC (include/rtos/wifi) scans channels 1..13:
// two probe requests per channel, then it listens; beacons and probe responses go into a
// heap-free table. Only the channel switch is still the libraries' (libphy).
//
//   - frames arrive in the first 200 ms after the take-over (regression: the MAC first fills
//     the libraries' descriptors it has fetched; QEMU models that),
//   - the own scan finds a BSS (QEMU: the simulated access point of ESP32S3_WIFI_RX_PCAP),
//   - it finds every BSS the libraries' scan found above -85 dBm, on the same channel,
//   - the libraries see no frame during the own scan.
//
// Prints one line "BSS <bssid> ch <n> <rssi> <security> \"<ssid>\"" per BSS, strongest first.
// Ends with "SELFTEST RESULT: PASS/FAIL (k/n)".
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/esp32s3/wifi/datapath.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"
#include "rtos/wifi/frame.hpp"
#include "rtos/wifi/scan.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;

extern "C" {
int esp_wifi_set_promiscuous(bool enable);
int esp_wifi_set_promiscuous_rx_cb(void (*cb)(void* buf, int type));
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
namespace w = rtos::wifi;
constexpr std::uint8_t channels = 13;          // 2.4 GHz, Europe
constexpr rtos::Tick dwell_ms = 150;           // per channel: probe requests, then listen
constexpr std::size_t max_bss = 24;
constexpr std::size_t max_library_records = 24;

wifi::Datapath<Kernel, wifi::DatapathConfig{.rx_buffers = 8}> datapath;
w::ScanTable<max_bss> table;

unsigned passed = 0;
unsigned failed = 0;

void report(std::string_view name, bool ok) {
    con::write(ok ? "[own_scan] PASS " : "[own_scan] FAIL ");
    con::write_dec(passed + failed + 1);
    con::write(" ");
    con::write(name);
    con::write("\n");
    (ok ? passed : failed)++;
}

// ---- what the libraries still see --------------------------------------------------------------
volatile std::uint32_t library_frames = 0;
void on_library_frame(void*, int) { library_frames = library_frames + 1; }

w::MacAddress own_mac{};
std::uint8_t current_channel = 0;
std::uint32_t frames = 0;

std::array<std::uint32_t, 15> ds_heard{};
void on_frame(const wifi::RxInfo& info, std::span<const std::uint8_t> frame) {
    ++frames;
    if (frame.size() > 36 && (frame[0] == 0x80 || frame[0] == 0x50)) {  // the channels of the beacons heard
        for (std::size_t i = 36; i + 2 < frame.size(); i += 2 + frame[i + 1]) {
            if (frame[i] == 3 && frame[i + 1] == 1 && frame[i + 2] < 15) { ++ds_heard[frame[i + 2]]; break; }
        }
    }
    (void)table.add(frame, info.rssi_dbm, current_channel);
}

void write_mac(const w::MacAddress& a) {
    for (std::size_t i = 0; i < a.size(); ++i) {
        static constexpr char hex[] = "0123456789abcdef";
        const char b[3] = {hex[a[i] >> 4], hex[a[i] & 15], i + 1 < a.size() ? ':' : '\0'};
        con::write(std::string_view(b, i + 1 < a.size() ? 3 : 2));
    }
}

void write_rssi(std::int8_t rssi) {
    con::write("-");
    con::write_dec(static_cast<std::uint32_t>(-rssi));
    con::write(" dBm");
}

// ---- the libraries' scan, for comparison ---------------------------------------------------------
struct LibraryBss {
    w::MacAddress bssid;
    std::uint8_t channel;
    std::int8_t rssi;
};
std::array<LibraryBss, max_library_records> library_bss{};
std::size_t library_count = 0;

void library_scan() {
    report("the libraries' scan (esp_wifi_scan_start)", wifi::esp_wifi_scan_start(nullptr, true) == 0);
    std::uint16_t count = 0;
    (void)wifi::esp_wifi_scan_get_ap_num(&count);
    alignas(4) std::array<std::uint8_t, wifi::ap_record_capacity> record{};
    for (std::uint16_t i = 0; i < count; ++i) {
        if (wifi::esp_wifi_scan_get_ap_record(record.data()) != 0) {
            break;
        }
        const auto* r = reinterpret_cast<const wifi::ApRecordHead*>(record.data());
        if (library_count < library_bss.size()) {
            auto& b = library_bss[library_count++];
            std::copy_n(r->bssid, 6, b.bssid.begin());
            b.channel = r->primary;
            b.rssi = r->rssi;
        }
    }
    con::write("[own_scan] the libraries found ");
    con::write_dec(count);
    con::write(" BSS\n");
}

// ---- the own scan ------------------------------------------------------------------------------
void own_scan() {
    std::uint16_t seq = 0;
    std::array<std::uint8_t, 80> request{};
    for (std::uint8_t ch = 1; ch <= channels; ++ch) {
        // own channel switch (MAC pause and libphy's PLL/AGC, Datapath::set_channel)
        (void)datapath.set_channel(ch);
        current_channel = ch;
        datapath.receive([](const wifi::RxInfo&, std::span<const std::uint8_t>) {});  // the old channel's
        for (unsigned n = 0; n < 2; ++n) {
            const std::size_t len = w::build_probe_request(request, own_mac, "", seq++);
            (void)datapath.transmit(std::span<const std::uint8_t>(request.data(), len));
            for (unsigned waited = 0; waited < 10 && datapath.tx_busy(); ++waited) {
                (void)datapath.wait(2);
                datapath.receive(on_frame);
            }
        }
        const std::uint32_t before = frames;
        for (rtos::Tick t = 0; t < dwell_ms; t += 10) {
            (void)datapath.wait(10);
            datapath.receive(on_frame);
        }
        con::write("[own_scan] channel ");
        con::write_dec(ch);
        con::write(": ");
        con::write_dec(frames - before);
        con::write(" frames, DS:");
        for (std::size_t c = 0; c < 15; ++c) {
            if (ds_heard[c] != 0) { con::write(" "); con::write_dec(c); con::write("x"); con::write_dec(ds_heard[c]); }
            ds_heard[c] = 0;
        }
        con::write("\n");
    }
}

Kernel::Thread main_thread;
alignas(16) std::array<std::byte, 16384> main_stack;

void main_entry(void*) {
    Adapter::start(kernel);
    const wifi::wpa_crypto_funcs_t crypto{.size = sizeof(wifi::wpa_crypto_funcs_t), .version = wifi::crypto_version};
    const wifi::wifi_init_config_t config = wifi::default_init_config(&g_wifi_osi_funcs, crypto);
    report("esp_wifi_init_internal returns ESP_OK", wifi::esp_wifi_init_internal(&config) == 0);
    (void)wifi::esp_wifi_internal_set_log_level(static_cast<int>(WifiConfig::log_level));
    // the libraries' scan uses wpa_supplicant's scan hooks (without them: a null pointer in libnet80211)
    report("esp_supplicant_init returns ESP_OK", wifi::esp_supplicant_init() == 0);
    report("esp_wifi_set_mode(STA)", wifi::esp_wifi_set_mode(wifi::wifi_mode_sta) == 0);
    report("esp_wifi_start returns ESP_OK", wifi::esp_wifi_start() == 0);
    library_scan();
    (void)esp_wifi_set_promiscuous_rx_cb(&on_library_frame);
    report("monitor mode (libraries)", esp_wifi_set_promiscuous(true) == 0);
    (void)g_wifi_osi_funcs._read_mac(own_mac.data(), 0);
    kernel.sleep(100);

    datapath.take_over<Adapter>(kernel, main_thread, notify_slot);
    const std::uint32_t library_frames_at_take_over = library_frames;
    // The MAC fills the libraries' free descriptors it has fetched before it follows a new list:
    // without taking those frames (datapath.hpp), the first 200..300 ms after the take-over
    // stayed silent on the board, and the first scanned channel was lost.
    con::write("[own_scan] after the take-over, frames per 100 ms:");
    std::uint32_t first_200ms = 0;
    for (unsigned i = 0; i < 5; ++i) {
        const std::uint32_t before = frames;
        for (unsigned t = 0; t < 100; t += 10) {
            (void)datapath.wait(10);
            datapath.receive(on_frame);
        }
        con::write(" ");
        con::write_dec(frames - before);
        first_200ms += i < 2 ? frames - before : 0;
    }
    con::write("\n");
    report("frames in the first 200 ms after the take-over", first_200ms > 0);
    own_scan();

    const auto found = table.sorted();
    con::write("[own_scan] ");
    con::write_dec(frames);
    con::write(" frames received, ");
    con::write_dec(found.size());
    con::write(" BSS:\n");
    for (const w::Bss& b : found) {
        con::write("BSS ");
        write_mac(b.bssid);
        con::write(" ch ");
        con::write_dec(b.channel);
        con::write(" ");
        write_rssi(b.rssi_dbm);
        con::write(" ");
        con::write(w::name(b.security));
        con::write(" \"");
        con::write(b.ssid_view());
        con::write("\"\n");
    }
    report("the own scan finds a BSS", !found.empty());
    // every BSS the libraries heard above -85 dBm is in the own table, on the same channel
    unsigned missing = 0;
    for (std::size_t i = 0; i < library_count; ++i) {
        const LibraryBss& l = library_bss[i];
        if (l.rssi < -85) {
            continue;
        }
        bool seen = false;
        for (const w::Bss& b : found) {
            seen = seen || (b.bssid == l.bssid && b.channel == l.channel);
        }
        if (!seen) {
            ++missing;
            con::write("[own_scan] missing ");
            write_mac(l.bssid);
            con::write(" ch ");
            con::write_dec(l.channel);
            con::write(" ");
            write_rssi(l.rssi);
            con::write("\n");
        }
    }
    report("it finds every BSS the libraries found above -85 dBm", missing == 0);
    report("the libraries see no frame during the own scan", library_frames == library_frames_at_take_over);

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
    con::write("\nrto5s Wi-Fi own scan - ESP32-S3\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(main_thread, {.name = "main", .entry = &main_entry, .stack = main_stack, .priority = 20});
    kernel.start();
}
