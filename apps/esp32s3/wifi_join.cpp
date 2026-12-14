// SPDX-License-Identifier: MIT
//
// ESP32-S3 Wi-Fi, phase 2 of docs/esp32s3-wifi-open.md: joining an access point with rto5s's own
// upper MAC (include/rtos/wifi/station.hpp) on the own data path. The libraries only start the
// radio and switch channels. The firmware scans for RTOS_WIFI_SSID (a cache variable of the
// build tree, never in the repository), authenticates (Open System), associates (with the RSN
// element of a WPA2-PSK CCMP station) and runs the 4-way handshake with RTOS_WIFI_PASSWORD
// (include/rtos/wifi/handshake.hpp); it stays two seconds, then leaves (deauthentication). Board
// only: QEMU has no access point that answers.
//
// Ends with "SELFTEST RESULT: PASS/FAIL (k/n)".
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/rng.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/esp32s3/wifi/datapath.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"
#include "rtos/wifi/frame.hpp"
#include "rtos/wifi/scan.hpp"
#include "rtos/wifi/handshake.hpp"
#include "rtos/wifi/station.hpp"
#include "rtos/wifi/wpa_crypto.hpp"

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
namespace w = rtos::wifi;
constexpr std::uint8_t channels = 13;  // 2.4 GHz, Europe
constexpr rtos::Tick dwell_ms = 150;   // per channel: probe requests, then listen
constexpr std::size_t max_bss = 24;
constexpr std::string_view ssid = RTOS_WIFI_SSID;
constexpr std::string_view passphrase = RTOS_WIFI_PASSWORD;
using Rng = s3::Rng<clocks>;

wifi::Datapath<Kernel, wifi::DatapathConfig{.rx_buffers = 8}> datapath;
w::ScanTable<max_bss> table;

unsigned passed = 0;
unsigned failed = 0;

void report(std::string_view name, bool ok) {
    con::write(ok ? "[join] PASS " : "[join] FAIL ");
    con::write_dec(passed + failed + 1);
    con::write(" ");
    con::write(name);
    con::write("\n");
    (ok ? passed : failed)++;
}

// ---- the radio for the upper MAC: the own data path -------------------------------------------
struct Radio {
    unsigned sent = 0;
    bool transmit(std::span<const std::uint8_t> frame) {
        for (unsigned waited = 0; waited < 20 && datapath.tx_busy(); ++waited) {
            (void)datapath.wait(1);
        }
        const bool ok = datapath.transmit(frame);
        sent += ok ? 1u : 0u;
        return ok;
    }
};
Radio radio;

w::MacAddress own_mac{};
std::uint8_t current_channel = 0;
volatile std::uint32_t library_frames = 0;
void on_library_frame(void*, int) { library_frames = library_frames + 1; }

void write_mac(const w::MacAddress& a) {
    for (std::size_t i = 0; i < a.size(); ++i) {
        static constexpr char hex[] = "0123456789abcdef";
        const char b[3] = {hex[a[i] >> 4], hex[a[i] & 15], ':'};
        con::write(std::string_view(b, i + 1 < a.size() ? 3 : 2));
    }
}

/// Scans channels 1..13 for `ssid` (probe requests naming it); the strongest BSS with it.
std::optional<w::Bss> find(std::string_view name) {
    std::uint16_t seq = 0;
    std::array<std::uint8_t, 80> request{};
    const auto on_frame = [](const wifi::RxInfo& info, std::span<const std::uint8_t> f) {
        (void)table.add(f, info.rssi_dbm, current_channel);
    };
    for (std::uint8_t ch = 1; ch <= channels; ++ch) {
        (void)esp_wifi_set_channel(ch, 0);  // libphy until phase 3
        current_channel = ch;
        for (unsigned n = 0; n < 2; ++n) {
            const std::size_t len = w::build_probe_request(request, own_mac, name, seq++);
            (void)radio.transmit(std::span<const std::uint8_t>(request.data(), len));
        }
        for (rtos::Tick t = 0; t < dwell_ms; t += 10) {
            (void)datapath.wait(10);
            datapath.receive(on_frame);
        }
    }
    for (const w::Bss& b : table.sorted()) {
        if (b.ssid_view() == name) {
            return b;
        }
    }
    return std::nullopt;
}

/// The RSN element of the BSS's beacon (the handshake compares message 3's against it).
std::span<const std::uint8_t> joining_bss_rsn(const w::Bss& b) {
    return std::span<const std::uint8_t>(b.rsn_element.data(), b.rsn_length);
}

// ---- the join ----------------------------------------------------------------------------------
std::optional<w::Station<Radio>> joining;  // made once the station's address is known
unsigned eapol_frames = 0;
unsigned retried_frames = 0;  // frames from the BSS with the retry bit: our ACKs went missing
std::uint16_t first_key_info = 0;
w::Supplicant supplicant;
w::Pmk pmk{};
std::array<std::uint8_t, 256> eapol_reply{};
unsigned eapol_replies = 0;

unsigned logged = 0;
void on_frame(const wifi::RxInfo&, std::span<const std::uint8_t> f) {
    // every frame the BSS sends to the station: management subtype, data, retry bit
    if (f.size() >= 24 && logged < 20 && w::address_at(f, 10) == joining->bss().bssid &&
        w::address_at(f, 4) == own_mac) {
        ++logged;
        con::write("[join] from the BSS: fc ");
        con::write_hex(static_cast<std::uint32_t>(f[0] | f[1] << 8));
        con::write(" at ");
        con::write_dec(kernel.now());
        con::write(" ms\n");
    }
    if (f.size() >= 16 && (f[1] & 0x08) != 0 && w::address_at(f, 10) == joining->bss().bssid &&
        w::address_at(f, 4) == own_mac) {
        ++retried_frames;
    }
    const auto d = joining->on_frame(f, kernel.now());
    if (d && d->ethertype == w::ethertype_eapol) {
        // EAPOL (IEEE 802.1X-2020 11.3): version, type 3 = Key, length; then the key
        // descriptor (IEEE 802.11-2020 12.7.2): type 2 = RSN, key information (big endian)
        if (d->payload.size() >= 7 && d->payload[1] == 3 && eapol_frames++ == 0) {
            first_key_info = static_cast<std::uint16_t>(d->payload[5] << 8 | d->payload[6]);
        }
        std::array<std::uint8_t, 32> nonce;
        Rng::fill(std::as_writable_bytes(std::span(nonce)));
        const std::size_t n = supplicant.on_eapol(d->payload, nonce, eapol_reply);
        con::write("[join] EAPOL-Key in: drop ");
        con::write_dec(static_cast<std::uint32_t>(supplicant.last_drop()));
        con::write(", reply ");
        con::write_dec(n);
        con::write(" bytes, state ");
        con::write_dec(static_cast<std::uint32_t>(supplicant.state()));
        con::write("\n");
        if (n != 0 && joining->send_data(w::ethertype_eapol, std::span<const std::uint8_t>(eapol_reply.data(), n))) {
            ++eapol_replies;
        }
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
    report("esp_wifi_set_mode(STA)", wifi::esp_wifi_set_mode(wifi::wifi_mode_sta) == 0);
    report("esp_wifi_start returns ESP_OK", wifi::esp_wifi_start() == 0);
    (void)esp_wifi_set_promiscuous_rx_cb(&on_library_frame);
    report("monitor mode (libraries)", esp_wifi_set_promiscuous(true) == 0);
    (void)g_wifi_osi_funcs._read_mac(own_mac.data(), 0);
    kernel.sleep(100);
    datapath.take_over<Adapter>(kernel, main_thread, notify_slot);
    joining.emplace(radio, own_mac);
    Rng::enable();
    {
        const rtos::Tick t0 = kernel.now();
        report("PSK from the passphrase (PBKDF2-SHA1, 4096 iterations)", w::pmk_from_passphrase(passphrase, ssid, pmk));
        con::write("[join] PSK took ");
        con::write_dec(kernel.now() - t0);
        con::write(" ms\n");
    }

    const auto bss = find(ssid);
    report("the own scan finds the configured SSID", bss.has_value());
    if (bss) {
        con::write("[join] BSS ");
        write_mac(bss->bssid);
        con::write(" ch ");
        con::write_dec(bss->channel);
        con::write(" ");
        con::write(w::name(bss->security));
        con::write("\n");
        (void)esp_wifi_set_channel(bss->channel, 0);
        current_channel = bss->channel;
        datapath.receive([](const wifi::RxInfo&, std::span<const std::uint8_t>) {});
        using S = w::Station<Radio>::State;
        // the handshake waits before the join: message 1 follows the association within ms
        supplicant.start(pmk, bss->bssid, own_mac, w::rsn_wpa2_psk_ccmp,
                         std::span<const std::uint8_t>(joining_bss_rsn(*bss)));
        report("join() accepts the BSS", joining->join(*bss, kernel.now()));
        const rtos::Tick start = kernel.now();
        while (kernel.now() - start < 2000 && joining->state() != S::associated && joining->state() != S::failed) {
            (void)datapath.wait(5);
            datapath.receive(on_frame);
            joining->poll(kernel.now());
        }
        con::write("[join] state ");
        con::write_dec(static_cast<std::uint32_t>(joining->state()));
        con::write(", status ");
        con::write_dec(joining->status());
        con::write(", AID ");
        con::write_dec(joining->aid());
        con::write(", after ");
        con::write_dec(kernel.now() - start);
        con::write(" ms, ");
        con::write_dec(radio.sent);
        con::write(" frames sent\n");
        report("associated (status 0)", joining->state() == S::associated);
        // the AP starts the 4-way handshake: message 1 has Pairwise and ACK set, no MIC
        const rtos::Tick associated = kernel.now();
        while (kernel.now() - associated < 3000 && supplicant.state() != w::Supplicant::State::complete &&
               supplicant.state() != w::Supplicant::State::failed && joining->state() == S::associated) {
            (void)datapath.wait(5);
            datapath.receive(on_frame);
        }
        con::write("[join] EAPOL-Key frames ");
        con::write_dec(eapol_frames);
        con::write(", first key information ");
        con::write_hex(first_key_info);
        con::write(", frames from the AP with the retry bit ");
        con::write_dec(retried_frames);
        con::write("\n");
        report("the AP sends 4-way handshake message 1", eapol_frames > 0 && (first_key_info & 0x0188) == 0x0088);
        con::write("[join] handshake after ");
        con::write_dec(kernel.now() - associated);
        con::write(" ms, ");
        con::write_dec(eapol_replies);
        con::write(" replies, group key ID ");
        con::write_dec(supplicant.group().index);
        con::write(", length ");
        con::write_dec(supplicant.group().length);
        con::write("\n");
        report("4-way handshake complete (messages 2 and 4 sent)", supplicant.state() == w::Supplicant::State::complete);
        // an AP that rejected message 4 would deauthenticate (reason 15 or 2) within a second
        const rtos::Tick done = kernel.now();
        while (kernel.now() - done < 2000 && joining->state() == S::associated) {
            (void)datapath.wait(5);
            datapath.receive(on_frame);
        }
        con::write("[join] after two seconds: station state ");
        con::write_dec(static_cast<std::uint32_t>(joining->state()));
        con::write(", reason ");
        con::write_dec(joining->status());
        con::write("\n");
        report("the AP keeps the station for two seconds", joining->state() == S::associated);
        joining->leave();
        kernel.sleep(20);
    }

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
    con::write("\nrto5s Wi-Fi join - ESP32-S3\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(main_thread, {.name = "main", .entry = &main_entry, .stack = main_stack, .priority = 20});
    kernel.start();
}
