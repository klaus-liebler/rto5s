// SPDX-License-Identifier: MIT
//
// External chip drivers (rtos/devices/) against simulated buses: INA226, VL53L0X, TOFSense, TCS34725 on
// a register-file I2C bus, BME280 compensation; HX711 bit decoding; TMC2209 and Feetech protocol frames and a
// TMC2209 that answers on a single-wire line (with echo); WS2812 bit slots.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <vector>

#include "rtos/devices/feetech_sts.hpp"
#include "rtos/devices/hx711.hpp"
#include "rtos/devices/ina226.hpp"
#include "rtos/devices/tcs34725.hpp"
#include "rtos/devices/tmc2209.hpp"
#include "rtos/devices/tofsense_f.hpp"
#include "rtos/devices/vl53l0x.hpp"
#include "rtos/devices/ws2812.hpp"
#include "rtos/devices/ch224q.hpp"
#include "rtos/devices/bme280.hpp"
#include <cmath>

namespace {

using namespace rtos::devices;

// ---- I2C: a device = registers addressed by the first byte written (the pointer, as the chip
// sees it), each holding the bytes last written to it; a read returns them ------------------

struct FakeI2c {
    enum class Result { Ok, Nack };
    using Device = std::map<std::uint8_t, std::vector<std::uint8_t>>;
    static inline std::map<std::uint8_t, Device> devices;
    static inline std::uint8_t pointer = 0;

    static Result write_read(std::uint8_t address, std::span<const std::byte> tx, std::span<std::byte> rx) {
        auto it = devices.find(address);
        if (it == devices.end()) {
            return Result::Nack;
        }
        if (!tx.empty()) {
            pointer = std::to_integer<std::uint8_t>(tx[0]);
            if (tx.size() > 1) {
                auto& r = it->second[pointer];
                r.clear();
                for (std::size_t i = 1; i < tx.size(); ++i) r.push_back(std::to_integer<std::uint8_t>(tx[i]));
            }
        }
        const auto& r = it->second[pointer];
        for (std::size_t i = 0; i < rx.size(); ++i) {
            rx[i] = std::byte{i < r.size() ? r[i] : std::uint8_t{0}};
        }
        return Result::Ok;
    }
    static void set(std::uint8_t address, std::uint8_t reg, std::vector<std::uint8_t> bytes) {
        devices[address][reg] = std::move(bytes);
    }
    static void set16(std::uint8_t address, std::uint8_t reg, std::uint16_t v) {
        set(address, reg, {static_cast<std::uint8_t>(v >> 8), static_cast<std::uint8_t>(v)});
    }
    static std::vector<std::uint8_t> get(std::uint8_t address, std::uint8_t reg) { return devices[address][reg]; }
    static void reset() { devices.clear(); }
};
static_assert(I2cBus<FakeI2c>);

TEST(Ina226, CalibrationAtCompileTime) {
    // FCU: 10 mOhm, 8 A -> current LSB 244.141 uA, CAL = 0.00512 / (244.141e-6 * 0.01) = 2097
    using Fcu = Ina226<FakeI2c, {.shunt_micro_ohm = 10'000, .max_current_ma = 8'000}>;
    static_assert(Fcu::calibration == 2097);
    // datasheet example (7.5.1): 2 mOhm, 15 A max -> LSB 457.8 uA, CAL 5592
    static_assert(Ina226<FakeI2c, {.shunt_micro_ohm = 2'000, .max_current_ma = 15'000}>::calibration == 5592);
}

TEST(Ina226, InitAndReadScaleTheRegisters) {
    FakeI2c::reset();
    using Monitor = Ina226<FakeI2c, {.shunt_micro_ohm = 10'000, .max_current_ma = 8'000}>;
    FakeI2c::set16(0x40, 0xFE, 0x5449);
    ASSERT_TRUE(Monitor::probe());
    ASSERT_TRUE(Monitor::init());
    EXPECT_EQ(FakeI2c::get(0x40, 0x05), (std::vector<std::uint8_t>{2097 >> 8, 2097 & 0xFF}));
    EXPECT_EQ(FakeI2c::get(0x40, 0x00), (std::vector<std::uint8_t>{0x43, 0x27}));
    FakeI2c::set16(0x40, 0x02, 16'000);  // 20.000 V
    FakeI2c::set16(0x40, 0x01, 0xFF38);  // -200 * 2.5 uV
    FakeI2c::set16(0x40, 0x04, 4096);    // 4096 * 244.141 uA = 1000 mA
    FakeI2c::set16(0x40, 0x03, 820);     // 820 * 25 * 244.141 uA = 5004 mW
    const auto m = Monitor::read();
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(m->bus_mv, 20'000);
    EXPECT_EQ(m->shunt_uv, -500);
    EXPECT_EQ(m->current_ma, 1000);
    EXPECT_EQ(m->power_mw, 5004u);
    FakeI2c::devices.erase(0x40);
    EXPECT_FALSE(Monitor::read().has_value()) << "no device: nullopt";
}

TEST(Ch224q, ProbeFindsEitherAddress) {
    FakeI2c::reset();
    EXPECT_FALSE(Ch224q<FakeI2c>::probe());
    EXPECT_EQ(Ch224q<FakeI2c>::address(), 0);
    EXPECT_FALSE(Ch224q<FakeI2c>::status().has_value()) << "no chip: no status";
    FakeI2c::set(0x23, 0x09, {0x00});
    ASSERT_TRUE(Ch224q<FakeI2c>::probe());
    EXPECT_EQ(Ch224q<FakeI2c>::address(), 0x23);
    FakeI2c::set(0x22, 0x09, {0x00});
    ASSERT_TRUE(Ch224q<FakeI2c>::probe());
    EXPECT_EQ(Ch224q<FakeI2c>::address(), 0x22) << "0x22 is tried first";
}

TEST(Ch224q, StatusCurrentAndRequests) {
    FakeI2c::reset();
    using Pd = Ch224q<FakeI2c>;
    FakeI2c::set(0x22, 0x09, {0x28});  // PD handshaken, EPR offered (datasheet register 0x09)
    FakeI2c::set(0x22, 0x50, {60});    // 60 x 50 mA
    ASSERT_TRUE(Pd::probe());
    const auto s = Pd::status();
    ASSERT_TRUE(s.has_value());
    EXPECT_TRUE(s->pd());
    EXPECT_TRUE(s->epr_offered());
    EXPECT_FALSE(s->bc() || s->qc2() || s->qc3() || s->epr() || s->avs_offered());
    EXPECT_TRUE(s->any());
    EXPECT_EQ(Pd::max_current_ma(), 3000u);
    ASSERT_TRUE(Pd::request(Ch224Voltage::V20));
    EXPECT_EQ(FakeI2c::get(0x22, 0x0A), std::vector<std::uint8_t>{4});
    ASSERT_TRUE(Pd::request_pps(9'000));  // the voltage first (100 mV), then the PPS mode
    EXPECT_EQ(FakeI2c::get(0x22, 0x53), std::vector<std::uint8_t>{90});
    EXPECT_EQ(FakeI2c::get(0x22, 0x0A), std::vector<std::uint8_t>{6});
    EXPECT_FALSE(Pd::request_pps(26'000)) << "above 25.5 V";
    ASSERT_TRUE(Pd::request_avs(17'500));  // 700 x 25 mV, high byte first
    EXPECT_EQ(FakeI2c::get(0x22, 0x51), std::vector<std::uint8_t>{0x02});
    EXPECT_EQ(FakeI2c::get(0x22, 0x52), std::vector<std::uint8_t>{0xBC});
    EXPECT_EQ(FakeI2c::get(0x22, 0x0A), std::vector<std::uint8_t>{7});
    std::vector<std::uint8_t> caps(48);
    for (std::size_t i = 0; i < caps.size(); ++i) caps[i] = static_cast<std::uint8_t>(i);
    FakeI2c::set(0x22, 0x60, caps);
    std::array<std::byte, 48> got{};
    ASSERT_TRUE(Pd::power_data(got));
    EXPECT_EQ(std::to_integer<int>(got[0]), 0);
    EXPECT_EQ(std::to_integer<int>(got[47]), 47) << "0x60..0x8F in one read";
}

TEST(Vl53l0x, StartPollAndClear) {
    FakeI2c::reset();
    using Tof = Vl53l0x<FakeI2c>;
    FakeI2c::set(0x29, 0xC0, {0xEE});
    ASSERT_TRUE(Tof::probe());
    ASSERT_TRUE(Tof::start());
    EXPECT_EQ(FakeI2c::get(0x29, 0x00), std::vector<std::uint8_t>{0x01});
    EXPECT_FALSE(Tof::poll().has_value()) << "not ready";
    FakeI2c::set(0x29, 0x13, {0x04});
    FakeI2c::set16(0x29, 0x1E, 312);
    EXPECT_EQ(Tof::poll(), 312);
    EXPECT_EQ(FakeI2c::get(0x29, 0x0B), std::vector<std::uint8_t>{0x01}) << "interrupt cleared";
}

TEST(TofSense, ProbeAndReading) {
    FakeI2c::reset();
    using Tof = TofSense<FakeI2c, tofsense::address(2)>;
    static_assert(Tof::address == 0x0A);
    EXPECT_FALSE(Tof::probe()) << "no module";
    FakeI2c::set(0x0A, 0x0C, {0x00, 0x02, 0xFF, 0xFF});  // UART mode, ID 2
    EXPECT_FALSE(Tof::probe()) << "not in I2C mode";
    FakeI2c::set(0x0A, 0x0C, {0x03, 0x05, 0xFF, 0xFF});  // I2C, ID 5
    EXPECT_FALSE(Tof::probe()) << "another ID than the address says";
    FakeI2c::set(0x0A, 0x0C, {0x03, 0x02, 0xFF, 0xFF});
    ASSERT_TRUE(Tof::probe());
    // distance 0x24 (32 bit) and status/signal 0x28 in one read of 8 bytes, little-endian
    FakeI2c::set(0x0A, 0x24, {0xAD, 0x08, 0x00, 0x00, 0x01, 0x00, 0x34, 0x12});
    auto m = Tof::read();
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(m->distance_mm, 2221u);  // the manual's example: ad 08 00
    EXPECT_TRUE(m->valid);
    EXPECT_EQ(m->signal_strength, 0x1234);
    FakeI2c::set(0x0A, 0x24, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    m = Tof::read();
    ASSERT_TRUE(m.has_value());
    EXPECT_FALSE(m->valid) << "distance status 0: invalid";
    FakeI2c::reset();
    EXPECT_FALSE(Tof::read().has_value());
}

TEST(Tcs34725, IntegrationTimeAndBlockRead) {
    FakeI2c::reset();
    // the FCU's former setting ATIME 0xC0 = 64 cycles = 153.6 ms
    using Color = Tcs34725<FakeI2c, {.integration_ms = 154, .gain = Tcs34725Gain::X4}>;
    static_assert(Color::atime_register == 0xC0);
    static_assert(Tcs34725<FakeI2c, {.integration_ms = 614}>::atime_register == 0x00);
    // the chip sees command byte | register: ID at 0x80 | 0x12
    FakeI2c::set(0x29, 0x92, {0x44});
    ASSERT_TRUE(Color::probe());
    ASSERT_TRUE(Color::power_on());
    EXPECT_EQ(FakeI2c::get(0x29, 0x81), std::vector<std::uint8_t>{0xC0});
    EXPECT_EQ(FakeI2c::get(0x29, 0x8F), std::vector<std::uint8_t>{0x01});
    ASSERT_TRUE(Color::enable());
    EXPECT_EQ(FakeI2c::get(0x29, 0x80), std::vector<std::uint8_t>{0x03});
    // one block read with auto-increment: command | 0x20 | CDATAL = 0xB4
    FakeI2c::set(0x29, 0xB4, {0x10, 0x01, 0x20, 0x00, 0x30, 0x00, 0x40, 0x00});
    const auto c = Color::read();
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ(c->clear, 0x0110);
    EXPECT_EQ(c->red, 0x20);
    EXPECT_EQ(c->blue, 0x40);
}

// ---- HX711 -----------------------------------------------------------------------------------

TEST(Hx711, DecodesEverySecondSampledBit) {
    // value 0x800001 (most negative + 1): data bits on positions 6, 4, 2, 0 of bytes 0..5
    std::array<std::byte, 8> rx{};
    rx[0] = std::byte{0x40};  // bit 23
    rx[5] = std::byte{0x01};  // bit 0
    EXPECT_EQ(hx711::decode(rx), -8'388'607);
    rx = {};
    rx[5] = std::byte{0x05};  // bits 1 and 0: 3
    EXPECT_EQ(hx711::decode(rx), 3);
    rx.fill(std::byte{0xFF});  // all ones: -1 (odd sample bits are ignored)
    EXPECT_EQ(hx711::decode(rx), -1);
    constexpr auto tx = hx711::clock_pattern(Hx711Gain::A64);
    static_assert(tx[0] == std::byte{0x55} && tx[6] == std::byte{0x54} && tx[7] == std::byte{0x00});
}

// ---- TMC2209 ---------------------------------------------------------------------------------

TEST(Tmc2209, DatagramsAndCrc) {
    // datasheet 4.2 example layout; CRC-8 with polynomial x^8 + x^2 + x + 1, LSB first per byte
    constexpr auto w = tmc2209::write_datagram(0, tmc2209::gconf, 0x000001C0);
    static_assert(w[0] == 0x05 && w[1] == 0x00 && w[2] == 0x80 && w[6] == 0xC0);
    EXPECT_EQ(w[7], tmc2209::crc8(std::span(w).first(7)));
    constexpr auto q = tmc2209::read_request(2, tmc2209::ioin);
    static_assert(q[2] == 0x06);
    std::array<std::uint8_t, 8> reply{0x05, 0xFF, 0x06, 0x21, 0x00, 0x00, 0x40, 0};
    reply[7] = tmc2209::crc8(std::span(reply).first(7));
    EXPECT_EQ(tmc2209::parse_reply(reply, 0x06), 0x21000040u);
    EXPECT_FALSE(tmc2209::parse_reply(reply, 0x07).has_value()) << "other register";
    reply[5] ^= 1;
    EXPECT_FALSE(tmc2209::parse_reply(reply, 0x06).has_value()) << "CRC";
    // VACTUAL in microsteps of the set resolution (datasheet 14): 200 full steps/s * 16 * 2^24 / 12 MHz
    EXPECT_EQ(tmc2209::vactual_value(200, 16), 4'473u);
    EXPECT_EQ(tmc2209::vactual_value(-200, 16), 0x00FF'FFFFu - 4'473u + 1u);
    EXPECT_EQ(tmc2209::vactual_value(200, 256), 71'582u);
}

/// Single-wire line with a TMC2209 on it: every byte written comes back (echo); a read request
/// is answered from `regs`; writes land in `regs`.
struct TmcLine {
    std::deque<std::byte> rx;
    std::map<std::uint8_t, std::uint32_t> regs;
    std::function<void(std::uint8_t)> on_read;  ///< called for every read request (register)
    std::size_t write(std::span<const std::byte> d) {
        rx.insert(rx.end(), d.begin(), d.end());
        std::vector<std::uint8_t> b;
        for (auto x : d) b.push_back(std::to_integer<std::uint8_t>(x));
        if (b.size() == 8 && (b[2] & 0x80) != 0) {
            const std::uint32_t v = (std::uint32_t{b[3]} << 24) | (b[4] << 16) | (b[5] << 8) | b[6];
            if ((b[2] & 0x7F) == tmc2209::gstat) {
                regs[tmc2209::gstat] &= ~v;  // write 1 to clear
            } else {
                regs[b[2] & 0x7F] = v;
            }
        } else if (b.size() == 4) {
            if (on_read) on_read(b[2]);
            std::array<std::uint8_t, 8> r{0x05, 0xFF, b[2]};
            const std::uint32_t v = regs[b[2]];
            r[3] = static_cast<std::uint8_t>(v >> 24);
            r[4] = static_cast<std::uint8_t>(v >> 16);
            r[5] = static_cast<std::uint8_t>(v >> 8);
            r[6] = static_cast<std::uint8_t>(v);
            r[7] = tmc2209::crc8(std::span(r).first(7));
            for (auto x : r) rx.push_back(std::byte{x});
        }
        return d.size();
    }
    std::size_t read(std::span<std::byte> out) {
        std::size_t n = 0;
        while (n < out.size() && !rx.empty()) {
            out[n++] = rx.front();
            rx.pop_front();
        }
        return n;
    }
};
struct TestClock {
    static inline std::uint32_t now = 0;
    static std::uint32_t now_ms() noexcept { return now; }
    static void sleep_ms(std::uint32_t ms) noexcept { now += ms; }
};

TEST(Tmc2209, InitAndCurrentOverTheLine) {
    TmcLine line;
    line.regs[tmc2209::ioin] = 0x21000000;
    line.regs[tmc2209::chopconf] = 0x10000053;  // reset value: MRES 0 (256)
    Tmc2209<TmcLine, TestClock> driver{line, 0b10};
    ASSERT_TRUE(driver.init(Tmc2209Microsteps::M16));
    EXPECT_EQ(line.regs[tmc2209::gconf], 0x1C0u) << "pdn_disable, mstep_reg_select, multistep_filt";
    EXPECT_EQ(line.regs[tmc2209::chopconf] >> 24 & 0xF, 4u) << "MRES 16";
    EXPECT_NE(line.regs[tmc2209::chopconf] & tmc2209::chopconf_dedge, 0u) << "DEDGE: one step per edge";
    EXPECT_EQ(line.regs[tmc2209::chopconf] & 0xFFFFFF, 0x000053u) << "the chopper settings stay";
    ASSERT_TRUE(driver.set_current(4, 12, 6));
    EXPECT_EQ(line.regs[tmc2209::ihold_irun], 0x00060C04u);
}

// Homing that could not work: StallGuard4 measures in StealthChop only, but the homing switched to
// SpreadCycle and turned CoolStep on (spurious stalls, 12.3); and VACTUAL counts microsteps of the
// set resolution, not 1/256 steps, so at 16 microsteps "200 full steps/s" ran at 3200.
TEST(Tmc2209, SensorlessHomingStopsAtTheStall) {
    TmcLine line;
    line.regs[tmc2209::ioin] = 0x21000000;
    Tmc2209<TmcLine, TestClock> driver{line, 0};
    ASSERT_TRUE(driver.init(Tmc2209Microsteps::M16));
    std::uint32_t now = 0;
    ASSERT_TRUE(driver.start_homing({.speed = -200, .stall_threshold = 100}, now));
    EXPECT_EQ(line.regs[tmc2209::vactual], tmc2209::vactual_value(200, 16)) << "first away from the end stop";
    EXPECT_EQ(line.regs[tmc2209::vactual], 4'473u) << "200 full steps/s at 16 microsteps";
    EXPECT_EQ(line.regs[tmc2209::gconf] & tmc2209::gconf_en_spreadcycle, 0u) << "StallGuard4: StealthChop";
    EXPECT_EQ(line.regs[tmc2209::coolconf], 0u) << "CoolStep off while homing";
    EXPECT_EQ(line.regs[tmc2209::tcoolthrs], 450u);
    line.regs[tmc2209::sg_result] = 400;  // load low: no stall
    using R = Tmc2209<TmcLine, TestClock>::HomingResult;
    R r = R::InProgress;
    for (; now < 2000 && r == R::InProgress; now += 10) {
        r = driver.tick_homing(now);
    }
    EXPECT_EQ(r, R::InProgress);
    EXPECT_EQ(line.regs[tmc2209::vactual], tmc2209::vactual_value(-200, 16)) << "towards the end stop";
    line.regs[tmc2209::sg_result] = 200;  // = 2 x 100: a stall already (SG_RESULT <= SGTHRS*2)
    EXPECT_EQ(driver.tick_homing(now), R::Done);
    EXPECT_EQ(line.regs[tmc2209::vactual], 0u);
    EXPECT_FALSE(driver.stall_by_signal());
}

// The DIAG output stops the homing at once, without a stall in SG_RESULT; a DIAG edge before
// the stall detection (back off, dead time) is ignored; DIAG from a driver error is a failure.
TEST(Tmc2209, SensorlessHomingStopsAtTheDiagSignal) {
    TmcLine line;
    line.regs[tmc2209::ioin] = 0x21000000;
    Tmc2209<TmcLine, TestClock> driver{line, 0};
    ASSERT_TRUE(driver.init(Tmc2209Microsteps::M16));
    using R = Tmc2209<TmcLine, TestClock>::HomingResult;
    line.regs[tmc2209::sg_result] = 400;  // load low: polling sees no stall
    std::uint32_t now = 0;
    ASSERT_TRUE(driver.start_homing({.speed = -200, .stall_threshold = 100}, now));
    EXPECT_EQ(driver.tick_homing(now += 10, true), R::InProgress) << "backing off: DIAG ignored";
    R r = R::InProgress;
    for (; now < 1300 && r == R::InProgress; now += 10) {
        r = driver.tick_homing(now);
    }
    ASSERT_EQ(r, R::InProgress);
    ASSERT_EQ(line.regs[tmc2209::vactual], tmc2209::vactual_value(-200, 16)) << "towards the end stop";
    line.regs[tmc2209::sg_result] = 150;  // the load at the end stop, read with the DIAG edge
    EXPECT_EQ(driver.tick_homing(now, true), R::Done);
    EXPECT_EQ(line.regs[tmc2209::vactual], 0u);
    EXPECT_TRUE(driver.stall_by_signal());
    // SG_RESULT over the stall detection, for the log and the web page
    EXPECT_GT(driver.sg_trace().count, 1u);
    EXPECT_EQ(driver.sg_trace().min, 150u);
    EXPECT_EQ(driver.sg_trace().max, 400u);
    EXPECT_EQ(driver.sg_trace().last, 150u);
    line.regs[tmc2209::sg_result] = 400;

    // DIAG from a driver error (short to GND, coil A): not an end stop
    line.regs[tmc2209::drv_status] = 1u << 2;
    ASSERT_TRUE(driver.start_homing({.speed = -200, .stall_threshold = 100}, now));
    const std::uint32_t start = now;
    for (r = R::InProgress; now < start + 1300 && r == R::InProgress; now += 10) {
        r = driver.tick_homing(now);
    }
    ASSERT_EQ(r, R::InProgress);
    EXPECT_EQ(driver.tick_homing(now, true), R::Error);
    EXPECT_EQ(line.regs[tmc2209::vactual], 0u) << "stopped anyway";
    EXPECT_EQ(driver.diag_cause().drv_status, 1u << 2) << "the cause kept for the log";
    EXPECT_EQ(driver.diag_cause().gstat, 0u);

    // DIAG from a charge pump undervoltage (GSTAT uv_cp): not an end stop either
    line.regs[tmc2209::drv_status] = 0;
    line.regs[tmc2209::gstat] = 1u << 2;
    ASSERT_TRUE(driver.start_homing({.speed = -200, .stall_threshold = 100}, now));
    const std::uint32_t again = now;
    for (r = R::InProgress; now < again + 1300 && r == R::InProgress; now += 10) {
        r = driver.tick_homing(now);
    }
    ASSERT_EQ(r, R::InProgress);
    EXPECT_EQ(driver.tick_homing(now, true), R::Error);
}

// A stall that both see: SG_RESULT read over UART is at the threshold, and the DIAG edge comes while
// that read runs (the interrupt sets the flag after tick_homing() took it). The firmware labelled such
// a stop "UART" and warned that the DIAG wire might be missing, though DIAG had risen.
TEST(Tmc2209, DiagDuringTheUartReadCountsAsDiag) {
    TmcLine line;
    line.regs[tmc2209::ioin] = 0x21000000;
    Tmc2209<TmcLine, TestClock> driver{line, 0};
    ASSERT_TRUE(driver.init(Tmc2209Microsteps::M16));
    using R = Tmc2209<TmcLine, TestClock>::HomingResult;
    std::atomic<bool> diag{false};
    line.regs[tmc2209::sg_result] = 400;
    std::uint32_t now = 0;
    ASSERT_TRUE(driver.start_homing({.speed = -200, .stall_threshold = 100}, now));
    R r = R::InProgress;
    for (; now < 1300 && r == R::InProgress; now += 10) r = driver.tick_homing(now, diag);
    ASSERT_EQ(r, R::InProgress);
    line.regs[tmc2209::sg_result] = 150;
    bool edge = true;  // one edge, while SG_RESULT is read
    line.on_read = [&](std::uint8_t reg) {
        if (reg == tmc2209::sg_result && edge) diag = std::exchange(edge, false);
    };
    EXPECT_EQ(driver.tick_homing(now, diag), R::Done);
    EXPECT_TRUE(driver.stall_by_signal()) << "DIAG rose: a stop by DIAG";
    EXPECT_FALSE(diag.load()) << "taken";
    EXPECT_EQ(line.regs[tmc2209::vactual], 0u);
    // no DIAG at all: over UART
    line.on_read = nullptr;
    line.regs[tmc2209::sg_result] = 400;
    ASSERT_TRUE(driver.start_homing({.speed = -200, .stall_threshold = 100}, now));
    const std::uint32_t start = now;
    for (r = R::InProgress; now < start + 1300 && r == R::InProgress; now += 10) r = driver.tick_homing(now, diag);
    line.regs[tmc2209::sg_result] = 150;
    EXPECT_EQ(driver.tick_homing(now, diag), R::Done);
    EXPECT_FALSE(driver.stall_by_signal());
}

// A measurement (stop_on_stall false) runs through a stall until the timeout and reads SG_RESULT all the
// way; a driver error on DIAG still stops it.
TEST(Tmc2209, MeasurementRunsToTheTimeout) {
    TmcLine line;
    line.regs[tmc2209::ioin] = 0x21000000;
    Tmc2209<TmcLine, TestClock> driver{line, 0};
    ASSERT_TRUE(driver.init(Tmc2209Microsteps::M16));
    using R = Tmc2209<TmcLine, TestClock>::HomingResult;
    line.regs[tmc2209::sg_result] = 50;  // a stall all the time
    std::uint32_t now = 0;
    ASSERT_TRUE(driver.start_homing({.speed = -200, .stall_threshold = 100, .timeout_ms = 2000, .stop_on_stall = false}, now));
    R r = R::InProgress;
    for (; now < 10'000 && r == R::InProgress; now += 10) r = driver.tick_homing(now, now % 100 == 0);
    EXPECT_EQ(r, R::Timeout);
    EXPECT_GE(now, 1150u + 2000u) << "not before the timeout";
    EXPECT_GT(driver.sg_trace().count, 150u);
    EXPECT_EQ(driver.sg_trace().max, 50u);
    EXPECT_EQ(line.regs[tmc2209::vactual], 0u);
    line.regs[tmc2209::drv_status] = 1u << 1;  // overtemperature
    ASSERT_TRUE(driver.start_homing({.speed = -200, .stall_threshold = 100, .timeout_ms = 2000, .stop_on_stall = false}, now));
    const std::uint32_t start = now;
    for (r = R::InProgress; now < start + 1300 && r == R::InProgress; now += 10) r = driver.tick_homing(now);
    ASSERT_EQ(r, R::InProgress);
    EXPECT_EQ(driver.tick_homing(now, true), R::Error);
}

// ---- Feetech ---------------------------------------------------------------------------------

TEST(Feetech, PacketChecksumAndSignMagnitude) {
    std::array<std::uint8_t, feetech::max_packet> f{};
    // ping of servo 1 (Feetech protocol manual): FF FF 01 02 01 FB
    ASSERT_EQ(feetech::packet(f, 1, feetech::Instruction::Ping, {}), 6u);
    EXPECT_EQ((std::array<std::uint8_t, 6>{f[0], f[1], f[2], f[3], f[4], f[5]}),
              (std::array<std::uint8_t, 6>{0xFF, 0xFF, 0x01, 0x02, 0x01, 0xFB}));
    static_assert(feetech::encode(-5) == 0x8005 && feetech::decode(0x05, 0x80) == -5 && feetech::decode(0x00, 0x08) == 2048);
}

struct ServoLine {
    std::deque<std::byte> rx;
    std::vector<std::uint8_t> sent;
    std::size_t write(std::span<const std::byte> d) {
        for (auto x : d) sent.push_back(std::to_integer<std::uint8_t>(x));
        if (sent.size() >= 5 && sent[4] == 0x02) {  // read: 15 bytes of feedback, position 2048, moving
            std::array<std::uint8_t, 15> p{0x00, 0x08, 0x10, 0x80, 0, 0, 120, 31, 0, 0, 1, 0, 0, 0x05, 0x00};
            std::array<std::uint8_t, feetech::max_packet> r{};
            const std::size_t n = feetech::packet(r, sent[2], static_cast<feetech::Instruction>(0), p);
            for (std::size_t i = 0; i < n; ++i) rx.push_back(std::byte{r[i]});
        }
        return d.size();
    }
    std::size_t read(std::span<std::byte> out) {
        std::size_t n = 0;
        while (n < out.size() && !rx.empty()) {
            out[n++] = rx.front();
            rx.pop_front();
        }
        return n;
    }
};

TEST(Feetech, SyncWriteAndFeedback) {
    ServoLine line;
    FeetechBus<ServoLine, TestClock> bus{line};
    const std::array<std::uint8_t, 2> ids{11, 12};
    const std::array<std::int16_t, 2> pos{2048, -100};
    const std::array<std::uint16_t, 2> speed{500, 600};
    ASSERT_TRUE(bus.sync_write_positions(ids, pos, speed, 20));
    ASSERT_EQ(line.sent.size(), 7u + 2 * 8 + 1);
    EXPECT_EQ(line.sent[2], 0xFE);
    EXPECT_EQ(line.sent[3], (7 + 1) * 2 + 4) << "length";
    EXPECT_EQ(line.sent[5], feetech::acceleration);
    // second servo from byte 15: id, acceleration, position low, position high (sign bit)
    EXPECT_EQ(line.sent[15], 12);
    EXPECT_EQ(line.sent[17], 0x64);
    EXPECT_EQ(line.sent[18], 0x80) << "sign bit";
    line.sent.clear();
    const auto f = bus.feedback(11);
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ(f->position, 2048);
    EXPECT_EQ(f->speed, -16);
    EXPECT_EQ(f->temperature_c, 31);
    EXPECT_TRUE(f->moving);
    EXPECT_EQ(f->current, 5);
}

/// One STS servo with its memory table: ping, read, write; the EEPROM (below torque_enable) only
/// while unlocked. `answer_new_id`: the reply to an ID write comes under the new address (some
/// firmware versions) or under the old one.
struct ServoMemory {
    std::array<std::uint8_t, 71> mem{};
    bool answer_new_id = true;
    std::deque<std::byte> rx;
    std::vector<std::vector<std::uint8_t>> packets;
    ServoMemory() {
        mem[feetech::id_address] = 1;  // factory default
        mem[feetech::lock] = 1;
    }
    void answer(std::uint8_t id, std::span<const std::uint8_t> params) {
        std::array<std::uint8_t, feetech::max_packet> r{};
        const std::size_t n = feetech::packet(r, id, static_cast<feetech::Instruction>(0), params);
        for (std::size_t i = 0; i < n; ++i) rx.push_back(std::byte{r[i]});
    }
    std::size_t write(std::span<const std::byte> d) {
        std::vector<std::uint8_t> p;
        for (auto x : d) p.push_back(std::to_integer<std::uint8_t>(x));
        packets.push_back(p);
        const std::uint8_t id = p[2];
        if (id != mem[feetech::id_address]) return d.size();
        const auto ins = static_cast<feetech::Instruction>(p[4]);
        if (ins == feetech::Instruction::Ping) {
            answer(id, {});
        } else if (ins == feetech::Instruction::Read) {
            answer(id, std::span(mem).subspan(p[5], p[6]));
        } else if (ins == feetech::Instruction::Write) {
            const std::uint8_t address = p[5];
            for (std::size_t i = 6; i + 1 < p.size(); ++i) {
                const std::size_t a = address + (i - 6);
                if (a < feetech::torque_enable && mem[feetech::lock] != 0) continue;  // EEPROM locked
                mem[a] = p[i];
            }
            answer(answer_new_id ? mem[feetech::id_address] : id, {});
        }
        return d.size();
    }
    std::size_t read(std::span<std::byte> out) {
        std::size_t n = 0;
        while (n < out.size() && !rx.empty()) {
            out[n++] = rx.front();
            rx.pop_front();
        }
        return n;
    }
};

TEST(Feetech, WriteAndStoreUnlockTheEeprom) {
    ServoMemory servo;
    FeetechBus<ServoMemory, TestClock> bus{servo};
    ASSERT_TRUE(bus.ping(1));
    EXPECT_FALSE(bus.ping(2));
    const std::array<std::uint8_t, 2> goal{0x00, 0x08};
    ASSERT_TRUE(bus.write(1, feetech::goal_position, goal));
    EXPECT_EQ(servo.mem[42], 0x00);
    EXPECT_EQ(servo.mem[43], 0x08);
    // FF FF 01 05 03 2A 00 08 <checksum>
    EXPECT_EQ(servo.packets.back(), (std::vector<std::uint8_t>{0xFF, 0xFF, 1, 5, 3, 42, 0x00, 0x08, 0xC4}));
    const std::array<std::uint8_t, 1> max_temp{80};
    ASSERT_TRUE(bus.write(1, 13, max_temp)) << "the servo answers even though the EEPROM is locked";
    EXPECT_EQ(servo.mem[13], 0);
    ASSERT_TRUE(bus.store(1, 13, max_temp));
    EXPECT_EQ(servo.mem[13], 80);
    EXPECT_EQ(servo.mem[feetech::lock], 1) << "locked again";
    std::array<std::uint8_t, 2> back{};
    ASSERT_TRUE(bus.read(1, 42, back));
    EXPECT_EQ(back[1], 0x08);
}

TEST(Feetech, SetIdWhicheverAddressAnswers) {
    for (const bool answer_new_id : {true, false}) {
        ServoMemory servo;
        servo.answer_new_id = answer_new_id;
        FeetechBus<ServoMemory, TestClock> bus{servo};
        ASSERT_TRUE(bus.set_id(1, 14)) << answer_new_id;
        EXPECT_EQ(servo.mem[feetech::id_address], 14);
        EXPECT_EQ(servo.mem[feetech::lock], 1) << "locked under the new address";
        EXPECT_FALSE(bus.ping(1));
        EXPECT_TRUE(bus.ping(14));
    }
    ServoMemory servo;
    FeetechBus<ServoMemory, TestClock> bus{servo};
    EXPECT_FALSE(bus.set_id(2, 14)) << "no servo 2";
    EXPECT_FALSE(bus.set_id(1, feetech::broadcast));
    EXPECT_EQ(servo.mem[feetech::id_address], 1);
}

// ---- WS2812 ----------------------------------------------------------------------------------

TEST(Ws2812, GrbBitsMsbFirstAndResetSlot) {
    constexpr auto t = ws2812_timing(250'000'000);  // FCU TIM15: 312 ticks per bit
    static_assert(t.period_ticks == 312 && t.zero == 109 && t.one == 218);
    const std::array<std::uint32_t, 1> red{0xFF0000};
    std::array<std::uint16_t, ws2812_slots(1)> slots{};
    ws2812_encode(red, slots, t);
    for (int i = 0; i < 8; ++i) EXPECT_EQ(slots[i], t.zero) << "green first";
    for (int i = 8; i < 16; ++i) EXPECT_EQ(slots[i], t.one) << "then red";
    EXPECT_EQ(slots[24], 0) << "reset slot";
}

// ---- BME280: Bosch's integer compensation against the floating-point formulas of the same API
// (bme280.c, BME280_DOUBLE_ENABLE), with the example calibration of Bosch's BMP280 datasheet --------------------

constexpr std::array<std::uint8_t, 26> bme_tp{0x70, 0x6B, 0x43, 0x67, 0x18, 0xFC, 0x7D, 0x8E, 0x43, 0xD6, 0xD0, 0x0B, 0x27,
                                              0x0B, 0x8C, 0x00, 0xF9, 0xFF, 0x8C, 0x3C, 0xF8, 0xC6, 0x70, 0x17, 0x00, 0x4B};
constexpr std::array<std::uint8_t, 7> bme_h{0x6A, 0x01, 0x00, 0x13, 0x2C, 0x03, 0x1E};

struct BmeDouble {
    double t, p, h;
};
BmeDouble bme_double(const bme280::Raw& r, const bme280::Calibration& c) {
    double v1 = (r.temperature / 16384.0 - c.t1 / 1024.0) * c.t2;
    double v2 = r.temperature / 131072.0 - c.t1 / 8192.0;
    v2 = v2 * v2 * c.t3;
    const auto t_fine = static_cast<std::int32_t>(v1 + v2);
    const double t = (v1 + v2) / 5120.0;
    v1 = t_fine / 2.0 - 64000.0;
    v2 = v1 * v1 * c.p6 / 32768.0;
    v2 = v2 + v1 * c.p5 * 2.0;
    v2 = v2 / 4.0 + c.p4 * 65536.0;
    const double v3 = c.p3 * v1 * v1 / 524288.0;
    v1 = (v3 + c.p2 * v1) / 524288.0;
    v1 = (1.0 + v1 / 32768.0) * c.p1;
    double p = 1048576.0 - r.pressure;
    p = (p - v2 / 4096.0) * 6250.0 / v1;
    p = p + (c.p9 * p * p / 2147483648.0 + p * c.p8 / 32768.0 + c.p7) / 16.0;
    const double h1 = t_fine - 76800.0;
    const double h2 = c.h4 * 64.0 + c.h5 / 16384.0 * h1;
    const double h5 = 1.0 + c.h3 / 67108864.0 * h1;
    const double h6 = (r.humidity - h2) * (c.h2 / 65536.0) * (h5 * (1.0 + c.h6 / 67108864.0 * h1 * h5));
    return {t, p, h6 * (1.0 - c.h1 * h6 / 524288.0)};
}

TEST(Bme280, CalibrationParsing) {
    constexpr bme280::Calibration c = bme280::parse_calibration(bme_tp, bme_h);
    static_assert(c.t1 == 0x6B70 && c.t2 == 0x6743 && c.t3 == -1000);
    static_assert(c.p1 == 0x8E7D && c.p2 == -10685 && c.p3 == 3024 && c.p4 == 2855 && c.p5 == 140 && c.p6 == -7);
    static_assert(c.p7 == 15500 && c.p8 == -14600 && c.p9 == 6000 && c.h1 == 0x4B);
    // H4 = E4[7:0] << 4 | E5[3:0], H5 = E6 << 4 | E5[7:4] (signed 12 bit), H6 signed
    static_assert(c.h2 == 362 && c.h3 == 0 && c.h4 == (0x13 << 4 | 0xC) && c.h5 == (0x03 << 4 | 0x2) && c.h6 == 30);
    constexpr std::array<std::uint8_t, 7> neg{0x6A, 0x01, 0x00, 0xF3, 0x2C, 0xFE, 0xE2};
    constexpr bme280::Calibration n = bme280::parse_calibration(bme_tp, neg);
    static_assert(n.h4 == -(0x0D << 4) + 0xC && n.h5 == -(0x02 << 4) + 0x2 && n.h6 == -30);
}

TEST(Bme280, IntegerCompensationMatchesTheFloatingPointFormulas) {
    const bme280::Calibration c = bme280::parse_calibration(bme_tp, bme_h);
    int checked = 0;
    for (std::uint32_t t = 0x60000; t <= 0x90000; t += 0x2000) {
        for (std::uint32_t p = 0x40000; p <= 0x60000; p += 0x4000) {
            for (std::uint32_t h = 0x5000; h <= 0x9000; h += 0x1000) {
                const bme280::Raw raw{p, t, h};
                const bme280::Reading r = bme280::compensate(raw, c);
                const BmeDouble d = bme_double(raw, c);
                if (d.t < -40 || d.t > 85 || d.p < 30000 || d.p > 110000 || d.h < 1 || d.h > 99) {
                    continue;  // clamped: checked below
                }
                EXPECT_NEAR(r.temperature_centi_c / 100.0, d.t, 0.02) << t;
                EXPECT_NEAR(r.pressure_centi_pa / 100.0, d.p, 1.0) << t << " " << p;
                EXPECT_NEAR(r.humidity_q10 / 1024.0, d.h, 0.05) << t << " " << h;
                ++checked;
            }
        }
    }
    EXPECT_GT(checked, 200);
}

TEST(Bme280, CompensationClampsToTheSensorRange) {
    const bme280::Calibration c = bme280::parse_calibration(bme_tp, bme_h);
    const bme280::Reading cold = bme280::compensate({0x50000, 0x10000, 0x0000}, c);
    EXPECT_EQ(cold.temperature_centi_c, -4000);
    EXPECT_EQ(cold.humidity_q10, 0u);
    const bme280::Reading hot = bme280::compensate({0x00000, 0xF0000, 0xFFFF}, c);
    EXPECT_EQ(hot.temperature_centi_c, 8500);
    EXPECT_EQ(hot.pressure_centi_pa, 11'000'000u);
    EXPECT_EQ(hot.humidity_q10, 102'400u);
    EXPECT_EQ(bme280::compensate({0x50000, 0x80000, 0x6000}, bme280::Calibration{}).pressure_centi_pa, 3'000'000u)
        << "no calibration: no division by zero";
}

TEST(Bme280, FindsTheSensorConfiguresAndMeasuresInForcedMode) {
    FakeI2c::reset();
    Bme280<FakeI2c> sensor;
    EXPECT_FALSE(sensor.init()) << "no sensor";
    FakeI2c::set(0x77, bme280::reg_chip_id, {0x58});  // a BMP280 on the second address: not ours
    EXPECT_FALSE(sensor.init());
    FakeI2c::set(0x77, bme280::reg_chip_id, {0x60});
    FakeI2c::set(0x77, bme280::reg_calib_tp, {bme_tp.begin(), bme_tp.end()});
    FakeI2c::set(0x77, bme280::reg_calib_h, {bme_h.begin(), bme_h.end()});
    FakeI2c::set(0x77, bme280::reg_status, {0x00});
    ASSERT_TRUE(sensor.init());
    EXPECT_EQ(sensor.address(), 0x77);
    EXPECT_EQ(FakeI2c::get(0x77, bme280::reg_reset), (std::vector<std::uint8_t>{0xB6}));
    EXPECT_EQ(FakeI2c::get(0x77, bme280::reg_ctrl_hum), (std::vector<std::uint8_t>{0x01}));
    EXPECT_EQ(FakeI2c::get(0x77, bme280::reg_config), (std::vector<std::uint8_t>{0x00}));
    EXPECT_EQ(FakeI2c::get(0x77, bme280::reg_ctrl_meas), (std::vector<std::uint8_t>{0x24})) << "x1/x1, sleep";
    ASSERT_TRUE(sensor.start());
    EXPECT_EQ(FakeI2c::get(0x77, bme280::reg_ctrl_meas), (std::vector<std::uint8_t>{0x25})) << "x1/x1, forced";
    FakeI2c::set(0x77, bme280::reg_status, {0x08});
    EXPECT_EQ(sensor.busy(), std::optional<bool>{true});
    FakeI2c::set(0x77, bme280::reg_status, {0x00});
    EXPECT_EQ(sensor.busy(), std::optional<bool>{false});
    // the calibration above is the example of Bosch's BMP280 datasheet (section 3.12), these are its
    // raw values: press 415148 = 0x655AC, temp 519888 = 0x7EED0 (25.08 degC, 1006.53 hPa); hum 0x6B60
    FakeI2c::set(0x77, bme280::reg_data, {0x65, 0x5A, 0xC0, 0x7E, 0xED, 0x00, 0x6B, 0x60});
    const auto r = sensor.read();
    ASSERT_TRUE(r.has_value());
    const BmeDouble d = bme_double({0x655AC, 0x7EED0, 0x6B60}, sensor.calibration());
    EXPECT_EQ(r->temperature_centi_c, 2508);
    EXPECT_NEAR(r->pressure_centi_pa / 100.0, 100653.27, 1.0);
    EXPECT_NEAR(r->temperature_centi_c / 100.0, d.t, 0.02);
    EXPECT_NEAR(r->pressure_centi_pa / 100.0, d.p, 1.0);
    EXPECT_NEAR(r->humidity_q10 / 1024.0, d.h, 0.05);
    FakeI2c::devices.erase(0x77);
    EXPECT_FALSE(sensor.read().has_value()) << "sensor gone: nullopt";
}

}  // namespace
