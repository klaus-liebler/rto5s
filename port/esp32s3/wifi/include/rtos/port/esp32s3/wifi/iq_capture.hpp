// SPDX-License-Identifier: MIT
//
// Raw baseband I/Q samples of the ESP32-S3's Wi-Fi receiver: the MAC's dump engine copies the
// receiver's converter output, one 32-bit word per sample, into the internal SRAM block at
// 0x3FCD0000, which the CPU lends it for the capture (SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE).
// The receiver runs as configured (channel, AGC): the capture only listens.
//
// Sources (Klaus, 2026-12-15: "sdr selbst implementieren"):
//   * the sequence is that of Espressif's own RF test command `adctrig` (librftest.a, mac_common.o,
//     ESP-IDF v6.0, Apache-2.0; disassembled): control 0x60033D5C (bits 14..0 the number of words,
//     15/16 the rate, 17 a flag, 27..20 the source, 31..28 a mode, 19 trigger, 18 done, 31 enable
//     once armed), MAC_DUMP_USAGE (0x600C101C bits 3..0) = 4 lends 0x3FCD0000, status 0x60033D60
//     (bits 14..0 the words written); after the capture the block goes back (0) and adctrig waits
//     10 ms before it reads it;
//   * the register exists in ESP-IDF's components/soc/esp32s3/register/soc/sensitive_reg.h;
//   * the word format, the rates (bit 15: 40 MS/s, bit 16: 16 MS/s, neither: 80 MS/s) and the
//     size limit come from the documentation of the ESP-SDR project (github.com/ESPARGOS/esp-sdr,
//     docs/how-it-works.md; only its description was read, not its GPL code): I in bits 9..0, Q in
//     19..10 (10-bit two's complement), the AGC gain index in 27..20; at most 16 380 words.
//     The rates are checked on the board by esp32s3_wifi_diag (a beacon's bandwidth).
// The block must be free: the image's RAM ends below it (capture() checks _ebss).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/wifi/iq.hpp"

extern "C" std::uint32_t _ebss;

namespace rtos::port::esp32s3::wifi {

enum class IqRate : std::uint8_t { msps_80, msps_40, msps_16 };

[[nodiscard]] constexpr std::uint32_t iq_rate_hz(IqRate r) noexcept {
    return r == IqRate::msps_80 ? 80'000'000u : r == IqRate::msps_40 ? 40'000'000u : 16'000'000u;
}

/// The capture word: I, Q (10 bits each) and the gain index.
[[nodiscard]] constexpr rtos::wifi::iq::IqSample iq_unpack(std::uint32_t w) noexcept {
    return {.i = rtos::wifi::iq::signed_field(w, 0, 10),
            .q = rtos::wifi::iq::signed_field(w, 10, 10),
            .gain = static_cast<std::uint8_t>(w >> 20)};
}
inline constexpr unsigned iq_bits = 10;

namespace iq_hw {
inline constexpr std::uintptr_t control = 0x6003'3D5C;
inline constexpr std::uintptr_t status = 0x6003'3D60;
// four 6-bit fields (bits 5..0, 11..6, 17..12, 23..18): which byte of the receiver's sample bus
// goes into byte 0..3 of a capture word. The libraries leave 0 (every byte the bus's byte 0, board
// 2026-12-15: words like 0x71717171); 0, 1, 2, 3 passes the bus word as it is.
inline constexpr std::uintptr_t lanes = 0x6003'3D90;
inline constexpr std::uint32_t lanes_identity = 0u | 1u << 6 | 2u << 12 | 3u << 18;
inline constexpr std::uintptr_t dump_usage = 0x600C'101C;  // SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE
inline constexpr std::uint32_t usage_mask = 0xF;
inline constexpr std::uint32_t usage_0x3fcd0000 = 4;
inline constexpr std::uintptr_t memory = 0x3FCD'0000;
inline constexpr std::uint32_t enable = 1u << 31;
inline constexpr std::uint32_t trigger = 1u << 19;
inline constexpr std::uint32_t done = 1u << 18;
inline constexpr std::uint32_t rate_40 = 1u << 15;
inline constexpr std::uint32_t rate_16 = 1u << 16;
inline constexpr std::uint32_t words_mask = 0x7FFF;
inline constexpr std::uint32_t source_shift = 20;
}  // namespace iq_hw

struct IqCaptureResult {
    std::span<const std::uint32_t> words;  ///< the capture words, in the SRAM block (valid until the next capture)
    bool completed = false;                ///< the engine reported done before the timeout
};

class IqCapture {
public:
    static constexpr std::size_t max_words = 16'380;

    /// The control word for `words` samples at `rate` from `source` (0: the converter's I/Q).
    [[nodiscard]] static constexpr std::uint32_t control_word(std::size_t words, IqRate rate, std::uint8_t source) noexcept {
        return (static_cast<std::uint32_t>(words) & iq_hw::words_mask) |
               (rate == IqRate::msps_40 ? iq_hw::rate_40 : rate == IqRate::msps_16 ? iq_hw::rate_16 : 0u) |
               static_cast<std::uint32_t>(source) << iq_hw::source_shift;
    }

    /// Whether the image leaves the block free (its RAM ends below 0x3FCD0000).
    [[nodiscard]] static bool block_free() noexcept {
        return reinterpret_cast<std::uintptr_t>(&_ebss) <= iq_hw::memory;
    }

    /// Captures `words` samples (1..max_words). Busy-waits up to the capture's duration plus 10 ms;
    /// the radio must be on (Wi-Fi started, a channel set).
    static IqCaptureResult capture(std::size_t words, IqRate rate = IqRate::msps_80, std::uint8_t source = 0) noexcept {
        contract_assert(words >= 1 && words <= max_words);
        contract_assert(block_free());
        auto* mem = reinterpret_cast<volatile std::uint32_t*>(iq_hw::memory);
        for (std::size_t k = 0; k < words; ++k) {
            mem[k] = marker;  // a word the engine did not write keeps it
        }
        const std::uint32_t lanes_before = read(iq_hw::lanes);
        write(iq_hw::lanes, iq_hw::lanes_identity);
        write(iq_hw::control, read(iq_hw::control) & ~iq_hw::enable);
        write(iq_hw::control, control_word(words, rate, source));
        write(iq_hw::dump_usage, (read(iq_hw::dump_usage) & ~iq_hw::usage_mask) | iq_hw::usage_0x3fcd0000);
        delay_us(1);
        write(iq_hw::control, read(iq_hw::control) | iq_hw::enable);
        write(iq_hw::control, read(iq_hw::control) | iq_hw::trigger);
        write(iq_hw::control, read(iq_hw::control) & ~iq_hw::trigger);
        const std::uint32_t limit_us = static_cast<std::uint32_t>(words * 1'000'000ull / iq_rate_hz(rate)) + 10'000;
        const std::uint32_t t0 = systimer::now32();
        bool completed = false;
        while (systimer::now32() - t0 < limit_us * (systimer::hz / 1'000'000)) {
            if ((read(iq_hw::control) & iq_hw::done) != 0) {
                completed = true;
                break;
            }
        }
        write(iq_hw::dump_usage, read(iq_hw::dump_usage) & ~iq_hw::usage_mask);
        delay_us(10'000);  // as adctrig, before the CPU reads the block
        const std::size_t written = std::min<std::size_t>(read(iq_hw::status) & iq_hw::words_mask, words);
        write(iq_hw::control, read(iq_hw::control) & ~iq_hw::enable);
        write(iq_hw::lanes, lanes_before);
        return {std::span<const std::uint32_t>(reinterpret_cast<const std::uint32_t*>(iq_hw::memory),
                                               completed ? written : 0),
                completed};
    }

    /// The marker the block is filled with before a capture.
    static constexpr std::uint32_t marker = 0xA5A0'055A;
    [[nodiscard]] static std::uint32_t lanes() noexcept { return read(iq_hw::lanes); }

private:
    static std::uint32_t read(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
    static void write(std::uintptr_t a, std::uint32_t v) noexcept { *reinterpret_cast<volatile std::uint32_t*>(a) = v; }
    static void delay_us(std::uint32_t us) noexcept {
        const std::uint32_t t0 = systimer::now32();
        while (systimer::now32() - t0 < us * (systimer::hz / 1'000'000)) {
        }
    }
};

}  // namespace rtos::port::esp32s3::wifi
