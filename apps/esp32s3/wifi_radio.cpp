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
//   - neither libnet80211 nor libpp is in the image,
//   - modem sleep (wifi::Radio::set_receiver, the station's power save): the RF closed and the
//     modem clocks gated (the MAC receives nothing then; QEMU models the gate), woken again 30
//     times; after every wake-up the beacons of the tuned
//     channel arrive again (the RF PLL back on the channel, the receive list reloaded: QEMU hears a
//     beacon only on its channel), a frame sent while asleep wakes the radio and completes.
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
#include "rtos/port/esp32s3/wifi/radio.hpp"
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
void set_rx_sense(std::int8_t level) noexcept;
void phy_11p_set(std::uint8_t on, std::uint8_t half) noexcept;
void spur_coef_cfg_new(std::int8_t channel, std::int8_t bandwidth, std::uint8_t force, std::uint8_t mode,
                       std::uint16_t mask, std::uint16_t freq, std::uint8_t search) noexcept;
int rf_cal_data_backup(std::uint8_t* data) noexcept;
void phy_rfcal_data_sub(std::uint8_t* data, std::uint8_t to_data) noexcept;
int phy_rfcal_data_check(int compare, std::uint8_t* data, const std::uint8_t* init, int version) noexcept;
int phy_rfcal_data_check_value(const std::uint8_t* data, std::uint8_t* scratch, std::uint8_t compare) noexcept;
void phy_get_mac_addr(std::uint8_t* mac) noexcept;
std::uint8_t txiq_set_reg(std::int8_t value, std::uint8_t phase) noexcept;
std::uint8_t rxiq_set_reg(std::int8_t value, std::uint8_t phase) noexcept;
// the functions phy_get_romfunc_addr puts into the ROM's table (offset, function)
void ram_temp_to_power();
void ram_pll_vol_cal();
void ram_wifi_set_tx_gain();
void ram_wifi_get_tx_gain();
void ram_bt_get_tx_gain();
void ram_get_i2c_hostid();
void ram_wifi_tx_dig_gain();
void ram_disable_wifi_agc();
void ram_enable_wifi_agc();
void ram_read_sar2_code();
void ram_fe_i2c_reg_renew();
void ram_bt_track_tx_power();
void ram_wifi_track_tx_power();
void ram_tsens_code_read();
void ram_tsens_temp_read();
void ram_set_pbus_reg();
void ram_phy_dis_hw_set_freq();
void ram_phy_en_hw_set_freq();
void ram_set_noise_floor();
void ram_bt_set_tx_gain();
void ram_chip_i2c_writeReg();
void ram_chip_i2c_readReg();
void ram_phy_i2c_init1();
void ram_iq_est_enable();
void ram_set_txcap_reg();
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

/// The calibration data's checksum, backup and comparison, the MAC address, the RX sensitivity,
/// 802.11p and the spur filters with other arguments than the start's; state restored after.
void exercise_storage_and_features() {
    namespace pp = wifi::phy_param_field;
    const auto channel = static_cast<std::uint8_t>(phy_param[pp::channel]);
    static std::array<std::uint8_t, 0x2F4> data{};
    std::array<std::uint8_t, 96> scratch{};
    (void)rf_cal_data_backup(data.data());
    (void)phy_rfcal_data_check(0, data.data(), nullptr, 711);
    const int same = phy_rfcal_data_check(1, data.data(), nullptr, 711);
    data[100] ^= 0x10;
    const int changed = phy_rfcal_data_check(1, data.data(), nullptr, 711);
    data[100] ^= 0x10;
    (void)phy_rfcal_data_check_value(data.data(), scratch.data(), 0);
    phy_param[pp::txdc_table + 2] = static_cast<std::uint8_t>(phy_param[pp::txdc_table + 2] + 7);
    phy_param[pp::txcap + 8] = static_cast<std::uint8_t>(phy_param[pp::txcap + 8] + 6);
    phy_param[pp::pwctrl_step + 1] = static_cast<std::uint8_t>(phy_param[pp::pwctrl_step + 1] - 5);
    phy_param[pp::bt_txiq] = static_cast<std::uint8_t>(phy_param[pp::bt_txiq] ^ 0x3F);
    const int differ = phy_rfcal_data_check_value(data.data(), scratch.data(), 1);
    phy_rfcal_data_sub(data.data(), 0);
    std::array<std::uint8_t, 6> mac{};
    phy_get_mac_addr(mac.data());
    std::uint32_t mac_hash = 0;
    for (const auto b : mac) {
        mac_hash = mac_hash * 131 + b;
    }
    // the levels at the boundaries, with the noise floor set to -381 (AGC 0x08C bits 0..11 =
    // 0xA0C; t = 2 level + 190), then restored
    volatile auto* const nf_reg = reinterpret_cast<volatile std::uint32_t*>(0x6001'C08C);
    const std::uint32_t nf_word = *nf_reg;
    *nf_reg = (nf_word & ~0xFFFu) | 0xA0Cu;
    for (const std::int8_t level : {20, -60, 100, -128, 7, -79, -78, -89, -88, -94, -96, -95, -86, -85, -92, -93, 0}) {
        set_rx_sense(level);
    }
    *nf_reg = nf_word;
    const std::uint8_t rc = phy_param[0x166];
    for (const std::uint8_t m : {0, 7, 13, 21, 40, 63}) {
        phy_param[0x166] = m;
        phy_11p_set(1, 0);
        phy_11p_set(1, 1);
    }
    phy_param[0x166] = rc;
    phy_11p_set(0, 0);
    const auto ch = static_cast<std::int8_t>(channel);
    spur_coef_cfg_new(ch, 2, 1, 0, static_cast<std::uint16_t>(0xC000u | 1u << (channel - 1)), 2440, 1);
    spur_coef_cfg_new(ch, 1, 0, 2, 0x4000u, 2450, 0);
    spur_coef_cfg_new(ch, 1, 1, 1, 0, 0, 0);
    spur_coef_cfg_new(ch, 1, 1, 2, 0, 0, 0);
    // the IQ correction registers' limits (FE 0x07C restored after)
    volatile auto* const iq_reg = reinterpret_cast<volatile std::uint32_t*>(0x6000'607C);
    const std::uint32_t iq_word = *iq_reg;
    std::uint32_t iq_values = 0;
    for (const std::int8_t v : {14, 15, 16, -16, 30, 31, 32, -32, 100, -100}) {
        iq_values = iq_values * 33 + txiq_set_reg(v, 1) + 7u * txiq_set_reg(v, 0);
        iq_values = iq_values * 33 + rxiq_set_reg(v, 1) + 7u * rxiq_set_reg(v, 0);
    }
    *iq_reg = iq_word;
    // the ROM table entries phy_get_romfunc_addr sets
    using Entry = void (*)();
    struct TableEntry {
        unsigned offset;
        Entry function;
    };
    const TableEntry entries[] = {
        {0x144, ram_temp_to_power},       {0x208, ram_pll_vol_cal},         {0x264, ram_wifi_set_tx_gain},
        {0x228, ram_wifi_get_tx_gain},    {0x218, ram_bt_get_tx_gain},      {0x15C, ram_get_i2c_hostid},
        {0x268, reinterpret_cast<Entry>(&ram_txpwr_cal_track)},  {0x224, ram_wifi_tx_dig_gain},    {0x008, ram_disable_wifi_agc},
        {0x00C, ram_enable_wifi_agc},     {0x128, ram_read_sar2_code},      {0x22C, ram_fe_i2c_reg_renew},
        {0x20C, reinterpret_cast<Entry>(&ram_write_pll_cap)},    {0x288, ram_bt_track_tx_power},   {0x28C, ram_wifi_track_tx_power},
        {0x1E4, ram_tsens_code_read},     {0x258, ram_tsens_temp_read},     {0x0C8, ram_set_pbus_reg},
        {0x204, ram_phy_dis_hw_set_freq}, {0x200, ram_phy_en_hw_set_freq},  {0x080, ram_set_noise_floor},
        {0x270, ram_bt_set_tx_gain},      {0x18C, ram_chip_i2c_writeReg},   {0x16C, ram_chip_i2c_readReg},
        {0x254, ram_phy_i2c_init1},       {0x234, reinterpret_cast<Entry>(&ram_i2c_master_reset)}, {0x0FC, reinterpret_cast<Entry>(&ram_set_chan_cal_interp)},
        {0x054, reinterpret_cast<Entry>(&spur_coef_cfg_new)},    {0x100, ram_set_txcap_reg},       {0x0F0, ram_iq_est_enable},
    };
    unsigned table_ok = 0;
    for (const auto& e : entries) {
        table_ok += static_cast<void* const*>(g_phyFuns)[e.offset / 4] == reinterpret_cast<void*>(e.function);
    }
    (void)wifi::phy_change_channel(2407 + 5 * channel, 1, 0, 0);
    con::write("PHYPARAM storage-result ");
    con::write_hex(static_cast<std::uint32_t>(same) << 16 | static_cast<std::uint32_t>(changed) << 8 |
                   static_cast<std::uint32_t>(differ));
    con::write(" ");
    con::write_hex(mac_hash);
    con::write(" ");
    std::uint32_t checksum;
    std::memcpy(&checksum, data.data() + 0x2F0, sizeof checksum);
    con::write_hex(checksum);
    con::write(" ");
    con::write_hex(iq_values);
    con::write(" ");
    con::write_hex(table_ok);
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
    exercise_storage_and_features();
    con::write("PHYPARAM paths-result");
    for (std::size_t i = 0; i < n; ++i) {
        con::write(" ");
        con::write_hex(results[i]);
    }
    con::write("\n");
}

/// Modem sleep as the station's power save drives it (rtos::wifi::Link through wifi::Radio): the
/// receiver off for 30 ms and on again, 30 times, on the channel of the simulated access point.
void exercise_modem_sleep() {
    using Radio = wifi::Radio<decltype(datapath), Adapter>;
    static Radio radio{datapath};
    const auto found = table.sorted();
    const std::uint8_t channel = found.empty() ? 1 : found[0].channel;
    (void)radio.set_channel(channel);
    current_channel = channel;
    std::uint32_t heard = 0;
    const auto count = [&](std::span<const std::uint8_t> f, std::int8_t, std::uint32_t) {
        heard += f.size() > 36 && f[0] == 0x80 ? 1 : 0;
    };
    for (rtos::Tick t = 0; t < 50; t += 10) {
        (void)datapath.wait(10);
        (void)radio.receive(count);
    }
    report("beacons arrive on the access point's channel before the modem sleep", heard > 0);

    constexpr unsigned cycles = 30;
    volatile auto* const clk_en = reinterpret_cast<volatile std::uint32_t*>(wifi::hw::wifi_clk_en);
    unsigned refused = 0;
    unsigned gated = 0;   // the modem clocks off while asleep
    unsigned silent = 0;  // nothing delivered while asleep
    unsigned heard_after = 0;
    for (unsigned c = 0; c < cycles; ++c) {
        refused += radio.set_receiver(false) ? 0 : 1;
        gated += (*clk_en & wifi::hw::clk_wifi_bt_common) == 0 ? 1 : 0;
        datapath.receive([](const wifi::RxInfo&, std::span<const std::uint8_t>) {});  // before the gate
        std::size_t while_asleep = 0;  // what the MAC itself delivers without its clocks
        for (rtos::Tick t = 0; t < 30; t += 10) {
            (void)datapath.wait(10);
            while_asleep += datapath.receive([](const wifi::RxInfo&, std::span<const std::uint8_t>) {});
        }
        silent += while_asleep == 0 ? 1 : 0;
        refused += radio.set_receiver(true) ? 0 : 1;
        heard = 0;
        for (rtos::Tick t = 0; t < 60 && heard == 0; t += 5) {
            (void)datapath.wait(5);
            (void)radio.receive(count);
        }
        heard_after += heard > 0 ? 1 : 0;
    }
    report("the receiver goes off and on 30 times without a refusal, gated modem clocks, nothing received while off",
           refused == 0 && gated == cycles && silent == cycles);
    report("after every wake-up the access point's beacons arrive again", heard_after == cycles);

    const std::uint32_t acknowledged = datapath.tx_stats().acknowledged;
    (void)radio.set_receiver(false);
    std::array<std::uint8_t, 80> request{};
    const std::size_t len = w::build_probe_request(request, Adapter::mac_address(0), "", 0x0F00);
    const bool queued = radio.transmit(std::span<const std::uint8_t>(request.data(), len));
    for (unsigned waited = 0; waited < 10 && !radio.tx_idle(); ++waited) {
        (void)datapath.wait(2);
    }
    report("a frame sent while asleep wakes the radio and completes",
           queued && !radio.asleep() && radio.tx_idle() && datapath.tx_stats().acknowledged == acknowledged + 1);

    const auto& st = radio.stats();
    con::write("[radio] modem sleep: ");
    con::write_dec(st.sleeps);
    con::write(" sleeps, ");
    con::write_dec(st.wakes);
    con::write(" wakes, wake-up max ");
    con::write_dec(st.wake_us_max);
    con::write(" us, sleep max ");
    con::write_dec(st.sleep_us_max);
    con::write(" us (emulator: instructions, not hardware time)\n");
}

Kernel::Thread main_thread;
alignas(16) std::array<std::byte, 8192> main_stack;

void main_entry(void*) {
    Adapter::start(kernel);
    dump_phy_param("initial");  // the start values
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
    exercise_modem_sleep();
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
