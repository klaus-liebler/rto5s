// SPDX-License-Identifier: MIT
//
// The analog I2C bus's PHY-side functions in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4;
// facts in docs/esp32s3-wifi-hw/phy.md, "Analog I2C"): the init values of the analog blocks, the
// TX capacitors, the BBPLL and bias set-up, register access through the ROM's master functions.
// These replace libphy's functions of the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <algorithm>
#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }

// Analog blocks on the I2C master (ESP-IDF regi2c_defs.h and libphy's calls).
constexpr unsigned rfpll = 98;
constexpr unsigned bbpll = 102;
constexpr unsigned bbtop = 103;
constexpr unsigned bias = 106;
constexpr unsigned txcap = 107;

unsigned read_reg(unsigned block, unsigned host, unsigned r) noexcept {
    return rom::fn<unsigned(unsigned, unsigned, unsigned)>(Fn::i2c_readReg)(block, host, r);
}

/// The I2C master's clock gates (0x6000E048 bits 4..16): which masters run.
constexpr std::uintptr_t master_gates = 0x6000'E048;
void set_master_gates(std::uint32_t gates) noexcept {
    reg(master_gates) = (reg(master_gates) & 0xFFFE'000Fu) | gates;
}
}  // namespace

extern "C" {

/// libphy's are empty (weak, for another core's lock); rto5s has one core on the analog bus.
void phy_i2c_enter_critical() noexcept {}
void phy_i2c_exit_critical() noexcept {}

/// The init values of the analog blocks into phy_param 0x0BD..0x0D0 (written by
/// ram_phy_i2c_init1): block 107 registers 1..11 (0x0BD..0x0C6), then the RF PLL's, its SDM's,
/// block 100's and 103's (0x0C7..0x0D0); two depend on the chip package (version 1 or not).
void phy_get_i2c_data() noexcept {
    const bool package1 = phy_param[pp::chip_pkg] == 1;
    constexpr std::array<std::uint8_t, 20> values = {27, 119, 0,   0,   10,  8,   95,  10,  116, 5,
                                                     127, 0,  0xF0, 2,  63, 0xA8, 0xF3, 0x94, 68, 38};
    for (std::size_t i = 0; i < values.size(); ++i) {
        phy_param[pp::i2c_init + i] = values[i];
    }
    phy_param[pp::i2c_init + 2] = package1 ? 7 : 8;
    phy_param[pp::i2c_init + 3] = package1 ? 148 : 164;
}

/// The TX capacitors of `channel` (channels 1..3: the values of channel 1, 4..8: of 6, else of
/// 11; from `caps` [channel * 3 + stage], or with phy_param 0x2CD from 0x2CE [stage * 3 +
/// channel]): stage 0 into block 107 register 1 bits 0..3, stages 1 and 2 into register 2 bits
/// 0..3 and 4..7, and into phy_param's I2C init values (0x0BD bits 0..3, 0x0BE).
void ram_set_txcap_reg(const std::uint8_t* caps, std::uint8_t channel) noexcept {
    const unsigned column = channel < 4 ? 0 : (channel <= 8 ? 1 : 2);
    const bool alternative = phy_param[pp::txcap_alt_on] != 0;
    std::array<std::uint8_t, 3> out{};
    for (unsigned stage = 0; stage < 3; ++stage) {
        out[stage] = alternative ? phy_param[pp::txcap_alt + stage * 3 + column] : caps[column * 3 + stage];
    }
    rom::i2c_write_mask(txcap, 0, 1, 3, 0, out[0]);
    const auto both = static_cast<std::uint8_t>((static_cast<std::int8_t>(out[2]) << 4) | out[1]);
    rom::i2c_write(txcap, 0, 2, both);
    phy_param[pp::i2c_init] = static_cast<std::uint8_t>((phy_param[pp::i2c_init] & 0xF0) | out[0]);
    phy_param[pp::i2c_init + 1] = both;
}

/// The analog blocks' init values (phy_param 0x0BD..0x0D0, phy_get_i2c_data) in one parallel
/// transfer (ROM rom_i2c_paral_write_num): block 107 registers 1..8, 10, 11, then the other
/// blocks' ten; the master gates of block 107 for it, afterwards all on. If block 105 register 4
/// bits 0..3 read 0, the SAR2 init code (ROM rom_i2c_sar2_init_code, 1400).
void ram_phy_i2c_init1() noexcept {
    phy_i2c_enter_critical();
    std::array<std::uint8_t, 10> block_a{};
    block_a.fill(txcap);
    std::array<std::uint8_t, 10> reg_a = {1, 2, 3, 4, 5, 6, 7, 8, 10, 11};
    std::array<std::uint8_t, 10> block_b = {98, 98, 98, 98, 98, 98, 99, 100, 100, 103};
    std::array<std::uint8_t, 10> reg_b = {3, 8, 10, 9, 4, 0, 1, 8, 4, 2};
    std::array<std::uint8_t, 10> value_a{};
    std::array<std::uint8_t, 10> value_b{};
    for (std::size_t i = 0; i < 10; ++i) {
        value_a[i] = phy_param[pp::i2c_init + i];
        value_b[i] = phy_param[pp::i2c_init + 10 + i];
    }
    const unsigned mask = rom::fn<unsigned(unsigned)>(Fn::get_i2c_mst0_mask)(txcap);
    set_master_gates(((mask >> 4) & 0x1FFFu) << 4);
    rom::fn<void(std::uint8_t*, std::uint8_t*, std::uint8_t*, std::uint8_t*, std::uint8_t*, std::uint8_t*, unsigned,
                 unsigned)>(Fn::i2c_paral_write_num)(block_a.data(), reg_a.data(), value_a.data(), block_b.data(),
                                                     reg_b.data(), value_b.data(), 10, 0);
    set_master_gates(0x1FE00u);
    if (rom::i2c_read_mask(105, 0, 4, 3, 0) == 0) {
        rom::fn<void(unsigned)>(Fn::i2c_sar2_init_code)(1400);
    }
    phy_i2c_exit_critical();
}

/// The I2C host of `block`: 1 for the blocks 98, 99, 100, 103 and 107, else 0. Also turns all
/// master gates on (as libphy does).
std::uint8_t ram_get_i2c_hostid(std::uint8_t block) noexcept {
    const auto i = static_cast<std::uint8_t>(block - 98);
    const std::uint8_t host = i <= 9 && ((1u << i) & 0x227u) != 0 ? 1 : 0;
    set_master_gates(0x1FE00u);
    return host;
}

/// Register `r` of `block` through the ROM's transfer (rom_chip_i2c_readReg_org) with the block's
/// read mask and host, in the PHY's critical section.
std::uint8_t ram_chip_i2c_readReg(std::uint8_t block, std::uint8_t /*host*/, std::uint8_t r) noexcept {
    const auto state = rom::fn<unsigned()>(Fn::enter_critical_phy)();
    phy_i2c_enter_critical();
    const unsigned mask = rom::fn<unsigned(unsigned)>(Fn::get_i2c_read_mask)(block);
    const unsigned host = rom::fn<unsigned(unsigned)>(Fn::get_i2c_hostid)(block);
    const auto value = static_cast<std::uint8_t>(
        rom::fn<unsigned(unsigned, unsigned, unsigned, unsigned)>(Fn::chip_i2c_readReg_org)(block, mask, host, r));
    phy_i2c_exit_critical();
    rom::fn<void(unsigned)>(Fn::exit_critical_phy)(state);
    return value;
}

/// `data` into register `r` of `block`: the transfer word (block, register << 8, data << 16,
/// write 0x05000000) into the block's host register (0x6000E000 + 4 * host), then wait while bit
/// 25 (busy) is set; in the PHY's critical section.
void ram_chip_i2c_writeReg(std::uint8_t block, std::uint8_t /*host*/, std::uint8_t r, std::uint8_t data) noexcept {
    const auto state = rom::fn<unsigned()>(Fn::enter_critical_phy)();
    phy_i2c_enter_critical();
    const unsigned host = rom::fn<unsigned(unsigned)>(Fn::get_i2c_hostid)(block);
    volatile std::uint32_t& transfer = reg(0x6000'E000u + 4 * host);
    transfer = 0x0500'0000u | static_cast<std::uint32_t>(data) << 16 | static_cast<std::uint32_t>(r) << 8 | block;
    while ((transfer & 0x0200'0000u) != 0) {
    }
    phy_i2c_exit_critical();
    rom::fn<void(unsigned)>(Fn::exit_critical_phy)(state);
}

/// Block 103's init values after a wake-up: its bias pairs, the values of phy_param 0x167..0x16E
/// (register 29: 0x16D less 10, at least 5), register 56 = 255, register 2 bits 2..3 = 1; the RF
/// PLL's registers 0, 11 and 2.
void phy_i2c_init2() noexcept {
    const auto write = [](unsigned r, unsigned v) { rom::i2c_write(bbtop, 0, r, v); };
    constexpr std::array<std::array<std::uint8_t, 2>, 12> fixed = {{{36, 72},
                                                                    {40, 72},
                                                                    {37, 8},
                                                                    {41, 8},
                                                                    {44, 136},
                                                                    {48, 136},
                                                                    {45, 136},
                                                                    {49, 136},
                                                                    {52, 17},
                                                                    {53, 17},
                                                                    {54, 0},
                                                                    {55, 0}}};
    for (const auto& [r, v] : fixed) {
        write(r, v);
    }
    const auto value = [](unsigned i) -> unsigned { return phy_param[pp::bbtop_init + i]; };
    write(4, value(0));
    write(5, value(0));
    const unsigned r29 = std::max<unsigned>(static_cast<std::uint16_t>(value(6) - 10), 5);
    write(12, value(1));
    write(13, value(1));
    write(6, value(2));
    write(7, value(2));
    write(14, value(3));
    write(15, value(3));
    write(20, value(4));
    write(21, value(4));
    write(28, value(6));
    write(29, r29 & 0xFF);
    write(22, value(5));
    write(23, value(5));
    write(30, value(7));
    write(31, value(7));
    write(56, 255);
    rom::i2c_write_mask(bbtop, 0, 2, 3, 2, 1);
    rom::i2c_write(rfpll, 1, 0, 168);
    rom::i2c_write(rfpll, 1, 11, 72);
    rom::i2c_write(rfpll, 1, 2, 136);
}

/// After a power-down block 103 reads 16 in registers 4 and 6: then its init values again.
void phy_i2c_bbtop_wakeup() noexcept {
    const unsigned r4 = read_reg(bbtop, 0, 4);
    const unsigned r6 = read_reg(bbtop, 0, 6);
    if (r4 == 16 && r6 == 16) {
        phy_i2c_init2();
    }
}

/// The bias block (106) on: register 0 = 252, register 1 = 127 (chip package 1) or 124; off: both
/// 119.
void bias_reg_set(std::uint8_t on) noexcept {
    if (on != 0) {
        rom::i2c_write(bias, 0, 0, 252);
        rom::i2c_write(bias, 0, 1, phy_param[pp::chip_pkg] == 1 ? 127 : 124);
    } else {
        rom::i2c_write(bias, 0, 0, 119);
        rom::i2c_write(bias, 0, 1, 119);
    }
}

/// The BBPLL's (block 102) register 9 bits 2..3 = 3 and 4..5 = 2, register 10 bits 0..1 = 1, both
/// into phy_param 0x0D1/0x0D2; register 5 bit 7 off unless phy_param 0x2A6, then into 0x2A1.
void i2c_bbpll_set() noexcept {
    rom::i2c_write_mask(bbpll, 0, 9, 3, 2, 3);
    rom::i2c_write_mask(bbpll, 0, 9, 5, 4, 2);
    rom::i2c_write_mask(bbpll, 0, 10, 1, 0, 1);
    phy_param[pp::bbpll_9] = static_cast<std::uint8_t>(read_reg(bbpll, 0, 9));
    phy_param[pp::bbpll_10] = static_cast<std::uint8_t>(read_reg(bbpll, 0, 10));
    if (phy_param[pp::bbpll_keep_5] == 0) {
        rom::i2c_write_mask(bbpll, 0, 5, 7, 7, 0);
    }
    phy_param[pp::bbpll_5] = static_cast<std::uint8_t>(read_reg(bbpll, 0, 5));
}

}  // extern "C"
