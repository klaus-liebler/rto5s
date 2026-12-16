// SPDX-License-Identifier: MIT
//
// The ESP32-S3 Wi-Fi MAC encodings of mac_format.hpp against measured values
// (docs/esp32s3-wifi-hw/dma.md): the RX descriptor and header words the board produced, and the
// TX registers Espressif's libraries leave behind after a 32-byte probe request at each rate
// (apps/esp32s3/wifi_probe.cpp, lines "TXR": rate, MAC 0xD04, MAC 0xD08, MAC2 0x2F8, 0x2FC,
// 0x310, 0x314, 0x318).
#include <gtest/gtest.h>

#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/mac_format.hpp"
#include "rtos/port/esp32s3/wifi/phy_format.hpp"

namespace {

namespace mf = rtos::port::esp32s3::wifi::mac_format;

TEST(Esp32s3WifiMac, DescriptorWords) {
    EXPECT_EQ(mf::rx_ready(1600), 0x80640640u);  // the libraries' empty RX descriptor (board)
    // filled descriptors seen on the board: owner still set, end of frame and the length
    EXPECT_TRUE(mf::rx_filled(0xC0228640u));
    EXPECT_TRUE(mf::rx_filled(0x40031050u));
    EXPECT_FALSE(mf::rx_filled(0x80640640u));
    // a 32-byte frame: 36 bytes with FCS, as the libraries' descriptor length (QEMU pcap, board)
    EXPECT_EQ(mf::tx_word0(32), 0xC0024024u);
    EXPECT_EQ((mf::tx_word0(45) >> 12) & 0xFFF, 0x31u);  // the scan's probe request: length 49
}

TEST(Esp32s3WifiMac, RxHeaderFromTheBoard) {
    // a beacon in monitor mode (board run 2, 2026-12-14): -94 dBm, 1 Mb/s, 289 bytes with FCS
    constexpr std::array<std::uint32_t, 12> w{0x812120A2, 0x00000000, 0x8C010000, 0x00503033, 0xFF3EFCAB, 0x5200009F,
                                              0x00000000, 0x15F00000, 0x00000000, 0x00000000, 0x00000000, 0x00121121};
    constexpr mf::RxHeader h = mf::parse_rx_header(w);
    EXPECT_EQ(h.rssi_dbm, -94);
    EXPECT_EQ(h.rate, 0);
    EXPECT_EQ(h.sig_mode, 0);
    EXPECT_EQ(h.timestamp_us, 0x00503033u);
    EXPECT_EQ(h.noise_floor_dbm, -97);
    EXPECT_EQ(h.length, 289);
    EXPECT_EQ(h.rx_state, 0);
    EXPECT_FALSE(h.for_station);
    EXPECT_EQ(mf::rx_frame_bytes(h, 1600), 285u);
}

TEST(Esp32s3WifiMac, RxFrameBytesRejectsWhatTheLibrariesDrop) {
    mf::RxHeader h{};
    h.length = 100;
    EXPECT_EQ(mf::rx_frame_bytes(h, 1600), 96u);
    h.rx_state = 245;  // accepted by wDev_ProcessRxSucData
    EXPECT_EQ(mf::rx_frame_bytes(h, 1600), 96u);
    h.rx_state = 1;
    EXPECT_EQ(mf::rx_frame_bytes(h, 1600), 0u);
    h.rx_state = 0;
    h.length = 1600 - 48 + 1;  // does not fit behind the header
    EXPECT_EQ(mf::rx_frame_bytes(h, 1600), 0u);
    h.length = 4;  // FCS only
    EXPECT_EQ(mf::rx_frame_bytes(h, 1600), 0u);
}

struct TxRow {
    std::uint8_t rate;
    std::uint32_t slot;   // MAC 0xD08 (offset in bits 19..0)
    std::uint32_t plcp1;  // MAC2 0x2F8
    std::uint32_t htsig;  // MAC2 0x310
    std::uint32_t p314;   // MAC2 0x314
};

// QEMU traces of the libraries (2026-12-14), all 28 rates the S3 has
constexpr std::array<TxRow, 28> measured{{
    {0x00, 0x00696CB8, 0x20000024, 0x00400024, 0x00400020}, {0x01, 0x00696CB8, 0x20001024, 0x10400024, 0x00400060},
    {0x02, 0x00696CB8, 0x20002024, 0x20400024, 0x004000A0}, {0x03, 0x00696CB8, 0x20003024, 0x30400024, 0x004000E0},
    {0x05, 0x00696CB8, 0x20005024, 0x50400024, 0x00400160}, {0x06, 0x00696CB8, 0x20006024, 0x60400024, 0x004001A0},
    {0x07, 0x00696CB8, 0x20007024, 0x70400024, 0x004001E0}, {0x0B, 0x00696CB8, 0x2000B024, 0x30400024, 0x004002E0},
    {0x0F, 0x00696CB8, 0x2000F024, 0x70400024, 0x004002E0}, {0x0A, 0x00696CB8, 0x2000A024, 0x20400024, 0x004002E0},
    {0x0E, 0x00696CB8, 0x2000E024, 0x60400024, 0x004002E0}, {0x09, 0x00696CB8, 0x20009024, 0x10400024, 0x004002E0},
    {0x0D, 0x00696CB8, 0x2000D024, 0x50400024, 0x004002E0}, {0x08, 0x00696CB8, 0x20008024, 0x00400024, 0x004002E0},
    {0x0C, 0x00696CB8, 0x2000C024, 0x40400024, 0x004002E0}, {0x10, 0x00296CB8, 0x22010024, 0x00400024, 0x004002E0},
    {0x11, 0x00296CB8, 0x22011024, 0x10400024, 0x004002E0}, {0x12, 0x00296CB8, 0x22012024, 0x20400024, 0x004002E0},
    {0x13, 0x00296CB8, 0x22013024, 0x30400024, 0x00400260}, {0x14, 0x00296CB8, 0x22014024, 0x40400024, 0x00400260},
    {0x15, 0x00296CB8, 0x22015024, 0x50400024, 0x00400260}, {0x16, 0x00296CB8, 0x22016024, 0x60400024, 0x00400260},
    {0x17, 0x00296CB8, 0x22017024, 0x70400024, 0x00400260}, {0x18, 0x00296CB8, 0x22018024, 0x00400024, 0x004002E0},
    {0x1A, 0x00296CB8, 0x2201A024, 0x20400024, 0x004002E0}, {0x1B, 0x00296CB8, 0x2201B024, 0x30400024, 0x00400260},
    {0x1D, 0x00296CB8, 0x2201D024, 0x50400024, 0x00400260}, {0x1F, 0x00296CB8, 0x2201F024, 0x70400024, 0x00400260},
}};

TEST(Esp32s3WifiMac, TxRegistersPerRate) {
    for (const TxRow& row : measured) {
        const auto rate = static_cast<mf::Rate>(row.rate);
        SCOPED_TRACE(row.rate);
        ASSERT_TRUE(mf::is_valid(rate));
        const mf::TxRegisters t = mf::tx_registers(rate, 32);
        EXPECT_EQ(t.slot_mode, row.slot & mf::slot_mode_mask);
        EXPECT_EQ(t.plcp1, row.plcp1);
        // the bits the driver keeps (0x00400000, 0x00400020) come from the register
        EXPECT_EQ((row.htsig & ~(mf::htsig_rate_mask | mf::length_mask)) | t.htsig_rate | 36u, row.htsig);
        EXPECT_EQ((row.p314 & ~mf::power_index_mask) | t.power_index, row.p314);
    }
}

TEST(Esp32s3WifiMac, HtSig) {
    // MAC2 0x300 as the libraries write it for MCS 0, 3, 7 and MCS 0, 7 with short GI
    EXPECT_FALSE(mf::tx_registers(mf::Rate::ofdm_54, 32).has_ht_sig);
    EXPECT_EQ(mf::tx_registers(mf::Rate::mcs0, 32).ht_sig, 0x07002480u);
    EXPECT_EQ(mf::tx_registers(mf::Rate::mcs3, 32).ht_sig, 0x07002483u);
    EXPECT_EQ(mf::tx_registers(mf::Rate::mcs7, 32).ht_sig, 0x07002487u);
    EXPECT_EQ(mf::tx_registers(mf::Rate::mcs0_sgi, 32).ht_sig, 0x87002480u);
    EXPECT_EQ(mf::tx_registers(mf::Rate::mcs7_sgi, 32).ht_sig, 0x87002487u);
    EXPECT_FALSE(mf::is_valid(static_cast<mf::Rate>(0x04)));
    EXPECT_FALSE(mf::is_valid(static_cast<mf::Rate>(0x20)));
}

}  // namespace

// libphy's phy_change_channel takes MHz: a channel number left the PLL on channel 1 (board,
// 2026-12-14); the PLL values are those of the libraries' esp_wifi_set_channel in the QEMU trace
TEST(Esp32s3WifiMac, ChannelFrequencies) {
    EXPECT_EQ(mf::channel_mhz(1), 2412u);
    EXPECT_EQ(mf::channel_mhz(6), 2437u);
    EXPECT_EQ(mf::channel_mhz(13), 2472u);
    EXPECT_EQ(mf::channel_mhz(14), 2484u);
    EXPECT_EQ(mf::channel_mhz(0), 0u);
    EXPECT_EQ(mf::channel_mhz(15), 0u);
    for (unsigned c = 1; c <= 13; ++c) {
        EXPECT_EQ(mf::pll_value(mf::channel_mhz(c)), 0x18u + 10u * (c - 1)) << c;
    }
}

// The RF PLL divider: 4 * f / (3 * f_xtal) - 32 with integer part and two fraction bytes
// (docs/esp32s3-wifi-hw/phy.md). 2412 MHz at 40 MHz: 80.4 - 32 = 48 + 0.4, 0.4 * 256 = 102.4.
TEST(Esp32s3WifiPhy, RfPllDivider) {
    namespace pf = rtos::port::esp32s3::wifi::phy_format;
    EXPECT_EQ(pf::rfpll_divider(2412, 0, 0), (std::array<std::uint8_t, 3>{48, 102, 102}));
    EXPECT_EQ(pf::rfpll_divider(2400, 0, 0), (std::array<std::uint8_t, 3>{48, 0, 0}));
    EXPECT_EQ(pf::rfpll_divider(2484, 0, 0), (std::array<std::uint8_t, 3>{50, 204, 204}));  // 82.8
    // 30 kHz above 2400 MHz: 120 / 120000 of a step, 0.065 in the second fraction byte
    EXPECT_EQ(pf::rfpll_divider(2400, 0, 30), (std::array<std::uint8_t, 3>{48, 0, 65}));
    EXPECT_EQ(pf::rfpll_divider(2412, 1, 0)[0], static_cast<std::uint8_t>(4 * 2412000 / 78000 - 32));
}

// The TX gain steps (libphy's tx_gain_set): powers relative to the reference step, which is 0
// (docs/esp32s3-wifi-hw/phy.md, "Gain tables").
TEST(Esp32s3WifiPhy, TxGainSteps) {
    namespace pf = rtos::port::esp32s3::wifi::phy_format;
    constexpr auto t = pf::tx_gain_steps(false);
    static_assert(t.reference == 8 && t.power[8] == 0);
    EXPECT_EQ(t.power[0], 55);    // 48 - (-7)
    EXPECT_EQ(t.power[17], -141);  // -148 - (-7)
    EXPECT_EQ(t.code[0], 127);
    EXPECT_EQ(t.word[0], 160);
    constexpr auto p1 = pf::tx_gain_steps(true);
    static_assert(p1.reference == 6 && p1.power[6] == 0);
    EXPECT_EQ(p1.power[0], 40);
    EXPECT_EQ(p1.word[1], 256);
    EXPECT_EQ(p1.code[17], 2);
}

// The RX gain tables (libphy's gen_rx_gain_table on libphy's stage tables): first and last
// entries, the restart at each stage end and the number of entries (docs/esp32s3-wifi-hw/phy.md,
// "Gain tables").
TEST(Esp32s3WifiPhy, RxGainTables) {
    namespace pf = rtos::port::esp32s3::wifi::phy_format;
    constexpr auto t1 = pf::rx_gain_table(pf::rx_stages_1, 22);
    static_assert(t1.entries == 80);
    auto entry = [](const pf::RxGainTable& t, unsigned k) {
        return static_cast<std::uint16_t>(t.words[k / 2] >> (16 * (k % 2)));
    };
    EXPECT_EQ(entry(t1, 0), 0xA000u);  // stage 0, gain 0
    EXPECT_EQ(entry(t1, 6), 0xA008u);  // gain 6: VGA step 1 (code 1 * 8), fine step 0
    EXPECT_EQ(entry(t1, 7), 0x8400u);  // gain 7 = stage 0's end: stage 1 from its start 0
    EXPECT_EQ(entry(t1, 80), 0xFE6Du);
    constexpr auto t0 = pf::rx_gain_table(pf::rx_stages_0, 25);
    static_assert(t0.entries == 87);
    EXPECT_EQ(entry(t0, 19), 0x8428u);  // gain 12: VGA step 2 (code 5 * 8), fine step 0
    EXPECT_EQ(entry(t0, 87), 0xFEEAu);
}

// libphy's tsens_dac_to_index / tsens_dac_cal_new / ram_temp_to_power, recomputed from the
// disassembly's branches (docs/esp32s3-wifi-hw/phy.md, "Temperature sensor")
TEST(Esp32s3WifiPhy, TemperatureSensorRanges) {
    using namespace rtos::port::esp32s3::wifi::phy_format;
    EXPECT_EQ(tsens_index(15), 2);
    EXPECT_EQ(tsens_index(5), 0);
    EXPECT_EQ(tsens_index(10), 4);
    EXPECT_EQ(tsens_index(0), 5);
    EXPECT_EQ(tsens_range(5).dac, 15);
    EXPECT_EQ(tsens_dac(25, 2).dac, 15);
    EXPECT_TRUE(tsens_dac(25, 2).keep);
    EXPECT_TRUE(tsens_dac(80, 2).keep);
    EXPECT_EQ(tsens_dac(81, 2).dac, 7);
    EXPECT_EQ(tsens_dac(80, 3).dac, 7);
    EXPECT_EQ(tsens_dac(79, 3).dac, 15);
    EXPECT_EQ(tsens_dac(100, 1).dac, 7);
    EXPECT_TRUE(tsens_dac(100, 1).keep);
    EXPECT_EQ(tsens_dac(100, 2).dac, 5);
    EXPECT_EQ(tsens_dac(-9, 4).dac, 10);
    EXPECT_TRUE(tsens_dac(-9, 4).keep);
    EXPECT_EQ(tsens_dac(-9, 0).dac, 15);
    EXPECT_EQ(tsens_dac(-10, 0).dac, 11);
    EXPECT_EQ(tsens_dac(-29, 0).dac, 11);
    EXPECT_EQ(tsens_dac(-30, 0).dac, 10);
    EXPECT_FALSE(tsens_dac(-30, 0).keep);
    EXPECT_EQ(temp_to_power(30, 20), 2);
    EXPECT_EQ(temp_to_power(24, 20), 0);
    EXPECT_EQ(temp_to_power(20, 20), 0);
    EXPECT_EQ(temp_to_power(13, 20), -1);
    EXPECT_EQ(temp_to_power(-28, 20), -12);
    EXPECT_EQ(temp_to_power(-32, 20), -14);
}
