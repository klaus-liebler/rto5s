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
// After the scan it calls the PHY paths the start-up does not take (exercise_phy_paths), for the
// phase-4 trace check (esp32s3_wifi_phy_trace_qemu, libphy against the own PHY code).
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
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"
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

// PHY functions the start-up and the scan do not reach (libphy's in esp32s3_wifi_radio_libphy, the
// own ones in esp32s3_wifi_radio): exercise_phy_paths calls them, so that the trace check compares
// them too.
extern "C" {
void chip_v7_set_chan_offset(std::int16_t offset_khz) noexcept;
void chip_v7_set_chan_ana(std::uint8_t channel) noexcept;
std::int16_t rfpll_cap_correct(std::uint8_t debug, std::uint8_t stored) noexcept;
std::uint16_t read_pll_cap() noexcept;
void ram_write_pll_cap(std::uint16_t cap) noexcept;
void pll_cap_mem_update(std::int16_t delta) noexcept;
void get_rf_freq_cap(std::uint16_t mhz, std::int16_t offset_khz, std::uint8_t* divider, std::uint8_t* out) noexcept;
void write_freq_mem_all(const std::uint8_t* data) noexcept;
void phy_i2c_bbtop_wakeup() noexcept;
void bias_reg_set(std::uint8_t on) noexcept;
void ram_txpwr_cal_track(std::uint8_t bt, std::uint8_t apply, std::uint8_t debug) noexcept;
void ulp_code_track(std::uint8_t debug) noexcept;
void ram_phy_close_rf() noexcept;
void ram_phy_wakeup_init() noexcept;
void chan14_mic_enable(std::uint8_t on, std::int8_t power) noexcept;
void phy_set_most_tpw(std::int8_t power) noexcept;
void phy_enable_low_rate() noexcept;
int read_hw_noisefloor() noexcept;
void get_iq_value(std::int8_t* out, std::uint16_t iq, std::uint8_t wide) noexcept;
std::uint8_t ram_set_chan_cal_interp(const std::int8_t* at, std::uint8_t channel) noexcept;
std::uint16_t get_bias_ref_code() noexcept;
std::uint32_t phy_get_vdd33() noexcept;
void ram_i2c_master_reset() noexcept;
void rx_11b_opt(unsigned on) noexcept;
void start_tx_tone_step(unsigned on1, int step1, unsigned attenuation1, unsigned on2, int step2,
                        unsigned attenuation2) noexcept;
void phy_freq_correct(unsigned on, std::int16_t offset) noexcept;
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

/// The PHY paths the start-up and the scan do not take (docs/esp32s3-wifi-open.md, phase 4: the
/// trace check compares libphy's and the own functions on them): frequency offsets, the PLL
/// capacitor's correction from each comparator state and with the stored value, the capacitor of
/// a frequency, the frequency memory moved and written back. Ends on the channel it started on,
/// with the frequency memory as before. Results as "PHYPARAM paths-result" lines.
/// The analog block 103 after a power-down (its registers 4 and 6 read 16), the bias block off and
/// on, and the tracking with temperatures that make it act: the PLL capacitor (10 degrees since its
/// calibration, its register 6 off the stored value), the ULP code (13 down since the start, twice:
/// unchanged the second time, 17 up), the TX power of Wi-Fi and Bluetooth (30 up, with the fixed
/// references of init_mode 1 and 16 too, and temperatures beyond the clamping range).
void exercise_i2c_and_tracking() {
    namespace pp = wifi::phy_param_field;
    namespace rom = wifi::phy_rom;
    phy_i2c_bbtop_wakeup();
    rom::i2c_write(103, 0, 4, 16);
    rom::i2c_write(103, 0, 6, 16);
    phy_i2c_bbtop_wakeup();
    bias_reg_set(0);
    bias_reg_set(1);
    const auto temperature = pp::get<std::int16_t>(pp::temperature);
    const std::uint8_t track_rfpll = phy_param[0x09C];
    const std::uint8_t track_bt = phy_param[0x09D];
    const std::uint8_t mode = phy_param[pp::init_mode];
    phy_param[0x09C] = 1;
    phy_param[0x09D] = 1;
    pp::put<std::int16_t>(pp::temperature_track, static_cast<std::int16_t>(temperature - 10));
    ram_write_pll_cap(static_cast<std::uint16_t>(read_pll_cap() - 6));
    pp::put<std::int16_t>(pp::temperature_reference_track, static_cast<std::int16_t>(temperature - 30));
    wifi::phy_param_track_tot(true, true);  // also reads the temperature again
    pp::put<std::int16_t>(pp::temperature, static_cast<std::int16_t>(temperature + 30));
    ram_txpwr_cal_track(0, 0, 0);
    ram_txpwr_cal_track(0, 1, 1);
    ram_txpwr_cal_track(1, 1, 1);
    phy_param[pp::init_mode] = 1;
    pp::put<std::int16_t>(pp::temperature_init, static_cast<std::int16_t>(temperature - 20));
    pp::put<std::int16_t>(pp::temperature, static_cast<std::int16_t>(temperature - 10));
    ram_txpwr_cal_track(0, 1, 0);
    phy_param[pp::init_mode] = 16;
    pp::put<std::int16_t>(pp::temperature_init + 2, static_cast<std::int16_t>(temperature + 40));
    ram_txpwr_cal_track(1, 1, 0);
    phy_param[pp::init_mode] = mode;
    std::array<std::uint8_t, 8> bounds{};  // the clamping ranges 0x0AE..0x0B4, made distinct
    std::memcpy(bounds.data(), phy_param + 0x0AE, bounds.size());
    pp::put<std::int16_t>(0x0AE, -30);
    pp::put<std::int16_t>(0x0B0, 100);
    pp::put<std::int16_t>(0x0B2, -20);
    pp::put<std::int16_t>(0x0B4, 90);
    for (const int t : {-200, 300, -200}) {
        pp::put<std::int16_t>(pp::temperature, static_cast<std::int16_t>(t));
        ram_txpwr_cal_track(0, 1, 0);
        ram_txpwr_cal_track(1, 1, 0);
    }
    std::memcpy(phy_param + 0x0AE, bounds.data(), bounds.size());
    const std::uint8_t ulp_init = phy_param[0x09F];
    phy_param[0x09F] = 20;  // a start code the steps stay above
    pp::put<std::int16_t>(pp::temperature_track,
                          static_cast<std::int16_t>(pp::get<std::int16_t>(pp::temperature_copy) - 13));
    ulp_code_track(1);
    ulp_code_track(0);
    pp::put<std::int16_t>(pp::temperature_track,
                          static_cast<std::int16_t>(pp::get<std::int16_t>(pp::temperature_copy) + 17));
    ulp_code_track(0);
    phy_param[0x09F] = ulp_init;
    phy_param[pp::init_mode] = mode;
    phy_param[0x09C] = track_rfpll;
    phy_param[0x09D] = track_bt;
    pp::put<std::int16_t>(pp::temperature, temperature);
}

/// The RF closed and woken up again (as esp_phy's phy_disable/phy_enable), channel 14 with its
/// spectral mask, the power limit, the 11b options off and on, the tone generator's two tones with
/// fine steps, the frequency correction beyond +-100 both ways, the I2C master's reset, and the
/// helpers that return values (printed as "PHYPARAM api-result").
void exercise_registers_and_interface() {
    namespace pp = wifi::phy_param_field;
    const auto channel = static_cast<std::uint8_t>(phy_param[pp::channel]);
    volatile auto* const bb_cfg = reinterpret_cast<volatile std::uint32_t*>(0x6002'6010);
    *bb_cfg = *bb_cfg & ~0x000F'000Bu;  // set again by the wake-up (btbb_wifi_bb_cfg2)
    ram_phy_close_rf();
    wifi::phy_xpd_tsens();
    ram_phy_wakeup_init();
    chan14_mic_enable(1, 60);
    (void)wifi::phy_change_channel(2484, 1, 0, 0);
    (void)wifi::phy_change_channel(2412, 1, 0, 0);
    chan14_mic_enable(1, 20);
    (void)wifi::phy_change_channel(2484, 1, 0, 0);
    chan14_mic_enable(0, 0);
    (void)wifi::phy_change_channel(2407 + 5 * channel, 1, 0, 0);
    const auto limit = static_cast<std::int8_t>(phy_param[pp::tx_power_limit]);
    phy_set_most_tpw(static_cast<std::int8_t>(limit - 8));
    phy_set_most_tpw(limit);
    phy_enable_low_rate();
    wifi::phy_wifi_enable_set(0);
    wifi::phy_wifi_enable_set(1);
    rx_11b_opt(0);
    rx_11b_opt(1);
    volatile auto* const tone = reinterpret_cast<volatile std::uint32_t*>(0x6000'6040);
    const std::uint32_t tone_word = *tone;
    *tone = tone_word | 0x2000'0000u;
    start_tx_tone_step(1, -37, 5, 1, 22, 9);
    *tone = tone_word & ~0x2000'0000u;
    start_tx_tone_step(0, 13, 3, 1, -7, 2);
    start_tx_tone_step(0, 0, 0, 0, 0, 0);
    phy_freq_correct(1, 300);
    phy_freq_correct(1, -300);
    phy_freq_correct(1, 17);
    phy_freq_correct(0, 0);
    ram_i2c_master_reset();
    std::array<std::int8_t, 4> iq{};
    get_iq_value(iq.data(), 0x0FE5, 1);
    get_iq_value(iq.data() + 2, 0x0405, 0);
    constexpr std::int8_t at[3] = {12, -7, 30};
    std::uint32_t interp = 0;
    for (std::uint8_t ch = 1; ch <= 14; ++ch) {
        interp = interp * 31 + ram_set_chan_cal_interp(at, ch);
    }
    con::write("PHYPARAM api-result ");
    con::write_hex(static_cast<std::uint32_t>(read_hw_noisefloor()));
    con::write(" ");
    con::write_hex(static_cast<std::uint32_t>(static_cast<std::uint8_t>(iq[0])) << 24 |
                   static_cast<std::uint32_t>(static_cast<std::uint8_t>(iq[1])) << 16 |
                   static_cast<std::uint32_t>(static_cast<std::uint8_t>(iq[2])) << 8 |
                   static_cast<std::uint8_t>(iq[3]));
    con::write(" ");
    con::write_hex(interp);
    con::write(" ");
    con::write_hex(get_bias_ref_code());
    con::write(" ");
    con::write_hex(phy_get_vdd33());
    con::write("\n");
}

void exercise_phy_paths() {
    std::array<std::uint32_t, 12> results{};
    std::size_t n = 0;
    chip_v7_set_chan_offset(37);
    chip_v7_set_chan_offset(-1234);
    chip_v7_set_chan_offset(0);
    results[n++] = static_cast<std::uint16_t>(rfpll_cap_correct(1, 0));
    const std::uint16_t cap = read_pll_cap();
    ram_write_pll_cap(static_cast<std::uint16_t>(cap - 6));
    results[n++] = static_cast<std::uint16_t>(rfpll_cap_correct(1, 0));
    ram_write_pll_cap(static_cast<std::uint16_t>(cap + 8));
    results[n++] = static_cast<std::uint16_t>(rfpll_cap_correct(1, 0));
    results[n++] = static_cast<std::uint16_t>(rfpll_cap_correct(0, 1));
    pll_cap_mem_update(5);
    pll_cap_mem_update(-5);
    std::array<std::uint8_t, 16> divider{};
    std::array<std::uint8_t, 2> band{};
    get_rf_freq_cap(2442, 100, divider.data(), band.data());
    results[n++] = static_cast<std::uint32_t>(band[0]) << 8 | band[1];
    results[n++] = static_cast<std::uint32_t>(divider[0]) << 16 | static_cast<std::uint32_t>(divider[1]) << 8 | divider[2];
    // the frequency memory read out (0x0C4 entry, 0x0C0 data) and written back through
    // write_freq_mem_all, whose bytes ROM rom_phy_byte_to_word joins (byte 0 lowest)
    static std::array<std::uint8_t, 85 * 8> memory{};
    volatile auto* const control = reinterpret_cast<volatile std::uint32_t*>(0x6000'E0C4);
    volatile auto* const data = reinterpret_cast<volatile std::uint32_t*>(0x6000'E0C0);
    for (std::size_t i = 0; i < 85; ++i) {
        for (std::size_t w = 0; w < 2; ++w) {
            *control = (*control & 0xFFFF'FF00u) | static_cast<std::uint8_t>(i * 3 + w);
            const std::uint32_t word = *data;
            for (std::size_t b = 0; b < 4; ++b) {
                memory[i * 8 + w * 4 + b] = static_cast<std::uint8_t>(word >> (8 * b));
            }
        }
    }
    write_freq_mem_all(memory.data());
    chip_v7_set_chan_ana(static_cast<std::uint8_t>(phy_param[wifi::phy_param_field::channel]));
    exercise_i2c_and_tracking();
    exercise_registers_and_interface();
    con::write("PHYPARAM paths-result");
    for (std::size_t i = 0; i < n; ++i) {
        con::write(" ");
        con::write_hex(results[i]);
    }
    con::write("\n");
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
    exercise_phy_paths();
    dump_phy_param("paths");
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
