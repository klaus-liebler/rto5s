// SPDX-License-Identifier: MIT
//
// The RF PLL's hardware frequency sequencer in rto5s's own code (docs/esp32s3-wifi-open.md,
// phase 4; facts in docs/esp32s3-wifi-hw/phy.md, "Hardware frequency change"): the frequency
// memory of the 85 channels 2400..2484 MHz, the I2C transfers the sequencer makes at a channel
// change, and the channel change through it. These replace libphy's functions of the same name
// (port/esp32s3/wifi/phy/replaced.txt).
#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
// own (phy_rf.cpp, phy_channel.cpp, phy_rfpll.cpp) or still libphy's
void rfpll_set_freq(std::uint32_t mhz, std::uint8_t xtal_code, std::int16_t offset_khz, std::uint8_t* out) noexcept;
void set_rfpll_freq(std::uint8_t xtal_code, std::uint16_t mhz, std::int16_t offset_khz, std::uint8_t* scratch) noexcept;
void wr_rf_freq_mem(std::uint8_t index, const std::uint32_t* words) noexcept;
std::uint16_t read_pll_cap() noexcept;
void correct_rfpll_offset(std::int16_t offset, std::uint8_t mode, std::int16_t* last) noexcept;
std::uint16_t get_bias_ref_code() noexcept;
void ets_delay_us(std::uint32_t us) noexcept;
// this file's functions that others call
void freq_get_i2c_data(std::uint8_t* host, std::uint8_t* block, std::uint8_t* reg, std::uint8_t* source_0,
                       std::uint8_t* value_0, std::uint8_t* source_1, std::uint8_t* value_1, std::uint8_t count,
                       std::uint8_t* first) noexcept;
void freq_i2c_write_set(const std::uint8_t* host, const std::uint8_t* block, const std::uint8_t* reg,
                        const std::uint8_t* source_0, const std::uint8_t* value_0, const std::uint8_t* source_1,
                        const std::uint8_t* value_1, std::uint8_t count, const std::uint8_t* first) noexcept;
void get_rf_freq_init() noexcept;
void freq_i2c_data_write() noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }

/// The RF PLL's analog block on the I2C master (ESP-IDF regi2c: I2C_RFPLL 0x62).
constexpr unsigned rfpll = 98;

// The analog I2C master's sequencer registers (DR_REG_I2C_ANA_MST_BASE 0x6000E000 + offset).
constexpr std::uintptr_t ana = 0x6000'E000;
constexpr std::uintptr_t control = ana + 0x0C4;  // bits 0..7 memory entry, 8 start, 9 memory write strobe,
                                                 // 10..14 transfer count, 16..23 (hw_init), 25 sequencer off
constexpr std::uintptr_t memory_read = ana + 0x0C0;
constexpr std::uintptr_t memory_write = ana + 0x148;
constexpr std::uintptr_t busy = ana + 0x168;     // bit 31: a transfer runs
constexpr std::uintptr_t channel_select = ana + 0x150;
constexpr std::uintptr_t channel_done = ana + 0x170;  // bits 17..23: the channel the sequencer set

/// The field `mask << shift` of register `r` = `value`.
void set_field(std::uintptr_t r, unsigned shift, std::uint32_t mask, std::uint32_t value) noexcept {
    reg(r) = (reg(r) & ~(mask << shift)) | (value << shift);
}

/// The sequencer's fixed I2C transfers (docs: "Hardware frequency change"): host, block, register,
/// the two data sources (bit 4 set: byte `low nibble` of the channel's frequency memory entry;
/// else a constant byte, `value`) - the three marked `runtime` take the current register value.
struct Transfer {
    std::uint8_t host, block, reg, source_0, value_0, source_1, value_1;
};
enum Runtime : std::uint8_t { fixed, rf99_0_clear4, rf99_0_set4, rf98_11 };
constexpr std::array<Transfer, 10> transfers = {{
    {1, 99, 0, 15, 0, 15, 0},
    {1, 98, 1, 16, 0, 16, 0},
    {1, 98, 2, 17, 0, 17, 0},
    {1, 99, 0, 0, 0, 0, 0},  // values: register 0 of block 99 without bit 4
    {1, 99, 3, 22, 0, 22, 0},
    {1, 99, 5, 20, 0, 20, 0},
    {1, 99, 4, 21, 0, 21, 0},
    {1, 99, 0, 1, 0, 1, 0},  // values: register 0 of block 99 with bit 4
    {1, 98, 11, 2, 0, 2, 0},  // values: register 11 of block 98
    {0, 103, 3, 3, 0xF0, 4, 0xF4},
}};
constexpr std::array<Runtime, 10> runtime_value = {fixed,       fixed, fixed, rf99_0_clear4, fixed,
                                                   fixed,       fixed, rf99_0_set4, rf98_11, fixed};

}  // namespace

extern "C" {

/// The sequencer's `count` transfers into the arrays (docs: "Hardware frequency change"); first
/// the PLL's register 11 bit 6 on and the TX capacitors of phy_param (ram_set_txcap_reg). Only
/// transfer 0 is marked first.
void freq_get_i2c_data(std::uint8_t* host, std::uint8_t* block, std::uint8_t* reg_, std::uint8_t* source_0,
                       std::uint8_t* value_0, std::uint8_t* source_1, std::uint8_t* value_1, std::uint8_t count,
                       std::uint8_t* first) noexcept {
    rom::i2c_write_mask(rfpll, 1, 11, 6, 6, 1);
    const auto rf98_11_value =
        static_cast<std::uint8_t>(rom::fn<unsigned(unsigned, unsigned, unsigned)>(Fn::i2c_readReg)(rfpll, 1, 11));
    const unsigned rf99_0 = rom::fn<unsigned(unsigned, unsigned, unsigned)>(Fn::i2c_readReg)(99, 1, 0);
    rom::fn<void(std::uint8_t*, unsigned)>(Fn::set_txcap_reg)(phy_param + pp::txcap, 6);
    for (std::uint8_t i = 0; i != count; i = static_cast<std::uint8_t>(i + 1)) {
        first[i] = 0;
        if (i >= transfers.size()) {
            continue;
        }
        const Transfer& t = transfers[i];
        host[i] = t.host;
        block[i] = t.block;
        reg_[i] = t.reg;
        source_0[i] = t.source_0;
        source_1[i] = t.source_1;
        std::uint8_t v0 = t.value_0;
        std::uint8_t v1 = t.value_1;
        switch (runtime_value[i]) {
            case rf99_0_clear4: v0 = v1 = static_cast<std::uint8_t>(rf99_0 & 0xEF); break;
            case rf99_0_set4: v0 = v1 = static_cast<std::uint8_t>(rf99_0 | 0x10); break;
            case rf98_11: v0 = v1 = rf98_11_value; break;
            case fixed: break;
        }
        value_0[i] = v0;
        value_1[i] = v1;
        first[i] = i == 0 ? 1 : 0;
    }
}

/// The `count` transfers into the sequencer: the count (control bits 10..14), the first mask
/// (0x164), hosts (4 bits, 0x100..0x108), block and register (16 bits, 0x0D8..0x0F4, 0x10C,
/// 0x110), the data sources (4 bits: source 1 at 0x0D0, 0x0D4, 0x124 bits 0..15, source 0 at
/// 0x11C, 0x120, 0x124 bits 16..31; their bit 4 in 0x128 and 0x12C) and the constant bytes
/// (0x0C8, 0x0CC, 0x114, 0x118; source 1's value first, then source 0's).
void freq_i2c_write_set(const std::uint8_t* host, const std::uint8_t* block, const std::uint8_t* reg_,
                        const std::uint8_t* source_0, const std::uint8_t* value_0, const std::uint8_t* source_1,
                        const std::uint8_t* value_1, std::uint8_t count, const std::uint8_t* first) noexcept {
    set_field(control, 10, 0x1F, count & 0x1Fu);
    std::uint32_t mask = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (first[i] == 1) {
            mask += 1u << i;
        }
    }
    reg(ana + 0x164) = mask;
    constexpr std::array<std::uintptr_t, 3> hosts = {ana + 0x100, ana + 0x104, ana + 0x108};
    for (unsigned i = 0; i < count; ++i) {
        set_field(hosts[(i >> 3) < 2 ? (i >> 3) : 2], (i & 7) * 4, 0xF, host[i] & 0xFu);
    }
    constexpr std::array<std::uintptr_t, 10> addresses = {ana + 0x0D8, ana + 0x0DC, ana + 0x0E0, ana + 0x0E4,
                                                          ana + 0x0E8, ana + 0x0EC, ana + 0x0F0, ana + 0x0F4,
                                                          ana + 0x10C, ana + 0x110};
    for (unsigned i = 0; i < count; ++i) {
        const unsigned pair = (i >> 1) < 9 ? (i >> 1) : 9;
        set_field(addresses[pair], (i & 1) * 16, 0xFFFF, (static_cast<std::uint32_t>(reg_[i]) << 8) | block[i]);
    }
    for (unsigned i = 0; i < count; ++i) {
        set_field(ana + 0x128, i, 1, (source_1[i] >> 4) & 1u);
        set_field(ana + 0x12C, i, 1, (source_0[i] >> 4) & 1u);
        const unsigned word = i >> 3;
        const unsigned shift = (i & 7) * 4;
        if (word == 0) {
            set_field(ana + 0x0D0, shift, 0xF, source_1[i] & 0xFu);
            set_field(ana + 0x11C, shift, 0xF, source_0[i] & 0xFu);
        } else if (word == 1) {
            set_field(ana + 0x0D4, shift, 0xF, source_1[i] & 0xFu);
            set_field(ana + 0x120, shift, 0xF, source_0[i] & 0xFu);
        } else {
            set_field(ana + 0x124, shift, 0xF, source_1[i] & 0xFu);
            set_field(ana + 0x124, shift + 16, 0xF, source_0[i] & 0xFu);
        }
    }
    constexpr std::array<std::uintptr_t, 4> constants = {ana + 0x0C8, ana + 0x0CC, ana + 0x114, ana + 0x118};
    for (unsigned i = 0; i < count; ++i) {
        if (const unsigned at = source_1[i] >> 2; at < 4) {
            set_field(constants[at], (source_1[i] & 3) * 8, 0xFF, value_1[i]);
        }
        if (const unsigned at = source_0[i] >> 2; at < 4) {
            set_field(constants[at], (source_0[i] & 3) * 8, 0xFF, value_0[i]);
        }
    }
}

/// The sequencer's transfers: freq_get_i2c_data into freq_i2c_write_set.
void freq_i2c_data_write() noexcept {
    constexpr std::uint8_t count = 10;
    std::array<std::uint8_t, count> host{}, block{}, reg_{}, source_0{}, value_0{}, source_1{}, value_1{}, first{};
    freq_get_i2c_data(host.data(), block.data(), reg_.data(), source_0.data(), value_0.data(), source_1.data(),
                      value_1.data(), count, first.data());
    freq_i2c_write_set(host.data(), block.data(), reg_.data(), source_0.data(), value_0.data(), source_1.data(),
                       value_1.data(), count, first.data());
}

/// The frequency memory of the 85 channels 2400..2484 MHz (docs: "Hardware frequency change"),
/// once (phy_param flags bit 5): the PLL tuned to 2437 MHz for register 6's band (bits 0..3, into
/// register 2) and to 2400 and 2464 MHz for the capacitor's slope; per channel word 0 = 0x80 |
/// band | capacitor bit 8 << 4 (bits 8..15) and capacitor bits 0..7, interpolated from 2400 MHz;
/// word 1 = the three divider bytes. phy_param 0x0E2 (the last offset) = 0.
void get_rf_freq_init() noexcept {
    if ((pp::get<std::uint32_t>(pp::flags) & (1u << 5)) != 0) {
        return;
    }
    const auto xtal = phy_param[pp::xtal_code];
    std::array<std::uint8_t, 16> divider{};
    rom::fn<void(unsigned)>(Fn::write_pll_cap)(200);
    rom::i2c_write_mask(rfpll, 1, 2, 7, 7, 0);
    set_rfpll_freq(xtal, 2437, 0, divider.data());
    const unsigned band = rom::i2c_read_mask(rfpll, 1, 6, 3, 0);
    rom::i2c_write_mask(rfpll, 1, 2, 3, 0, band);
    rom::i2c_write_mask(rfpll, 1, 2, 7, 7, 1);
    set_rfpll_freq(xtal, 2400, 0, divider.data());
    const auto cap_2400 = static_cast<std::int16_t>(read_pll_cap());
    set_rfpll_freq(xtal, 2464, 0, divider.data());
    const int slope = static_cast<std::int16_t>(read_pll_cap()) - cap_2400;
    int sum = 0;
    for (std::uint8_t i = 0; i < 85; ++i) {
        rfpll_set_freq(2400u + i, xtal, 0, divider.data());
        const int cap = rom::fn<int(int, int, int)>(Fn::get_data_sat)(
            static_cast<std::int16_t>(cap_2400 + sum / 64), 0x1FF, 0);
        const std::uint32_t high =
            ((static_cast<std::uint32_t>(static_cast<std::int16_t>(cap) >> 8) << 4) | band | 0x80u) & 0xFF;
        const std::array<std::uint32_t, 3> words = {
            (high << 8) | (static_cast<std::uint32_t>(cap) & 0xFF),
            (static_cast<std::uint32_t>(divider[0]) << 16) | (static_cast<std::uint32_t>(divider[1]) << 8) |
                divider[2],
            0};
        wr_rf_freq_mem(i, words.data());
        sum += slope;
    }
    pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | (1u << 5));
    pp::put<std::int16_t>(pp::rfpll_offset_last, 0);
}

/// The PLL tuned to `mhz` + `offset_khz` (divider bytes into `divider`), then its capacitor and
/// band as in the frequency memory's word 0: out[0] = capacitor bits 0..7, out[1] = 0x80 | band |
/// capacitor bit 8 << 4.
void get_rf_freq_cap(std::uint16_t mhz, std::int16_t offset_khz, std::uint8_t* divider, std::uint8_t* out) noexcept {
    set_rfpll_freq(phy_param[pp::xtal_code], mhz, offset_khz, divider);
    out[0] = static_cast<std::uint8_t>(rom::i2c_read_mask(rfpll, 1, 5, 7, 0));
    const unsigned high = rom::i2c_read_mask(rfpll, 1, 7, 2, 2);
    const unsigned band = rom::i2c_read_mask(rfpll, 1, 6, 3, 0);
    out[1] = static_cast<std::uint8_t>((high << 4) | band | 0x80u);
}

/// A stored frequency memory (85 entries of 8 bytes, two words each) into the sequencer, once
/// (phy_param flags bit 5 set, bit 4 not yet: then bit 4).
void write_freq_mem_all(const std::uint8_t* data) noexcept {
    if ((pp::get<std::uint32_t>(pp::flags) & 0x30u) != 0x20u) {
        return;
    }
    for (std::uint8_t i = 0; i < 85; ++i) {
        const auto to_word = rom::fn<std::uint32_t(const std::uint8_t*)>(Fn::phy_byte_to_word);
        const std::array<std::uint32_t, 3> words = {to_word(data + 8 * i), to_word(data + 8 * i + 4), 0};
        wr_rf_freq_mem(i, words.data());
    }
    pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | (1u << 4));
}

/// The capacitor in all 85 entries of the frequency memory moved by `delta` (word 0 bits 0..7 and
/// bit 12; bits 16..23 and bit 12's neighbours above cleared as libphy does).
void pll_cap_mem_update(std::int16_t delta) noexcept {
    std::uint8_t entry = 0;
    for (int i = 0; i < 85; ++i) {
        reg(control) = (reg(control) & 0xFFFF'FF00u) | entry;
        const std::uint32_t word = reg(memory_read);
        entry = static_cast<std::uint8_t>(entry + 3);
        const auto cap =
            static_cast<std::uint16_t>((((word >> 12) & 1u) << 8 | (word & 0xFF)) + static_cast<std::uint32_t>(delta));
        reg(memory_write) = (static_cast<std::uint32_t>(static_cast<std::int16_t>(cap) >> 8) << 12) |
                            (word & 0xEF00u) | (cap & 0xFFu);
        reg(control) = reg(control) | 0x200u;
        reg(control) = reg(control) & ~0x200u;
    }
}

/// The sequencer set up (docs: "Hardware frequency change"): the bias reference code into
/// phy_param 0x0DE, the frequency memory, the transfers; MAC 0x09C bits 16..31 = 0x0C80, control
/// bits 16..19 = `a`, 20..23 = `b`, bits 24 and 30 on, 29 off.
void set_chan_freq_hw_init(std::uint8_t a, std::uint8_t b) noexcept {
    pp::put<std::int16_t>(pp::bias_ref_code, get_bias_ref_code());
    get_rf_freq_init();
    freq_i2c_data_write();
    reg(0x6003'509C) = (reg(0x6003'509C) & 0xFFFFu) | 0x0C80'0000u;
    set_field(control, 16, 0xF, a & 0xFu);
    set_field(control, 20, 0xF, b & 0xFu);
    reg(control) = reg(control) | 0x0100'0000u;
    reg(control) = reg(control) | 0x4000'0000u;
    reg(control) = reg(control) & ~0x2000'0000u;
}

/// The channel `index` (MHz above 2400) through the sequencer: its offset into the memory
/// (correct_rfpll_offset), the channel into 0x150 bits 20..27 and the entry index * 2 into the
/// control's bits 0..7; start (bit 8) after the sequencer is idle, up to three times until it
/// reports the channel; phy_param 0x2AA = the PLL capacitor.
void set_chan_freq_sw_start(std::uint8_t index, std::int16_t offset_khz, std::uint8_t mode) noexcept {
    reg(control) = reg(control) & ~0x100u;
    correct_rfpll_offset(offset_khz, mode, reinterpret_cast<std::int16_t*>(phy_param + pp::rfpll_offset_last));
    set_field(channel_select, 20, 0xFF, index);
    set_field(control, 0, 0xFF, static_cast<std::uint8_t>(index * 2));
    for (std::uint8_t tries = 3; tries != 0; --tries) {
        while ((reg(busy) & 0x8000'0000u) != 0) {
        }
        reg(control) = reg(control) | 0x100u;
        reg(control) = reg(control) & ~0x100u;
        ets_delay_us(1);
        while ((reg(busy) & 0x8000'0000u) != 0) {
        }
        if (((reg(channel_done) >> 17) & 0x7F) == index) {
            break;
        }
    }
    pp::put<std::uint16_t>(pp::pll_cap, read_pll_cap());
}

/// Waits while the sequencer runs a transfer.
void wait_freq_set_busy() noexcept {
    while ((reg(busy) & 0x8000'0000u) != 0) {
    }
}

/// The sequencer on (control bit 25 off).
void ram_phy_en_hw_set_freq() noexcept { reg(control) = reg(control) & ~0x0200'0000u; }

/// The sequencer off (control bit 25), then 2 µs.
void ram_phy_dis_hw_set_freq() noexcept {
    reg(control) = reg(control) | 0x0200'0000u;
    ets_delay_us(2);
}

}  // extern "C"
