// SPDX-License-Identifier: MIT
//
// The RF PLL's capacitor calibration and the channel set-up around it in rto5s's own code
// (docs/esp32s3-wifi-open.md, phase 4; facts in docs/esp32s3-wifi-hw/phy.md, "RF PLL capacitor").
// These replace libphy's functions of the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
// libphy or own (not this file)
int set_channel_rfpll_freq(std::int8_t channel, std::uint8_t xtal_code, std::int16_t offset_khz) noexcept;
void phy_freq_correct(unsigned on, std::int16_t offset) noexcept;
void pll_cap_mem_update(std::int16_t delta) noexcept;
void ets_delay_us(std::uint32_t us) noexcept;
int phy_printf(const char* format, ...);
// this file's functions, in the order they call each other
std::uint16_t read_pll_cap() noexcept;
void ram_write_pll_cap(std::uint16_t cap) noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }

/// The RF PLL's analog block on the I2C master (ESP-IDF regi2c: I2C_RFPLL 0x62).
constexpr unsigned rfpll = 98;

unsigned read_reg(unsigned block, unsigned host, unsigned r) noexcept {
    return rom::fn<unsigned(unsigned, unsigned, unsigned)>(Fn::i2c_readReg)(block, host, r);
}
unsigned read_mask(unsigned block, unsigned host, unsigned r, unsigned msb, unsigned lsb) noexcept {
    return rom::fn<unsigned(unsigned, unsigned, unsigned, unsigned, unsigned)>(Fn::i2c_readReg_Mask)(block, host, r,
                                                                                                    msb, lsb);
}
/// The PLL's lock comparator (register 12 bits 2..3): 0 = in range, 1 = capacitor too low, 2 = too
/// high (libphy's search moves the capacitor up for 1, down for 2).
unsigned pll_state() noexcept { return (read_reg(rfpll, 1, 12) >> 2) & 3; }
void write_cap(std::uint16_t cap) noexcept { rom::fn<void(unsigned)>(Fn::write_pll_cap)(cap); }
int saturate(int v, int max, int min) noexcept { return rom::fn<int(int, int, int)>(Fn::get_data_sat)(v, max, min); }
}  // namespace

extern "C" {

/// libphy's is empty: returns its argument.
unsigned get_pll_ref_code(unsigned value) noexcept { return value; }

/// Channel `channel` at the stored crystal, without frequency offset; phy_param 0x1F2 = channel.
void chip_v7_set_chan_ana(std::uint8_t channel) noexcept {
    set_channel_rfpll_freq(static_cast<std::int8_t>(channel), phy_param[pp::xtal_code], 0);
    phy_param[pp::channel] = channel;
}

/// The frequency offset `offset_khz` (rounded to 4 kHz, plus 8 x phy_param 0x11F if 0x11E is
/// set) into phy_param 0x0E0, the frequency correction, and the current channel again with it,
/// with the AGC off, in the PHY's critical section.
void chip_v7_set_chan_offset(std::int16_t offset_khz) noexcept {
    const auto state = rom::fn<unsigned()>(Fn::enter_critical_phy)();
    auto offset = static_cast<std::int16_t>((offset_khz + 2) & ~3);
    pp::put<std::int16_t>(pp::freq_offset_khz, offset);
    if (phy_param[pp::chan_offset] != 0) {
        offset = static_cast<std::int16_t>(offset + static_cast<std::int8_t>(phy_param[pp::chan_offset_value]) * 8);
        pp::put<std::int16_t>(pp::freq_offset_khz, offset);
    }
    phy_freq_correct(1, pp::get<std::int16_t>(pp::freq_offset_khz));
    rom::fn<void()>(Fn::disable_wifi_agc)();
    set_channel_rfpll_freq(static_cast<std::int8_t>(phy_param[pp::channel]), phy_param[pp::xtal_code],
                           pp::get<std::int16_t>(pp::freq_offset_khz));
    rom::fn<void()>(Fn::enable_wifi_agc)();
    rom::fn<void(unsigned)>(Fn::exit_critical_phy)(state);
}

/// The RF PLL's frequency offset in the 85 entries of its memory (analog master 0x0C4 bits 0..7 =
/// entry 1, 4, ..., 253): each entry's word (0x0C0 bits 0..23) + the change, written through 0x148
/// with the 0x0C4 bit 9 strobe; the change is `offset` x 9/4 (`mode` 0) or x 27/8 against the
/// last one (`*last`), which becomes it.
void correct_rfpll_offset(std::int16_t offset, std::uint8_t mode, std::int16_t* last) noexcept {
    const auto value = static_cast<std::int16_t>(mode == 0 ? (offset * 9) >> 2 : (offset * 27) >> 3);
    if (value == *last) {
        return;
    }
    const int change = value - *last;
    std::uint8_t entry = 1;
    for (int i = 0; i < 85; ++i) {
        reg(0x6000'E0C4) = (reg(0x6000'E0C4) & 0xFFFF'FF00u) | entry;
        const std::uint32_t word = reg(0x6000'E0C0);
        reg(0x6000'E148) = ((word & 0x00FF'FFFFu) + static_cast<std::uint32_t>(change)) | (word & 0xFF00'0000u);
        entry = static_cast<std::uint8_t>(entry + 3);
        reg(0x6000'E0C4) = reg(0x6000'E0C4) | 0x200u;
        reg(0x6000'E0C4) = reg(0x6000'E0C4) & ~0x200u;
    }
    *last = value;
}

/// The RF PLL capacitor (9 bits: register 1 bits 0..7, register 2 bit 4).
void ram_write_pll_cap(std::uint16_t cap) noexcept {
    rom::fn<void(unsigned, unsigned, unsigned, unsigned)>(Fn::i2c_writeReg)(rfpll, 1, 1, cap & 0xFF);
    rom::i2c_write_mask(rfpll, 1, 2, 4, 4, cap >> 8);
}

/// The capacitor the PLL's calibration found (register 5, register 7 bit 2 above).
std::uint16_t read_pll_cap() noexcept {
    const unsigned low = read_reg(rfpll, 1, 5);
    const unsigned high = read_mask(rfpll, 1, 7, 2, 2);
    return static_cast<std::uint16_t>((high << 8) + low);
}

/// The capacitor's in-range window around the calibrated value (docs: "RF PLL capacitor"):
/// register 11 bit 6 set, then down from it and up from it (ten values each, 20 µs per value): the
/// mean of the values at which the PLL is in range, from the first in-range one to the next
/// out-of-range one (the second pass ends at its first out-of-range value once the first found
/// any). The mean (or the calibrated value if none) is written; returns calibrated << 16 | mean.
std::uint32_t rfpll_cap_init_cal() noexcept {
    const std::uint16_t cap = read_pll_cap();
    rom::i2c_write_mask(rfpll, 1, 11, 6, 6, 1);
    const auto mirror = static_cast<std::uint16_t>(static_cast<std::uint16_t>(cap << 1) + 1);
    const auto first = static_cast<std::uint16_t>(cap + 1);
    const auto end = static_cast<std::uint16_t>(cap + 11);
    std::uint16_t sum = 0;
    std::uint8_t count = 0;
    for (std::uint8_t pass = 0; pass < 2; ++pass) {
        for (std::uint16_t at = first; at != end; at = static_cast<std::uint16_t>(at + 1)) {
            const auto value = pass == 0 ? static_cast<std::uint16_t>(mirror - at) : at;
            rom::fn<void(unsigned)>(Fn::write_pll_cap)(value);
            ets_delay_us(20);
            if (pll_state() == 0) {
                sum = static_cast<std::uint16_t>(sum + value);
                count = static_cast<std::uint8_t>(count + 1);
            } else if (count != 0) {
                break;
            }
        }
    }
    const std::uint32_t mean = count != 0 ? static_cast<std::uint32_t>(static_cast<int>(sum) / count) : cap;
    rom::fn<void(unsigned)>(Fn::write_pll_cap)(mean);
    ets_delay_us(5);
    return (static_cast<std::uint32_t>(cap) << 16) | mean;
}

/// The capacitor kept in range (docs: "RF PLL capacitor"): with `stored` and a stored capacitor
/// (phy_param 0x2A8), that one (0x2AA); else from the calibrated value in steps of 2 towards the
/// range (state 1: up, 2: down, 0: a state-2 edge is searched upwards), at most ten, 20 µs each;
/// at the edge the capacitor moves on by 2 (-6 or -4 at the edges found from state 0 or 2) and,
/// if the PLL is in range there, the change against the calibrated value goes into the PLL's
/// memory (`pll_cap_mem_update`). Returns that change (0 if none).
std::int16_t rfpll_cap_correct(std::uint8_t debug, std::uint8_t stored) noexcept {
    const std::uint16_t calibrated = read_pll_cap();
    const auto start_state = pll_state();
    const bool use_stored = stored != 0;
    const int direction = start_state != 2 ? 2 : -2;
    int step = direction;
    std::uint8_t steps = 1;
    unsigned state = 0;
    int cap = static_cast<std::int16_t>(calibrated);
    bool found = false;
    bool cached = false;
    for (std::uint8_t tries = 10;;) {
        const int value = saturate(static_cast<std::int16_t>(calibrated + direction * steps), 0x1FF, 0);
        cap = static_cast<std::int16_t>(value);
        if (use_stored && phy_param[pp::channel_set] != 0) {
            cap = static_cast<std::int16_t>(calibrated);
            cached = true;
            break;
        }
        write_cap(static_cast<std::uint16_t>(value));
        ets_delay_us(20);
        state = pll_state();
        if (start_state == 1 && state == 0) {
            found = true;
            step = 2;
            state = 0;
            break;
        }
        if (start_state == 0 && state == 2) {
            found = true;
            step = -6;
            state = 2;
            break;
        }
        if (start_state == 2 && state == 0) {
            found = true;
            step = -4;
            state = 0;
            break;
        }
        tries = static_cast<std::uint8_t>(tries - 1);
        if (tries == 0) {
            write_cap(calibrated);
            steps = 10;
            cap = static_cast<std::int16_t>(calibrated);
            break;
        }
        steps = static_cast<std::uint8_t>(steps + 1);
    }
    std::int16_t change = 0;
    if (cached && phy_param[pp::channel_set] != 0) {
        write_cap(pp::get<std::uint16_t>(pp::pll_cap));
    } else if (found) {
        const int next = saturate(static_cast<std::int16_t>(step + cap), 0x1FF, 0);
        cap = static_cast<std::int16_t>(next);
        write_cap(static_cast<std::uint16_t>(next));
        ets_delay_us(20);
        if (pll_state() == 0) {
            change = static_cast<std::int16_t>(next - calibrated);
            if (change != 0) {
                pll_cap_mem_update(change);
            }
        }
    }
    if (debug != 0) {
        phy_printf("%d,%d,%d,%d,%d,%d\n", change, static_cast<std::int16_t>(calibrated), cap, steps, start_state,
                   state);
    }
    return change;
}

}  // extern "C"
