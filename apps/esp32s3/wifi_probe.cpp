// SPDX-License-Identifier: MIT
//
// ESP32-S3 Wi-Fi register probe (docs/esp32s3-wifi-open.md, phase 0): Espressif's libraries start
// the station as in esp32s3_wifi_scan, and the firmware records what the hardware does, for the
// behaviour notes in docs/esp32s3-wifi-hw:
//
//   REG <address> <value>         the MAC/WDEV registers the start-up writes (QEMU trace), after
//                                 esp_wifi_start, after the scan and while receiving
//   IRQ <mac 0xC3C> <wdev 0x118> <count>   the interrupt status the libraries' handler sees, per
//                                 window: start and scan, idle, monitor mode, 20 probe requests
//   TXD / RXD <address> <words>   a TX descriptor after the scan, the RX ring while monitoring
//   PKT <type> <len> <bytes>      what the libraries hand to a promiscuous callback
//   TXR <rate> <registers>        the TX registers after a probe request at wifi_phy_rate_t <rate>
//
// Reads only (no register is written by this code); transmits only probe requests (the scan's and
// 20 of its own on channel 6).
// Ends with "SELFTEST RESULT: PASS/FAIL (k/n)". The checks hold on the board (access points in
// range) and in QEMU, whose radio model (patch 0037) receives the frames of ESP32S3_WIFI_RX_PCAP
// (the test gives it one beacon from tools/wifi_frames.py) and writes the sent ones to
// ESP32S3_WIFI_TX_PCAP.
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;

extern "C" {
int esp_wifi_set_promiscuous(bool enable);
int esp_wifi_set_promiscuous_rx_cb(void (*cb)(void* buf, int type));
int esp_wifi_set_channel(std::uint8_t primary, int second);  // WIFI_SECOND_CHAN_NONE = 0
int esp_wifi_80211_tx(int interface, const void* buffer, int len, bool en_sys_seq);
int esp_wifi_config_80211_tx_rate(int interface, int rate);  // wifi_phy_rate_t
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

/// The MAC/WDEV registers the libraries write during esp_wifi_start and a scan (QEMU trace,
/// docs/esp32s3-wifi-hw/mac.md); the interrupt status MAC 0xC3C, WDEV 0x118 and the RNG are not
/// in the list.
constexpr std::array<std::uint32_t, 102> mac_registers{
    0x60033000, 0x60033004, 0x60033020, 0x60033024, 0x6003302c, 0x60033034, 0x60033040, 0x60033044,
    0x60033048, 0x6003304c, 0x60033060, 0x60033064, 0x60033068, 0x6003306c, 0x60033074, 0x60033080,
    0x60033084, 0x60033088, 0x6003309c, 0x600330d8, 0x600330dc, 0x600330e0, 0x600330e4, 0x60033100,
    0x60033104, 0x60033108, 0x6003310c, 0x60033114, 0x60033118, 0x6003311c, 0x60033120, 0x60033124,
    0x60033128, 0x6003312c, 0x60033130, 0x60033134, 0x6003313c, 0x60033140, 0x60033144, 0x60033148,
    0x6003314c, 0x60033150, 0x60033158, 0x6003315c, 0x60033160, 0x60033164, 0x60033168, 0x6003316c,
    0x600332a8, 0x600332ac, 0x600332b8, 0x60033400, 0x60033404, 0x60033408, 0x6003340c, 0x60033410,
    0x60033414, 0x60033418, 0x60033800, 0x60033804, 0x60033808, 0x6003380c, 0x60033810, 0x60033814,
    0x60033840, 0x60033c10, 0x60033c14, 0x60033c18, 0x60033c34, 0x60033c40, 0x60033c54, 0x60033c5c,
    0x60033c60, 0x60033c64, 0x60033c6c, 0x60033c74, 0x60033c78, 0x60033c88, 0x60033c94, 0x60033ca0,
    0x60033d04, 0x60033d08, 0x60033d14, 0x60034100, 0x6003414c, 0x60034198, 0x600341e4, 0x60034230,
    0x6003427c, 0x600342c8, 0x600342f8, 0x600342fc, 0x60034310, 0x60034314, 0x60034318, 0x60035000,
    0x60035024, 0x60035028, 0x6003502c, 0x60035058, 0x60035084, 0x60035094,
};

constexpr std::uint32_t mac_int_status = 0x60033c3c;
constexpr std::uint32_t wdev_int_status = 0x60035118;
constexpr std::uint32_t rx_descriptor = 0x60033088;
constexpr std::uint32_t tx_slot = 0x60033d08;
constexpr std::uint32_t dma_base = 0x3fc00000;

std::uint32_t read(std::uint32_t address) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(address); }

bool in_sram(std::uint32_t a) noexcept { return a >= 0x3fc88000 && a < 0x3fd00000 && (a & 3) == 0; }

unsigned passed = 0;
unsigned failed = 0;

void report(std::string_view name, bool ok) {
    con::write(ok ? "[probe] PASS " : "[probe] FAIL ");
    con::write_dec(passed + failed + 1);
    con::write(" ");
    con::write(name);
    con::write("\n");
    (ok ? passed : failed)++;
}

void hex_line(std::string_view tag, std::uint32_t address, const std::uint32_t* words, unsigned n) {
    con::write(tag);
    con::write(" ");
    con::write_hex(address);
    for (unsigned i = 0; i < n; ++i) {
        con::write(" ");
        con::write_hex(words[i]);
    }
    con::write("\n");
}

void dump_registers(std::string_view when) {
    con::write("[probe] registers ");
    con::write(when);
    con::write("\n");
    for (const std::uint32_t a : mac_registers) {
        const std::uint32_t v = read(a);
        hex_line("REG", a, &v, 1);
    }
    con::flush();
}

/// A descriptor (three words) and the first 64 bytes of its buffer.
void dump_descriptor(std::string_view tag, std::uint32_t d) {
    std::array<std::uint32_t, 3> w{read(d), read(d + 4), read(d + 8)};
    hex_line(tag, d, w.data(), 3);
    if (in_sram(w[1])) {
        std::array<std::uint32_t, 16> b{};
        for (unsigned i = 0; i < b.size(); ++i) {
            b[i] = read(w[1] + 4 * i);
        }
        hex_line("BUF", w[1], b.data(), static_cast<unsigned>(b.size()));
    }
}

// ---- interrupt status, recorded in the Wi-Fi interrupt before the libraries handle it ----------
struct IrqSample {
    std::uint32_t window;  // which phase of the run (see window_names)
    std::uint32_t mac;
    std::uint32_t wdev;
    std::uint32_t count;
};
std::array<IrqSample, 96> irq_samples{};
volatile std::uint32_t window = 0;
constexpr std::array<std::string_view, 4> window_names{"start and scan", "idle, station not connected",
                                                       "monitor mode (RX)", "20 probe requests sent (TX)"};
volatile std::uint32_t irq_distinct = 0;
volatile std::uint32_t irq_overflow = 0;

void observe_interrupt() noexcept {
    const std::uint32_t mac = read(mac_int_status);
    const std::uint32_t wdev = read(wdev_int_status);
    const std::uint32_t n = irq_distinct;
    const std::uint32_t w = window;
    for (std::uint32_t i = 0; i < n; ++i) {
        if (irq_samples[i].window == w && irq_samples[i].mac == mac && irq_samples[i].wdev == wdev) {
            ++irq_samples[i].count;
            return;
        }
    }
    if (n < irq_samples.size()) {
        irq_samples[n] = {w, mac, wdev, 1};
        irq_distinct = n + 1;
    } else {
        irq_overflow = irq_overflow + 1;
    }
}

// ---- promiscuous reception ---------------------------------------------------------------------
volatile std::uint32_t packets = 0;
std::array<std::array<std::uint32_t, 24>, 4> first_packets{};
std::array<int, 4> first_types{};
volatile std::uint32_t first_buffer = 0;  // where the libraries' buffer lies: in the RX ring or a copy

void on_packet(void* buf, int type) {
    const std::uint32_t n = packets;
    if (n < first_packets.size()) {
        const auto* w = static_cast<const std::uint32_t*>(buf);
        for (unsigned i = 0; i < first_packets[n].size(); ++i) {
            first_packets[n][i] = w[i];
        }
        first_types[n] = type;
        if (n == 0) {
            first_buffer = reinterpret_cast<std::uintptr_t>(buf);
        }
    }
    packets = n + 1;
}

void monitor() {
    (void)esp_wifi_set_promiscuous_rx_cb(&on_packet);
    report("promiscuous mode on", esp_wifi_set_promiscuous(true) == 0);
    for (const std::uint8_t ch : {std::uint8_t{1}, std::uint8_t{6}, std::uint8_t{11}}) {
        (void)esp_wifi_set_channel(ch, 0);
        kernel.sleep(1000);
    }
    {
        // the RX ring as the hardware sees it now: from the register on, up to 40 descriptors
        Kernel::Lock lock;
        std::uint32_t d = dma_base | (read(rx_descriptor) & 0xfffffu);  // the register holds 20 bits
        con::write("[probe] RX ring from MAC 0x088\n");
        for (unsigned i = 0; i < 40 && in_sram(d); ++i) {
            dump_descriptor("RXD", d);
            d = read(d + 8);
        }
    }
    dump_registers("while monitoring");
    (void)esp_wifi_set_promiscuous(false);
    report("monitor mode receives frames", packets > 0);
    con::write("[probe] promiscuous callbacks: ");
    con::write_dec(packets);
    con::write(", first buffer at ");
    con::write_hex(first_buffer);
    con::write("\n");
    for (unsigned i = 0; i < first_packets.size() && i < packets; ++i) {
        con::write("PKT type ");
        con::write_dec(static_cast<std::uint32_t>(first_types[i]));
        hex_line("", i, first_packets[i].data(), static_cast<unsigned>(first_packets[i].size()));
    }
}

void print_interrupts() {
    con::write("[probe] interrupt status (MAC 0xC3C, WDEV 0x118, count), overflow ");
    con::write_dec(irq_overflow);
    con::write("\n");
    for (std::uint32_t win = 0; win < window_names.size(); ++win) {
        con::write("[probe] window ");
        con::write_dec(win);
        con::write(": ");
        con::write(window_names[win]);
        con::write("\n");
        for (std::uint32_t i = 0; i < irq_distinct; ++i) {
            if (irq_samples[i].window == win) {
                std::array<std::uint32_t, 2> w{irq_samples[i].wdev, irq_samples[i].count};
                hex_line("IRQ", irq_samples[i].mac, w.data(), 2);
            }
        }
    }
}

/// 20 probe requests (wildcard SSID, 1/2/5.5/11 Mb/s), the frame a scan sends, through the raw TX
/// path; RX stays as the idle station has it. One every 100 ms.
void transmit(const std::uint8_t* mac) {
    std::array<std::uint8_t, 24 + 2 + 6> frame{
        0x40, 0x00, 0x00, 0x00,                          // probe request, duration
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff,              // DA broadcast
        0, 0, 0, 0, 0, 0,                                // SA: the station
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff,              // BSSID wildcard
        0x00, 0x00,                                      // sequence (the libraries fill it)
        0x00, 0x00,                                      // SSID: wildcard
        0x01, 0x04, 0x02, 0x04, 0x0b, 0x16,              // supported rates
    };
    for (unsigned i = 0; i < 6; ++i) {
        frame[10 + i] = mac[i];
    }
    // wifi_phy_rate_t (esp_wifi_types_generic.h, no HE on the S3): 1, 2, 5.5, 11 Mb/s long and
    // short preamble, the OFDM rates, MCS 0/3/7 with long and short guard interval
    constexpr std::array<std::uint8_t, 20> rates{0x00, 0x01, 0x02, 0x03, 0x05, 0x06, 0x07, 0x0B, 0x0F, 0x0A,
                                                 0x0E, 0x09, 0x0D, 0x08, 0x0C, 0x10, 0x13, 0x17, 0x18, 0x1F};
    // the TX registers each frame leaves behind (docs/esp32s3-wifi-hw/mac.md): MAC 0xD04, the
    // slot MAC 0xD08 and queue 0's PLCP words MAC2 0x2F8, 0x2FC, 0x310, 0x314, 0x318
    constexpr std::array<std::uint32_t, 7> tx_registers{0x60033d04, 0x60033d08, 0x600342f8, 0x600342fc,
                                                        0x60034310, 0x60034314, 0x60034318};
    unsigned ok = 0;
    for (unsigned i = 0; i < rates.size(); ++i) {
        (void)esp_wifi_config_80211_tx_rate(wifi::wifi_if_sta, rates[i]);
        ok += esp_wifi_80211_tx(wifi::wifi_if_sta, frame.data(), static_cast<int>(frame.size()), true) == 0 ? 1u : 0u;
        kernel.sleep(100);
        std::array<std::uint32_t, tx_registers.size()> v{};
        for (unsigned r = 0; r < v.size(); ++r) {
            v[r] = read(tx_registers[r]);
        }
        hex_line("TXR", rates[i], v.data(), static_cast<unsigned>(v.size()));
    }
    report("20 probe requests queued at 20 rates (esp_wifi_80211_tx)", ok == 20);
}

Kernel::Thread main_thread;
alignas(16) std::array<std::byte, 16384> main_stack;

void main_entry(void*) {
    Adapter::start(kernel);
    Adapter::set_interrupt_observer(&observe_interrupt);

    const wifi::wpa_crypto_funcs_t crypto{.size = sizeof(wifi::wpa_crypto_funcs_t), .version = wifi::crypto_version};
    const wifi::wifi_init_config_t config = wifi::default_init_config(&g_wifi_osi_funcs, crypto);
    report("esp_wifi_init_internal returns ESP_OK", wifi::esp_wifi_init_internal(&config) == 0);
    (void)wifi::esp_wifi_internal_set_log_level(static_cast<int>(WifiConfig::log_level));
    report("esp_supplicant_init returns ESP_OK", wifi::esp_supplicant_init() == 0);
    kernel.sleep(100);

    report("esp_wifi_set_mode(STA)", wifi::esp_wifi_set_mode(wifi::wifi_mode_sta) == 0);
    report("esp_wifi_start returns ESP_OK", wifi::esp_wifi_start() == 0);
    kernel.sleep(100);
    dump_registers("after esp_wifi_start");

    report("blocking scan", wifi::esp_wifi_scan_start(nullptr, true) == 0);
    std::uint16_t count = 0;
    (void)wifi::esp_wifi_scan_get_ap_num(&count);
    con::write("[probe] ");
    con::write_dec(count);
    con::write(" access points\n");
    report("the scan finds an access point", count >= 1);
    dump_registers("after the scan");
    {
        const std::uint32_t slot = read(tx_slot);
        hex_line("[probe] TX slot MAC 0xD08", tx_slot, &slot, 1);
        dump_descriptor("TXD", dma_base | (slot & 0xfffffu));
    }

    window = 1;
    kernel.sleep(2000);
    window = 2;
    monitor();
    window = 3;
    (void)esp_wifi_set_channel(6, 0);
    std::uint8_t mac[6];
    (void)g_wifi_osi_funcs._read_mac(mac, 0);
    transmit(mac);
    kernel.sleep(200);
    window = 4;
    print_interrupts();
    std::uint32_t tx_done = 0;
    for (std::uint32_t i = 0; i < irq_distinct; ++i) {
        if (irq_samples[i].window == 3 && (irq_samples[i].mac & (1u << 7)) != 0) {
            tx_done += irq_samples[i].count;
        }
    }
    report("a TX done interrupt (MAC 0xC3C bit 7) per probe request", tx_done >= 20);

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
    con::write("\nrto5s Wi-Fi register probe - ESP32-S3\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(main_thread, {.name = "main", .entry = &main_entry, .stack = main_stack, .priority = 20});
    kernel.start();
}
