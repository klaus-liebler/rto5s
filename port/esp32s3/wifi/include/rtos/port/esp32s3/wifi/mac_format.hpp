// SPDX-License-Identifier: MIT
//
// The encodings of the ESP32-S3 Wi-Fi MAC's frame path as constexpr functions: the DMA
// descriptor words, the 48-byte RX header and the TX registers per data rate. datapath.hpp
// writes what these compute; tests/esp32s3_wifi_mac_test.cpp checks them against the values
// measured (docs/esp32s3-wifi-hw/dma.md, "TX rates": the registers the libraries leave behind
// after a frame at each rate, in QEMU and on the board).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace rtos::port::esp32s3::wifi::mac_format {

inline constexpr std::uint32_t desc_owner = 1u << 31;
inline constexpr std::uint32_t desc_eof = 1u << 30;
inline constexpr std::size_t rx_header_bytes = 48;
inline constexpr std::size_t fcs_bytes = 4;
inline constexpr std::size_t max_descriptor_bytes = 0xFFF;  // 12-bit size and length fields

/// The rates of the TX registers: the code goes into MAC2 0x2F8 bits 16..12 as it is (the same
/// numbers as ESP-IDF's public wifi_phy_rate_t on a chip without HE).
enum class Rate : std::uint8_t {
    dsss_1 = 0x00,
    dsss_2 = 0x01,
    cck_5_5 = 0x02,
    cck_11 = 0x03,
    dsss_2_short = 0x05,
    cck_5_5_short = 0x06,
    cck_11_short = 0x07,
    ofdm_48 = 0x08,
    ofdm_24 = 0x09,
    ofdm_12 = 0x0A,
    ofdm_6 = 0x0B,
    ofdm_54 = 0x0C,
    ofdm_36 = 0x0D,
    ofdm_18 = 0x0E,
    ofdm_9 = 0x0F,
    mcs0 = 0x10, mcs1, mcs2, mcs3, mcs4, mcs5, mcs6, mcs7,                                  // long GI
    mcs0_sgi = 0x18, mcs1_sgi, mcs2_sgi, mcs3_sgi, mcs4_sgi, mcs5_sgi, mcs6_sgi, mcs7_sgi,  // short GI
};

/// The centre frequency of 2.4 GHz channel 1..14 in MHz (IEEE 802.11-2020 15.4.4.3), 0 for any
/// other channel. libphy's phy_change_channel takes the frequency, not the channel number.
[[nodiscard]] constexpr unsigned channel_mhz(unsigned channel) noexcept {
    return channel == 14 ? 2484u : (channel >= 1 && channel <= 13 ? 2407u + 5u * channel : 0u);
}
/// The RF PLL value libphy writes for it (analog I2C master 0x0C4 bits 7..0, QEMU trace).
[[nodiscard]] constexpr unsigned pll_value(unsigned mhz) noexcept { return (mhz - 2400u) * 2u; }

[[nodiscard]] constexpr std::uint32_t code(Rate r) noexcept { return static_cast<std::uint32_t>(r); }
[[nodiscard]] constexpr bool is_valid(Rate r) noexcept { return code(r) <= 0x1F && code(r) != 0x04; }
[[nodiscard]] constexpr bool is_ht(Rate r) noexcept { return code(r) >= 0x10 && code(r) <= 0x1F; }
[[nodiscard]] constexpr bool is_ofdm(Rate r) noexcept { return code(r) >= 0x08 && code(r) <= 0x0F; }
[[nodiscard]] constexpr bool is_short_gi(Rate r) noexcept { return code(r) >= 0x18 && code(r) <= 0x1F; }
[[nodiscard]] constexpr unsigned mcs(Rate r) noexcept { return code(r) & 7u; }

// ---- descriptors ------------------------------------------------------------------------------

/// Word 0 of an empty RX descriptor as the MAC takes it: owner, length = size (the libraries'
/// 0x80640640 for 1600 bytes).
[[nodiscard]] constexpr std::uint32_t rx_ready(std::size_t buffer_bytes) noexcept {
    const auto n = static_cast<std::uint32_t>(buffer_bytes);
    return desc_owner | n << 12 | n;
}

/// A filled RX descriptor: end of frame set (the owner bit is left as it was).
[[nodiscard]] constexpr bool rx_filled(std::uint32_t word0) noexcept { return (word0 & desc_eof) != 0; }

/// Word 0 of a TX descriptor for a frame of `frame_bytes` (without FCS): owner, end of frame,
/// length with the 4 FCS bytes, size rounded up to words.
[[nodiscard]] constexpr std::uint32_t tx_word0(std::size_t frame_bytes) noexcept {
    const auto length = static_cast<std::uint32_t>(frame_bytes + fcs_bytes);
    return desc_owner | desc_eof | length << 12 | ((length + 3) & ~3u);
}

// ---- RX header ---------------------------------------------------------------------------------

struct RxHeader {
    std::int8_t rssi_dbm;         // word 0 bits 7..0
    std::uint8_t rate;            // word 0 bits 12..8 (a Rate code for legacy frames)
    std::uint8_t sig_mode;        // word 0 bits 15..14: 0 legacy, 1 HT
    bool for_station;             // word 0 bit 28: address filter slot 0
    bool for_softap;              // word 0 bit 29: address filter slot 1
    std::uint32_t timestamp_us;   // word 3
    std::int8_t noise_floor_dbm;  // word 5 bits 7..0
    std::uint16_t length;         // word 11 bits 11..0: the frame with FCS
    std::uint8_t rx_state;        // word 11 bits 31..24: 0 = received without error
};

[[nodiscard]] constexpr RxHeader parse_rx_header(const std::array<std::uint32_t, rx_header_bytes / 4>& w) noexcept {
    return {
        .rssi_dbm = static_cast<std::int8_t>(w[0] & 0xFF),
        .rate = static_cast<std::uint8_t>((w[0] >> 8) & 0x1F),
        .sig_mode = static_cast<std::uint8_t>((w[0] >> 14) & 3),
        .for_station = (w[0] & (1u << 28)) != 0,
        .for_softap = (w[0] & (1u << 29)) != 0,
        .timestamp_us = w[3],
        .noise_floor_dbm = static_cast<std::int8_t>(w[5] & 0xFF),
        .length = static_cast<std::uint16_t>(w[11] & 0xFFF),
        .rx_state = static_cast<std::uint8_t>(w[11] >> 24),
    };
}

/// The frame without FCS, or 0 for a header the libraries would drop (an RX state other than 0
/// and 245, or a length that does not fit the buffer).
[[nodiscard]] constexpr std::size_t rx_frame_bytes(const RxHeader& h, std::size_t buffer_bytes) noexcept {
    if ((h.rx_state != 0 && h.rx_state != 245) || h.length <= fcs_bytes ||
        h.length + rx_header_bytes > buffer_bytes) {
        return 0;
    }
    return h.length - fcs_bytes;
}

// ---- TX registers of queue 0 -------------------------------------------------------------------

/// What one frame writes (docs/esp32s3-wifi-hw/dma.md, "TX rates").
struct TxRegisters {
    std::uint32_t slot_mode;   // MAC 0xD08 bits 23..20 as the libraries write them: 6 legacy, 2 HT
                               // (datapath.hpp leaves them 0, see there)
    std::uint32_t plcp1;       // MAC2 0x2F8
    std::uint32_t htsig_rate;  // MAC2 0x310 bits 30..28 (the rest kept, bits 11..0 the length)
    std::uint32_t power_index; // MAC2 0x314 bits 9..6 (the rest kept)
    bool has_ht_sig;
    std::uint32_t ht_sig;      // MAC2 0x300, HT frames only
};

inline constexpr std::uint32_t slot_mode_shift = 20;
inline constexpr std::uint32_t slot_mode_mask = 0xFu << slot_mode_shift;
inline constexpr std::uint32_t htsig_rate_mask = 7u << 28;
inline constexpr std::uint32_t power_index_mask = 0xFu << 6;
inline constexpr std::uint32_t length_mask = 0xFFF;

[[nodiscard]] constexpr TxRegisters tx_registers(Rate r, std::size_t frame_bytes) noexcept {
    const auto length = static_cast<std::uint32_t>(frame_bytes + fcs_bytes);
    const bool ht = is_ht(r);
    // MAC2 0x314 bits 9..6 as the libraries set them: the code for DSSS/CCK, 0xB for OFDM and
    // MCS 0..2, 0x9 for MCS 3..7
    const std::uint32_t power = !ht && !is_ofdm(r) ? code(r) : (ht && mcs(r) >= 3 ? 0x9u : 0xBu);
    return {
        .slot_mode = (ht ? 2u : 6u) << slot_mode_shift,
        .plcp1 = 1u << 29 | (ht ? 1u << 25 : 0u) | code(r) << 12 | length,
        .htsig_rate = (code(r) & 7u) << 28,
        .power_index = power << 6,
        .has_ht_sig = ht,
        // HT-SIG: MCS bits 6..0, bit 7 set (as written), length bits 23..8, smoothing, not
        // sounding and the reserved bit 26..24, short GI bit 31
        .ht_sig = ht ? (is_short_gi(r) ? 1u << 31 : 0u) | 7u << 24 | length << 8 | 0x80u | mcs(r) : 0u,
    };
}

}  // namespace rtos::port::esp32s3::wifi::mac_format
