// SPDX-License-Identifier: MIT
//
// TI TAS5805M: 23 W stereo class-D amplifier with I2S input and a DSP, controlled over I2C,
// address 0x2C/0x2D/0x2E/0x2F (ADR resistor to DVDD: 4.7k/15k/47k/120k). This is the control
// port; the samples come from the chip's I2S (an AudioSink of rtos/audio/player.hpp drives both).
//
//   using Amp = rtos::devices::Tas5805m<I2c0, {.address = 0x2D, .analog_gain = 16, .mono_mix = true}>;
//   // PDN high, wait >= 5 ms, start the I2S clocks (SCLK, LRCLK), then:
//   Amp::enter_hiz();             // HiZ, DSP running
//   // wait >= 5 ms (optionally load a PPC3 coefficient table: Amp::apply(table, delay_ms))
//   Amp::play();                  // mixer, gain, volume, mute fade, faults cleared, PLAY
//   Amp::set_volume(200);         // 0..255 as the audio player's VolumeSink (0 = mute)
//
// Start-up and shutdown as the datasheet (SLASEH5D, 7.5.3.1/7.5.3.2): power, PDN high, >= 5 ms,
// I2S clocks; HiZ with the DSP enabled (DEVICE_CTRL_2 = 0x02: DIS_DSP 0, CTRL_STATE 10); >= 5 ms;
// DSP coefficients; PLAY (CTRL_STATE 11). Shutdown: shutdown() = HiZ, then >= 6 ms before the
// clocks or the supplies go (or PDN low).
//
// Two volume controls (Klaus's predecessor, espidf-components/tas580x):
// - analog gain (AGAIN 0x54, 0 = 0 dB .. 31 = -15.5 dB): what a full-scale signal means at the
//   speaker for the board's PVDD and speaker - a constant of the board, hence a template argument
//   (switching it in operation may click);
// - digital volume (DIG_VOL 0x4C: 0x00 = +24 dB, 0x30 = 0 dB, -0.5 dB per step, 0xFF = mute; the
//   chip ramps changes): the volume in operation. set_volume() never goes above 0 dB - a digital
//   gain would clip full-scale MP3s - and is linear in dB: 0.25 dB per step of 0..255, 255 = 0 dB,
//   207 = -12 dB, 1 = -63.5 dB, 0 = mute.
//
// Registers (datasheet 7.6.1): 0x00 page, 0x7F book (book changes go through page 0), 0x02
// DEVICE_CTRL_1 (FSW_SEL [6:4]: 000 768 kHz, 001 384 kHz, 011 480 kHz, 100 576 kHz; DAMP_PBTL [2];
// DAMP_MOD [1:0]: 00 BD, 01 1SPW, 10 hybrid), 0x03 DEVICE_CTRL_2 (DIS_DSP [4], MUTE [3],
// CTRL_STATE [1:0]), 0x33 SAP_CTRL1 (WORD_LENGTH [1:0]), 0x51 AUTO_MUTE_TIME, 0x68 POWER_STATE,
// 0x70..0x73 faults, 0x78 FAULT_CLEAR (bit 7: clear the analog fault).
// Input mixer: book 0x8C, page 0x29, 0x18 L->L, 0x1C R->L, 0x20 L->R, 0x24 R->R, 32-bit 9.23
// fixed point, big-endian, preceded by DSP_MISC (0x66) = 0x86 in book 0 - as the configuration
// that ran on Klaus's board (espidf-components/tas580x; the addresses belong to TI's process flow
// note SLOA263). mono_mix = both outputs get (L + R) / 2 (each input -6.02 dB, no clipping);
// the predecessor's ESP-ADF table (Korvo DU1906) had mixed only to the left output.
//
// Not taken from the predecessor: its 1700-entry register table. It is ESP-ADF's tuning for the
// Korvo DU1906 (biquads, DRC for that speaker) under the "ESPRESSIF MIT License", which allows
// use on Espressif products only - rto5s is MIT for every chip. A board with its own PPC3 tuning
// passes it to apply() (the format of TI's PPC3 export: {offset, value} with the meta commands
// 0xFE delay, 0xFD burst, 0xFF switch - ignored).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace tas5805m {
inline constexpr std::uint8_t reg_page = 0x00, reg_reset_ctrl = 0x01, reg_device_ctrl_1 = 0x02, reg_device_ctrl_2 = 0x03,
                              reg_sap_ctrl1 = 0x33, reg_dig_vol = 0x4C, reg_auto_mute_time = 0x51, reg_again = 0x54,
                              reg_dsp_misc = 0x66, reg_power_state = 0x68, reg_chan_fault = 0x70,
                              reg_global_fault1 = 0x71, reg_global_fault2 = 0x72, reg_ot_warning = 0x73,
                              reg_fault_clear = 0x78, reg_book = 0x7F;
inline constexpr std::uint8_t book_mixer = 0x8C, page_mixer = 0x29, mixer_ll = 0x18;
inline constexpr std::uint8_t ctrl_deep_sleep = 0b00, ctrl_sleep = 0b01, ctrl_hiz = 0b10, ctrl_play = 0b11;
inline constexpr std::uint8_t ctrl2_mute = 1u << 3, ctrl2_dis_dsp = 1u << 4;
inline constexpr std::uint8_t fault_clear_analog = 0x80;
inline constexpr std::uint8_t meta_switch = 0xFF, meta_delay = 0xFE, meta_burst = 0xFD;

enum class SwitchingFrequency : std::uint8_t { khz768 = 0b000, khz384 = 0b001, khz480 = 0b011, khz576 = 0b100 };
enum class Modulation : std::uint8_t { bd = 0b00, one_spw = 0b01, hybrid = 0b10 };
enum class WordLength : std::uint8_t { bits16 = 0b00, bits20 = 0b01, bits24 = 0b10, bits32 = 0b11 };
/// AUTO_MUTE_TIME at 96 kHz: 11.5 ms .. 5.33 s (both channels).
enum class MuteTime : std::uint8_t { ms11, ms53, ms106, ms266, ms535, ms1065, ms2665, ms5330 };

struct Config {
    std::uint8_t address = 0x2D;
    std::uint8_t analog_gain = 16;  ///< AGAIN: 0 (0 dB) .. 31 (-15.5 dB), 0.5 dB steps
    SwitchingFrequency fsw = SwitchingFrequency::khz384;
    bool pbtl = false;              ///< parallel BTL (one channel, both bridges)
    Modulation modulation = Modulation::bd;
    WordLength word_length = WordLength::bits16;
    bool mono_mix = false;          ///< both outputs (L + R) / 2
    std::uint8_t initial_volume = 207;  ///< set_volume() scale: -12 dB
    MuteTime mute_time = MuteTime::ms53;
};

[[nodiscard]] constexpr std::uint8_t device_ctrl_1(const Config& c) noexcept {
    return static_cast<std::uint8_t>(static_cast<unsigned>(c.fsw) << 4 | (c.pbtl ? 1u << 2 : 0u) | static_cast<unsigned>(c.modulation));
}
/// set_volume() scale 0..255 -> DIG_VOL: 255 = 0x30 (0 dB), 0.25 dB per step (half a register step, rounded), 0 = 0xFF (mute).
[[nodiscard]] constexpr std::uint8_t volume_register(std::uint8_t volume) noexcept {
    return volume == 0 ? 0xFF : static_cast<std::uint8_t>(0x30 + (255 - volume + 1) / 2);
}
static_assert(volume_register(255) == 0x30 && volume_register(207) == 0x48 && volume_register(1) == 0xAF);

/// 9.23 fixed point: 1.0 = 0x00800000; -6.02 dB (0.5012) = 0x004026E7.
inline constexpr std::uint32_t mixer_unity = 0x0080'0000, mixer_half_db6 = 0x0040'26E7;
[[nodiscard]] constexpr std::array<std::uint32_t, 4> mixer(bool mono) noexcept {
    return mono ? std::array<std::uint32_t, 4>{mixer_half_db6, mixer_half_db6, mixer_half_db6, mixer_half_db6}
                : std::array<std::uint32_t, 4>{mixer_unity, 0, 0, mixer_unity};
}

/// One line of a PPC3 register export.
struct RegisterWrite {
    std::uint8_t offset, value;
};

struct Faults {
    std::uint8_t channel = 0, global1 = 0, global2 = 0, ot_warning = 0;
    [[nodiscard]] constexpr bool any() const noexcept { return (channel | global1 | global2 | ot_warning) != 0; }
};
}  // namespace tas5805m

template <I2cBus Bus, tas5805m::Config C = {}>
class Tas5805m {
    static_assert(C.address >= 0x2C && C.address <= 0x2F, "TAS5805M: address 0x2C..0x2F (ADR resistor)");
    static_assert(C.analog_gain <= 31, "TAS5805M: AGAIN 0 (0 dB) .. 31 (-15.5 dB)");
    using Regs = I2cRegisters<Bus, C.address>;
    using Dev = I2cDevice<Bus, C.address>;

public:
    using bus = Bus;
    static constexpr std::uint8_t address = C.address;

    [[nodiscard]] static bool probe() noexcept { return Dev::present(); }

    /// Book and page (book changes through page 0, datasheet 7.5.2.5).
    static bool select(std::uint8_t book, std::uint8_t page) noexcept {
        return Regs::write8(tas5805m::reg_page, 0) && Regs::write8(tas5805m::reg_book, book) &&
               Regs::write8(tas5805m::reg_page, page);
    }

    /// Step 1 after PDN high and running I2S clocks: HiZ, DSP enabled. Wait >= 5 ms before play().
    static bool enter_hiz() noexcept {
        return select(0, 0) && Regs::write8(tas5805m::reg_device_ctrl_2, tas5805m::ctrl_hiz);
    }

    /// A PPC3 register export (book/page writes included); `delay_ms(n)` for its delay entries.
    template <class Delay>
    static bool apply(std::span<const tas5805m::RegisterWrite> table, Delay&& delay_ms) noexcept {
        for (std::size_t i = 0; i < table.size(); ++i) {
            const auto w = table[i];
            if (w.offset == tas5805m::meta_switch) {
                continue;  // legacy meta command, ignored (as the predecessor did)
            }
            if (w.offset == tas5805m::meta_delay) {
                delay_ms(w.value);
            } else if (w.offset == tas5805m::meta_burst) {
                // burst (as the PPC3 export): `value` data bytes; the next entries hold the
                // register number and the data as a byte string (offset, value, offset, ...)
                const std::size_t bytes = std::size_t{w.value} + 1;  // register number + data
                const std::size_t entries = (bytes + 1) / 2;
                std::array<std::byte, 129> tx{};
                if (w.value == 0 || bytes > tx.size() || i + entries >= table.size()) {
                    return false;
                }
                for (std::size_t k = 0; k < bytes; ++k) {
                    const auto& e = table[i + 1 + k / 2];
                    tx[k] = std::byte{k % 2 == 0 ? e.offset : e.value};
                }
                if (!Dev::write(std::span<const std::byte>(tx.data(), bytes))) {
                    return false;
                }
                i += entries;
            } else if (!Regs::write8(w.offset, w.value)) {
                return false;
            }
        }
        return true;
    }

    /// Step 2, >= 5 ms after enter_hiz(): mixer, bridge, word length, gain, volume, mute fading,
    /// faults cleared, PLAY.
    static bool play() noexcept {
        if (!write_mixer()) {
            return false;
        }
        const std::uint8_t fade = static_cast<std::uint8_t>(static_cast<unsigned>(C.mute_time) << 4 | static_cast<unsigned>(C.mute_time));
        return select(0, 0) && Regs::write8(tas5805m::reg_device_ctrl_1, tas5805m::device_ctrl_1(C)) &&
               Regs::write8(tas5805m::reg_sap_ctrl1, static_cast<std::uint8_t>(C.word_length)) &&
               Regs::write8(tas5805m::reg_again, C.analog_gain) && set_volume(C.initial_volume) &&
               Regs::write8(tas5805m::reg_auto_mute_time, fade) &&
               Regs::write8(tas5805m::reg_fault_clear, tas5805m::fault_clear_analog) &&
               Regs::write8(tas5805m::reg_device_ctrl_2, tas5805m::ctrl_play);
    }

    /// HiZ; then >= 6 ms before the clocks or supplies go.
    static bool shutdown() noexcept { return Regs::write8(tas5805m::reg_device_ctrl_2, tas5805m::ctrl_hiz); }

    /// 0..255 (0 = mute), never above 0 dB.
    static bool set_volume(std::uint8_t volume) noexcept { return Regs::write8(tas5805m::reg_dig_vol, tas5805m::volume_register(volume)); }

    /// Soft mute (the chip ramps) while staying in PLAY.
    static bool mute(bool on) noexcept {
        const auto ctrl = Regs::read8(tas5805m::reg_device_ctrl_2);
        if (!ctrl) {
            return false;
        }
        return Regs::write8(tas5805m::reg_device_ctrl_2,
                            static_cast<std::uint8_t>(on ? *ctrl | tas5805m::ctrl2_mute : *ctrl & ~tas5805m::ctrl2_mute));
    }

    /// PLAY (true) or HiZ (false), keeping the other bits (the audio player's power()).
    static bool power(bool on) noexcept {
        const auto ctrl = Regs::read8(tas5805m::reg_device_ctrl_2);
        if (!ctrl) {
            return false;
        }
        return Regs::write8(tas5805m::reg_device_ctrl_2,
                            static_cast<std::uint8_t>((*ctrl & 0xFC) | (on ? tas5805m::ctrl_play : tas5805m::ctrl_hiz)));
    }

    /// POWER_STATE: 0 deep sleep, 1 sleep, 2 HiZ, 3 play.
    [[nodiscard]] static std::optional<std::uint8_t> power_state() noexcept { return Regs::read8(tas5805m::reg_power_state); }

    [[nodiscard]] static std::optional<tas5805m::Faults> faults() noexcept {
        std::array<std::byte, 4> rx{};
        if (!Regs::read(tas5805m::reg_chan_fault, rx)) {
            return std::nullopt;
        }
        return tas5805m::Faults{std::to_integer<std::uint8_t>(rx[0]), std::to_integer<std::uint8_t>(rx[1]),
                                std::to_integer<std::uint8_t>(rx[2]), std::to_integer<std::uint8_t>(rx[3])};
    }
    static bool clear_faults() noexcept { return Regs::write8(tas5805m::reg_fault_clear, tas5805m::fault_clear_analog); }

private:
    static bool write_mixer() noexcept {
        const auto m = tas5805m::mixer(C.mono_mix);
        std::array<std::byte, 1 + 16> tx{};
        tx[0] = std::byte{tas5805m::mixer_ll};
        for (std::size_t i = 0; i < 4; ++i) {
            for (std::size_t k = 0; k < 4; ++k) {
                tx[1 + 4 * i + k] = std::byte{static_cast<std::uint8_t>(m[i] >> (24 - 8 * k))};
            }
        }
        return select(0, 0) && Regs::write8(tas5805m::reg_dsp_misc, 0x86) && select(tas5805m::book_mixer, tas5805m::page_mixer) &&
               Dev::write(tx) && select(0, 0);
    }
};

}  // namespace rtos::devices
