// SPDX-License-Identifier: MIT
//
// Nuvoton NAU88C22 stereo audio codec: the control port (I2C) for DAC playback to the
// loudspeaker outputs, BTL (one speaker between LSPKOUT and RSPKOUT) or stereo. Datasheet:
// NAU88C22 Rev 1.1 (Nov 2020). The audio data comes over I2S from the chip's I2S driver; the
// codec runs as I2S slave, from MCLK (no PLL).
//
//   using Codec = rtos::devices::Nau88c22<I2c0, {.mclk_hz = 11'289'600, .sample_hz = 44'100,
//                                                 .speaker = nau88c22::Speaker::btl, .vddspk_above_3v6 = true}>;
//   Codec::init(delay_ms);  Codec::set_volume(180);
//
// Registers are 9 bits wide: an I2C write is {address << 1 | D8, D7..D0}; a read sends the
// address byte and returns two bytes (D8 in the first).
//
// Taken over from espidf-components/nau88c22 (Klaus, MIT). Changes: the datasheet's power-up
// sequence (11.2.1: outputs muted, tie-off buffers, VREF through 80 kΩ, 250 ms, then the
// outputs) instead of "enable everything"; PLL, microphone bias, ADC path and AUX mixers stay
// off; MCLKSEL computed from MCLK and the sample rate at compile time; R7 SMPLR set to the
// sample rate; boost (1.5×) only for a speaker supply above 3.6 V, as the datasheet requires.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace nau88c22 {

inline constexpr std::uint8_t address = 0x1A;  ///< "0011010", fixed
inline constexpr std::uint16_t device_id = 0x01A;  ///< R63

namespace reg {
inline constexpr std::uint8_t reset = 0;
inline constexpr std::uint8_t power1 = 1;
inline constexpr std::uint8_t power2 = 2;
inline constexpr std::uint8_t power3 = 3;
inline constexpr std::uint8_t audio_interface = 4;
inline constexpr std::uint8_t clock1 = 6;
inline constexpr std::uint8_t clock2 = 7;
inline constexpr std::uint8_t dac_control = 10;
inline constexpr std::uint8_t left_dac_volume = 11;
inline constexpr std::uint8_t right_dac_volume = 12;
inline constexpr std::uint8_t right_speaker_submix = 43;
inline constexpr std::uint8_t output_control = 49;
inline constexpr std::uint8_t left_mixer = 50;
inline constexpr std::uint8_t right_mixer = 51;
inline constexpr std::uint8_t lhp_volume = 52;
inline constexpr std::uint8_t rhp_volume = 53;
inline constexpr std::uint8_t lspk_volume = 54;
inline constexpr std::uint8_t rspk_volume = 55;
inline constexpr std::uint8_t id = 63;
}  // namespace reg

enum class Speaker : std::uint8_t {
    btl,     ///< one speaker between LSPKOUT and RSPKOUT: left DAC to both mixers, right side inverted
    stereo,  ///< two speakers against VREF
};

enum class WordLength : std::uint8_t { bits16, bits20, bits24, bits32 };  // R4 WLEN

struct Config {
    std::uint32_t mclk_hz = 12'288'000;
    std::uint32_t sample_hz = 48'000;
    Speaker speaker = Speaker::btl;
    WordLength word_length = WordLength::bits16;
    bool vddspk_above_3v6 = false;  ///< speaker supply > 3.6 V: 1.5× boost and DCBUFEN required (R49, R1)
    bool headphones = false;        ///< also drive LHP/RHP
    std::uint8_t initial_volume = 128;  ///< 0..255 (set_volume)
};

/// R6 MCLKSEL: MCLK / divider must give 256·fs. Dividers ×2 to stay integral (1.5 → 3).
[[nodiscard]] consteval std::optional<std::uint16_t> mclksel(std::uint32_t mclk_hz, std::uint32_t fs) {
    constexpr std::array<std::uint32_t, 8> twice{2, 3, 4, 6, 8, 12, 16, 24};  // 1, 1.5, 2, 3, 4, 6, 8, 12
    for (std::uint16_t i = 0; i < twice.size(); ++i) {
        if (static_cast<std::uint64_t>(mclk_hz) * 2 == static_cast<std::uint64_t>(fs) * 256 * twice[i]) {
            return i;
        }
    }
    return std::nullopt;
}
static_assert(mclksel(12'288'000, 48'000) == 0 && mclksel(24'576'000, 48'000) == 2 && mclksel(11'289'600, 44'100) == 0);

/// R7 SMPLR: the filter setting closest to the rate (48 k also for 44.1 k, as the datasheet's table).
[[nodiscard]] constexpr std::uint16_t smplr(std::uint32_t fs) noexcept {
    constexpr std::array<std::uint32_t, 6> rates{48'000, 32'000, 24'000, 16'000, 12'000, 8'000};
    std::uint16_t best = 0;
    for (std::uint16_t i = 1; i < rates.size(); ++i) {
        const auto d = [fs](std::uint32_t r) { return fs > r ? fs - r : r - fs; };
        if (d(rates[i]) < d(rates[best])) {
            best = i;
        }
    }
    return best;
}
static_assert(smplr(44'100) == 0 && smplr(48'000) == 0 && smplr(16'000) == 3 && smplr(8'000) == 5);

/// Loudspeaker gain register value from 0..255: 6-bit gain (0 = -57 dB, 0x39 = 0 dB,
/// 0x3F = +6 dB, 1 dB steps; the predecessor's scale), 0 mutes.
[[nodiscard]] constexpr std::uint16_t speaker_volume(std::uint8_t v) noexcept {
    return v == 0 ? std::uint16_t{0x040} : static_cast<std::uint16_t>(v >> 2);
}
static_assert(speaker_volume(255) == 0x3F && speaker_volume(0) == 0x40 && speaker_volume(228) == 0x39);

}  // namespace nau88c22

template <I2cBus Bus, nau88c22::Config C = {}>
class Nau88c22 {
    using Dev = I2cDevice<Bus, nau88c22::address>;
    static constexpr auto mclk_sel = nau88c22::mclksel(C.mclk_hz, C.sample_hz);
    static_assert(mclk_sel.has_value(), "MCLK must be 256·fs × 1, 1.5, 2, 3, 4, 6, 8 or 12");

    // R1: DCBUFEN 8, AUX1MXEN 7, AUX2MXEN 6, PLLEN 5, MICBIASEN 4, ABIASEN 3, IOBUFEN 2, REFIMP 1:0
    static constexpr std::uint16_t r1_buffers = (C.vddspk_above_3v6 ? 0x100 : 0x000) | 0x004;
    static constexpr std::uint16_t r1_vref_80k = r1_buffers | 0x008 | 0x001;
    // R3: LSPKEN 6, RSPKEN 5, RMIXEN 3, LMIXEN 2, RDACEN 1, LDACEN 0
    static constexpr std::uint16_t r3_outputs = 0x060 | 0x00C | 0x003;
    // R49: LDACRMX 6, AUX1BST 4, AUX2BST 3, SPKBST 2, TSEN 1
    static constexpr std::uint16_t r49 = (C.speaker == nau88c22::Speaker::btl ? 0x040 : 0x000) |
                                         (C.vddspk_above_3v6 ? 0x01C : 0x000) | 0x002;

public:
    /// Power-up per datasheet 11.2.1; `delay_ms(ms)` waits (the VREF charge takes 250 ms).
    /// False: no NAU88C22 (ID) or a bus error.
    template <class Delay>
    static bool init(Delay&& delay_ms) noexcept {
        const auto id = read(nau88c22::reg::id);
        if (!id || *id != nau88c22::device_id) {
            return false;
        }
        bool ok = write(nau88c22::reg::reset, 0);
        ok = ok && write(nau88c22::reg::output_control, r49);  // low/high voltage outputs first
        ok = ok && mute(true);
        ok = ok && write(nau88c22::reg::power1, r1_buffers);
        ok = ok && write(nau88c22::reg::power1, r1_vref_80k);
        if (!ok) {
            return false;
        }
        delay_ms(250u);
        ok = write(nau88c22::reg::power2, C.headphones ? 0x180 : 0x000);  // RHPEN, LHPEN
        ok = ok && write(nau88c22::reg::power3, r3_outputs);
        // R4: WLEN 6:5, AIFMT 4:3 = 10 (I2S)
        ok = ok && write(nau88c22::reg::audio_interface, static_cast<std::uint16_t>((static_cast<unsigned>(C.word_length) << 5) | 0x010));
        // R6: CLKM 0 (MCLK pin), MCLKSEL 7:5, CLKIOEN 0 (slave)
        ok = ok && write(nau88c22::reg::clock1, static_cast<std::uint16_t>(*mclk_sel << 5));
        ok = ok && write(nau88c22::reg::clock2, static_cast<std::uint16_t>(nau88c22::smplr(C.sample_hz) << 1));
        ok = ok && write(nau88c22::reg::left_mixer, 0x001);   // LDACLMX
        ok = ok && write(nau88c22::reg::right_mixer, C.speaker == nau88c22::Speaker::btl ? 0x000 : 0x001);  // RDACRMX
        // R43 RSUBBYP: the right speaker driver inverts RMIX (BTL)
        ok = ok && write(nau88c22::reg::right_speaker_submix, C.speaker == nau88c22::Speaker::btl ? 0x010 : 0x000);
        return ok && set_volume(C.initial_volume);
    }

    /// 0..255 (0: mute), both speaker outputs, updated together (R55's update bit).
    static bool set_volume(std::uint8_t v) noexcept {
        const std::uint16_t g = nau88c22::speaker_volume(v);
        volume_ = v;
        return write(nau88c22::reg::lspk_volume, g) && write(nau88c22::reg::rspk_volume, 0x100 | g) &&
               (!C.headphones || (write(nau88c22::reg::lhp_volume, g) && write(nau88c22::reg::rhp_volume, 0x100 | g)));
    }

    /// Mute the speaker (and headphone) outputs, keeping the volume.
    static bool mute(bool on) noexcept {
        if (!on) {
            return set_volume(volume_);
        }
        return write(nau88c22::reg::lspk_volume, 0x040) && write(nau88c22::reg::rspk_volume, 0x140) &&
               (!C.headphones || (write(nau88c22::reg::lhp_volume, 0x040) && write(nau88c22::reg::rhp_volume, 0x140)));
    }

    /// Power-down (11.2.2): mute first, then outputs and references off.
    static bool shutdown() noexcept {
        return mute(true) && write(nau88c22::reg::power3, 0) && write(nau88c22::reg::power2, 0) &&
               write(nau88c22::reg::power1, 0);
    }

    static bool write(std::uint8_t reg, std::uint16_t value) noexcept {
        return Dev::command(static_cast<std::uint8_t>((reg << 1) | ((value >> 8) & 0x01u)), static_cast<std::uint8_t>(value));
    }

    static std::optional<std::uint16_t> read(std::uint8_t reg) noexcept {
        const std::array tx{std::byte{static_cast<std::uint8_t>(reg << 1)}};
        std::array<std::byte, 2> rx{};
        if (!Dev::write_read(tx, rx)) {
            return std::nullopt;
        }
        return static_cast<std::uint16_t>(((std::to_integer<unsigned>(rx[0]) & 0x01u) << 8) | std::to_integer<unsigned>(rx[1]));
    }

private:
    static inline std::uint8_t volume_ = C.initial_volume;
};

}  // namespace rtos::devices
