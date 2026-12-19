// SPDX-License-Identifier: MIT
//
// 1-Wire (rtos/devices/onewire.hpp), the DS2482-100 master (ds2482.hpp) and DS18B20 thermometers
// (ds18b20.hpp) against a simulated DS2482 with simulated 1-Wire devices behind it. The DS2482
// model follows the datasheet: commands with their parameters, the read pointer each command
// leaves (status, read data, configuration), 1WB set for a few status reads after each 1-Wire
// command, the configuration's complement nibble, SPU cleared by the next 1-Wire command.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "rtos/devices/ds18b20.hpp"
#include "rtos/devices/ds2482.hpp"
#include "rtos/devices/onewire.hpp"
#include "sim_i2c.hpp"

namespace {

using namespace rtos::devices;
using namespace sim;

/// One device on the line: its ROM and a DS18B20 scratchpad.
struct OwDevice {
    onewire::Rom rom;
    std::array<std::uint8_t, 9> scratchpad{0x50, 0x05, 0x4B, 0x46, 0x7F, 0xFF, 0x0C, 0x10, 0};
    int conversions = 0;
    bool selected = false;

    void set_temperature(std::int16_t sixteenths) {
        scratchpad[0] = static_cast<std::uint8_t>(sixteenths);
        scratchpad[1] = static_cast<std::uint8_t>(sixteenths >> 8);
        seal();
    }
    void seal() { scratchpad[8] = onewire::crc8(std::span{scratchpad}.first<8>()); }
    [[nodiscard]] bool bit(int i) const { return (rom.bytes[static_cast<std::size_t>(i / 8)] >> (i % 8) & 1) != 0; }
};

onewire::Rom make_rom(std::uint8_t family, std::uint64_t serial) {
    onewire::Rom r;
    r.bytes[0] = family;
    for (int i = 0; i < 6; ++i) r.bytes[static_cast<std::size_t>(1 + i)] = static_cast<std::uint8_t>(serial >> (8 * i));
    r.bytes[7] = onewire::crc8(std::span{r.bytes}.first<7>());
    return r;
}

/// The DS2482-100 and the 1-Wire line behind it.
struct Ds2482Model {
    std::vector<OwDevice> devices;
    std::uint8_t config = 0, status = 0x10;  // RST after power-up
    std::uint8_t read_data = 0;
    enum class Ptr { Status, Data, Config } ptr = Ptr::Status;
    int busy_reads = 0;
    bool spu_seen = false;  ///< strong pullup was on while a byte went out
    std::vector<std::uint8_t> written;  ///< bytes written to the line

    // 1-Wire protocol state
    enum class Phase { Rom, Match, Function, ReadScratchpad, WriteScratchpad, Search } phase = Phase::Rom;
    int match_count = 0, search_bit = 0, read_index = 0, write_index = 0;
    onewire::Rom match{};

    std::vector<OwDevice*> selected() {
        std::vector<OwDevice*> s;
        for (auto& d : devices) if (d.selected) s.push_back(&d);
        return s;
    }

    void ow_reset() {
        phase = Phase::Rom;
        status = static_cast<std::uint8_t>((status & ~0x06) | (devices.empty() ? 0 : 0x02));
        for (auto& d : devices) d.selected = true;
    }

    void ow_write(std::uint8_t b) {
        written.push_back(b);
        if ((config & 0x04) != 0) spu_seen = true;
        switch (phase) {
            case Phase::Rom:
                if (b == 0xCC) phase = Phase::Function;
                if (b == 0x55) { phase = Phase::Match; match_count = 0; }
                if (b == 0xF0) { phase = Phase::Search; search_bit = 0; }
                break;
            case Phase::Match:
                match.bytes[static_cast<std::size_t>(match_count++)] = b;
                if (match_count == 8) {
                    for (auto& d : devices) d.selected = d.rom == match;
                    phase = Phase::Function;
                }
                break;
            case Phase::Function:
                if (b == 0x44) for (auto* d : selected()) ++d->conversions;
                if (b == 0xBE) { phase = Phase::ReadScratchpad; read_index = 0; }
                if (b == 0x4E) { phase = Phase::WriteScratchpad; write_index = 0; }
                break;
            case Phase::WriteScratchpad:
                for (auto* d : selected()) {
                    d->scratchpad[static_cast<std::size_t>(2 + write_index)] = b;
                    d->seal();
                }
                ++write_index;
                break;
            default:
                break;
        }
    }

    std::uint8_t ow_read() {
        std::uint8_t v = 0xFF;  // nobody drives: all ones
        if (phase == Phase::ReadScratchpad) {
            for (auto* d : selected()) v &= d->scratchpad[static_cast<std::size_t>(read_index)];
            ++read_index;
        }
        return v;
    }

    /// Search triplet: wired-AND of the participating devices' bit and complement.
    void triplet(bool dir) {
        bool id = true, cmp = true;
        for (auto* d : selected()) {
            id = id && d->bit(search_bit);
            cmp = cmp && !d->bit(search_bit);
        }
        bool taken = id && !cmp ? true : (!id && cmp ? false : (id && cmp ? true : dir));
        for (auto* d : selected()) if (d->bit(search_bit) != taken) d->selected = false;
        ++search_bit;
        status = static_cast<std::uint8_t>((status & 0x1F) | (id ? 0x20 : 0) | (cmp ? 0x40 : 0) | (taken ? 0x80 : 0));
    }

    Model model() {
        return {[this](const Bytes& t) {
                    const bool busy = busy_reads > 0;
                    switch (t[0]) {
                        case 0xF0: config = 0; status = 0x10; ptr = Ptr::Status; busy_reads = 0; return true;
                        case 0xE1:
                            ptr = t[1] == 0xF0 ? Ptr::Status : t[1] == 0xE1 ? Ptr::Data : Ptr::Config;
                            return t[1] == 0xF0 || t[1] == 0xE1 || t[1] == 0xC3;
                        case 0xD2:
                            if (busy || ((t[1] >> 4) ^ 0x0F) != (t[1] & 0x0F)) return false;
                            config = t[1] & 0x0F;
                            status &= static_cast<std::uint8_t>(~0x10);
                            ptr = Ptr::Config;
                            return true;
                        default:
                            break;
                    }
                    if (busy) return false;  // 1-Wire commands are not acknowledged while 1WB = 1
                    ptr = Ptr::Status;
                    busy_reads = 2;
                    switch (t[0]) {
                        case 0xB4: ow_reset(); break;
                        case 0xA5: ow_write(t[1]); break;
                        case 0x96: read_data = ow_read(); break;
                        case 0x78: triplet((t[1] & 0x80) != 0); break;
                        default: return false;
                    }
                    if (t[0] != 0xA5) config &= static_cast<std::uint8_t>(~0x04);  // SPU ends with the next command
                    return true;
                },
                [this](Bytes& rx) {
                    if (ptr == Ptr::Data) rx[0] = read_data;
                    else if (ptr == Ptr::Config) rx[0] = config;
                    else {
                        rx[0] = static_cast<std::uint8_t>(status | (busy_reads > 0 ? 0x01 : 0));
                        if (busy_reads > 0) --busy_reads;
                    }
                    return true;
                }};
    }
};

using Ow = Ds2482<SimI2c, {.address = 0x18}>;
static_assert(onewire::OneWireMaster<Ow>);

struct OneWire : ::testing::Test {
    Ds2482Model chip;
    void SetUp() override { SimI2c::reset(); }
    void attach() { SimI2c::models[0x18] = chip.model(); }
};

// The basic test: device reset, configuration with its complement nibble, a reset with presence.
TEST_F(OneWire, Ds2482InitAndPresence) {
    chip.devices.push_back({.rom = make_rom(0x28, 1)});
    attach();
    ASSERT_TRUE(Ow::init());
    EXPECT_EQ(chip.config, 0x01);  // APU
    EXPECT_TRUE(Ow::reset());
    chip.devices.clear();
    EXPECT_FALSE(Ow::reset());
}

TEST_F(OneWire, Crc8MatchesTheShiftRegisterOfTheDatasheet) {
    // Figure 9 of the DS18B20 datasheet as a bit-serial shift register, compared with crc8()
    auto shift_register = [](std::span<const std::uint8_t> d) {
        std::array<bool, 8> s{};
        for (auto byte : d)
            for (int i = 0; i < 8; ++i) {
                const bool in = ((byte >> i) & 1) != s[7];
                // X^8 + X^5 + X^4 + 1: stage 0 takes the feedback, stages 4 and 5 add it
                std::array<bool, 8> n{};
                n[0] = in;
                for (int k = 1; k < 8; ++k) n[static_cast<std::size_t>(k)] = s[static_cast<std::size_t>(k - 1)];
                n[4] = n[4] != in;
                n[5] = n[5] != in;
                s = n;
            }
        std::uint8_t v = 0;  // the register read out with stage 7 as the LSB... (bit-reversed)
        for (int k = 0; k < 8; ++k) v = static_cast<std::uint8_t>(v | (s[static_cast<std::size_t>(7 - k)] ? 1u << k : 0u));
        return v;
    };
    const std::array<std::uint8_t, 7> rom{0x28, 0x12, 0x34, 0x56, 0x78, 0x9A, 0x00};
    EXPECT_EQ(onewire::crc8(rom), shift_register(rom));
    std::array<std::uint8_t, 8> with_crc{};
    std::copy(rom.begin(), rom.end(), with_crc.begin());
    with_crc[7] = onewire::crc8(rom);
    EXPECT_EQ(onewire::crc8(with_crc), 0);  // the CRC over data and CRC is 0
}

TEST_F(OneWire, SearchFindsEveryDeviceOnce) {
    for (std::uint64_t s : {0x123456ULL, 0x123457ULL, 0xABCDEFULL, 0x1ULL}) chip.devices.push_back({.rom = make_rom(0x28, s)});
    chip.devices.push_back({.rom = make_rom(0x3A, 0x55)});  // a DS2413
    attach();
    ASSERT_TRUE(Ow::init());
    onewire::Search<Ow> all;
    std::vector<onewire::Rom> found;
    while (auto r = all.next()) found.push_back(*r);
    EXPECT_FALSE(all.failed());
    ASSERT_EQ(found.size(), 5u);
    for (auto& d : chip.devices) EXPECT_EQ(std::count(found.begin(), found.end(), d.rom), 1);

    onewire::Search<Ow> family{0x28};
    int n = 0;
    while (auto r = family.next()) {
        EXPECT_EQ(r->family(), 0x28);
        ++n;
    }
    EXPECT_EQ(n, 4);
}

TEST_F(OneWire, Ds18b20BusConvertsAllAndReadsEach) {
    chip.devices.push_back({.rom = make_rom(0x28, 7)});
    chip.devices.push_back({.rom = make_rom(0x28, 9)});
    chip.devices[0].set_temperature(0x0191);  // +25.0625 °C
    chip.devices[1].set_temperature(static_cast<std::int16_t>(0xFF5E));  // -10.125 °C
    attach();
    ASSERT_TRUE(Ow::init());
    Ds18b20Bus<Ow, 4, {.resolution = Ds18b20Resolution::bits12, .interval_ms = 1'000}> temps;
    ASSERT_EQ(temps.discover(), 2u);
    EXPECT_EQ(chip.devices[0].scratchpad[4], 0x7F);  // resolution written (Skip ROM, TH, TL, config)

    EXPECT_FALSE(temps.poll(0));      // Convert T for all
    EXPECT_EQ(chip.devices[0].conversions, 1);
    EXPECT_EQ(chip.devices[1].conversions, 1);
    EXPECT_FALSE(temps.poll(761));    // the command (10 ms) and tCONV (752 ms) not yet over
    EXPECT_TRUE(temps.poll(762));
    std::vector<std::int32_t> got{*temps.reading(0), *temps.reading(1)};
    std::sort(got.begin(), got.end());
    EXPECT_EQ(got, (std::vector<std::int32_t>{-1012, 2506}));
    EXPECT_FALSE(temps.poll(900));    // next conversion one interval after the last one
    EXPECT_FALSE(temps.poll(1'000));
    EXPECT_EQ(chip.devices[0].conversions, 2);
}

TEST_F(OneWire, Ds18b20CrcErrorGivesNoReading) {
    chip.devices.push_back({.rom = make_rom(0x28, 3)});
    chip.devices[0].set_temperature(0x0191);
    chip.devices[0].scratchpad[8] ^= 0x01;
    attach();
    ASSERT_TRUE(Ow::init());
    Ds18b20Bus<Ow, 2> temps;
    ASSERT_EQ(temps.discover(), 1u);
    chip.devices[0].scratchpad[8] ^= 0x01;  // configure() resealed it: break it again
    (void)temps.poll(0);
    EXPECT_TRUE(temps.poll(762));
    EXPECT_FALSE(temps.reading(0).has_value());
    EXPECT_EQ(temps.errors(0), 1u);
}

/// A master whose operations take the time of their slots (the longest: reset 1.25 ms, a bit 87 us plus
/// the master's own overhead), with the strong pullup's on time. Virtual time in us.
struct TimedMaster {
    static inline std::uint64_t now_us = 0, power_on_us = 0, powered_for_us = 0;
    static inline bool power = false;

    static void spend(std::uint64_t us) {
        if (power) {  // the first edge of the next operation ends the strong pullup
            powered_for_us = now_us - power_on_us;
            power = false;
        }
        now_us += us;
    }
    static bool reset() { return spend(1'250), true; }
    static bool write_byte(std::uint8_t) { return spend(1'200), true; }
    static bool write_byte_power(std::uint8_t) {
        spend(1'200);
        power = true;
        power_on_us = now_us;
        return true;
    }
    static std::optional<std::uint8_t> read_byte() { return spend(1'200), std::uint8_t{0}; }
    /// One device, ROM 28 00 .. 00 and its CRC.
    static std::optional<onewire::Triplet> triplet(bool) {
        static unsigned bit = 0;
        spend(300);
        const bool b = ((make_rom(0x28, 0).bytes[bit / 8] >> (bit % 8)) & 1) != 0;
        bit = (bit + 1) % 64;
        return onewire::Triplet{.id_bit = b, .complement_bit = !b, .direction = b};
    }
};
static_assert(onewire::OneWireMaster<TimedMaster>);

/// The strong pullup's on time for a conversion started at `start_us`, polled in every 1 ms tick.
template <Ds18b20Resolution R>
std::uint64_t parasite_supply_us(std::uint64_t start_us) {
    Ds18b20Bus<TimedMaster, 1, {.resolution = R, .parasite_power = true}> temps;
    EXPECT_EQ(temps.discover(), 1u);
    TimedMaster::now_us = start_us;
    EXPECT_FALSE(temps.poll(static_cast<std::uint32_t>(TimedMaster::now_us / 1'000)));
    EXPECT_TRUE(TimedMaster::power);
    while (!temps.poll(static_cast<std::uint32_t>(TimedMaster::now_us / 1'000))) {
        TimedMaster::now_us = (TimedMaster::now_us / 1'000 + 1) * 1'000;
    }
    return TimedMaster::powered_for_us;
}

// Regression: three causes together ended the supply of a parasite-powered DS18B20 before its maximum
// conversion time: the time was counted from poll()'s now_ms, the command takes milliseconds on the line
// after that, and reading the results (their reset pulse) ends the strong pullup.
TEST(Ds18b20Timing, StrongPullupLastsTheWholeConversion) {
    for (const std::uint64_t start : {5'000'000u, 5'000'999u}) {  // at a tick's beginning and end
        EXPECT_GE(parasite_supply_us<Ds18b20Resolution::bits9>(start), 93'750u);
        EXPECT_GE(parasite_supply_us<Ds18b20Resolution::bits10>(start), 187'500u);
        EXPECT_GE(parasite_supply_us<Ds18b20Resolution::bits11>(start), 375'000u);
        EXPECT_GE(parasite_supply_us<Ds18b20Resolution::bits12>(start), 750'000u);
    }
}

TEST_F(OneWire, ParasitePowerSetsTheStrongPullupForConvert) {
    chip.devices.push_back({.rom = make_rom(0x28, 4)});
    attach();
    ASSERT_TRUE(Ow::init());
    ASSERT_TRUE(Ds18b20<Ow>::convert(std::nullopt, true));
    EXPECT_TRUE(chip.spu_seen);
    EXPECT_EQ(chip.written.back(), 0x44);
    EXPECT_TRUE(Ow::reset());  // the next command ends the strong pullup
    EXPECT_EQ(chip.config & 0x04, 0);
}

}  // namespace
