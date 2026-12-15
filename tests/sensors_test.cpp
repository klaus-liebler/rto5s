// SPDX-License-Identifier: MIT
//
// The I2C sensor drivers (rtos/devices/: the PolledSensor steps and SensorRunner of i2c_sensor.hpp,
// AHT2x, BH1750, HDC1080, CCS811, ADS1115, MS4525DO, MPU-6050, LSM6DS3, PCA9555, PCA9685, TAS5805M,
// NAU88C22)
// against simulated chips on a simulated bus. Each model answers the way its datasheet says: a
// register pointer written first, data read from it on (auto increment), plain reads where the
// chip has no pointer.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>

#include "rtos/devices/ads1115.hpp"
#include "rtos/devices/aht2x.hpp"
#include "rtos/devices/bh1750.hpp"
#include "rtos/devices/ccs811.hpp"
#include "rtos/devices/hdc1080.hpp"
#include "rtos/devices/i2c_sensor.hpp"
#include "rtos/devices/lsm6ds3.hpp"
#include "rtos/devices/mpu6050.hpp"
#include "rtos/devices/ms4525do.hpp"
#include "rtos/devices/nau88c22.hpp"
#include "rtos/devices/pca9555.hpp"
#include "rtos/devices/pca9685.hpp"
#include "rtos/devices/tas5805m.hpp"
#include "sim_i2c.hpp"

namespace {

using namespace rtos::devices;

using namespace sim;

/// Runs the runner until it delivers a reading or `limit_ms` passes; returns the time used.
template <class Runner>
std::uint32_t run_until_reading(Runner& runner, std::uint32_t& now, std::uint32_t limit_ms = 10'000) {
    const std::uint32_t start = now;
    runner.poll(now);
    while (now - start < limit_ms) {
        now = runner.next_ms();
        if (runner.poll(now)) return now - start;
    }
    return limit_ms;
}

// ---- the runner ---------------------------------------------------------------------------------

struct FakeSensor {
    struct Reading {
        int value = 0;
    };
    static inline bool present = true, fail_init = false, fail_readout = false;
    static inline int init_phases = 0, inits = 0, triggers = 0, value = 0;
    static bool probe() noexcept { return present; }
    static SensorStep init() noexcept {
        ++inits;
        if (fail_init) return SensorStep::failed();
        return ++init_phases < 2 ? SensorStep::again(7) : SensorStep::done(3);
    }
    static SensorStep trigger() noexcept {
        ++triggers;
        return SensorStep::done(50);
    }
    static SensorStep readout(Reading& r) noexcept {
        if (fail_readout) return SensorStep::failed();
        r.value = ++value;
        return SensorStep::done(100);
    }
    static void reset() {
        present = true;
        fail_init = fail_readout = false;
        init_phases = inits = triggers = value = 0;
    }
};
static_assert(PolledSensor<FakeSensor>);

TEST(SensorRunner, CycleProbeInitTriggerReadout) {
    FakeSensor::reset();
    SensorRunner<FakeSensor, 1'000> runner;
    EXPECT_FALSE(runner.poll(0));  // probe + init phase 1 (again 7 ms)
    EXPECT_EQ(runner.state(), SensorState::initializing);
    EXPECT_FALSE(runner.poll(6));  // not due yet: nothing happens
    EXPECT_EQ(FakeSensor::inits, 1);
    EXPECT_FALSE(runner.poll(7));  // init done, trigger 3 ms later
    EXPECT_EQ(runner.state(), SensorState::ready);
    EXPECT_EQ(runner.next_ms(), 10u);
    EXPECT_FALSE(runner.poll(10));  // trigger, readout 50 ms later
    EXPECT_EQ(runner.state(), SensorState::measuring);
    EXPECT_FALSE(runner.reading().has_value());
    EXPECT_TRUE(runner.poll(60));
    ASSERT_TRUE(runner.reading().has_value());
    EXPECT_EQ(runner.reading()->value, 1);
    EXPECT_EQ(runner.next_ms(), 160u);
    EXPECT_FALSE(runner.poll(160));  // trigger again
    EXPECT_TRUE(runner.poll(210));
    EXPECT_EQ(runner.reading()->value, 2);
    EXPECT_EQ(runner.readings(), 2u);
}

TEST(SensorRunner, MissingChipIsProbedAgainAfterRetry) {
    FakeSensor::reset();
    FakeSensor::present = false;
    SensorRunner<FakeSensor, 1'000> runner;
    runner.poll(0);
    EXPECT_EQ(runner.state(), SensorState::not_found);
    EXPECT_EQ(runner.next_ms(), 1'000u);
    runner.poll(1'000);
    EXPECT_EQ(runner.errors(), 1u);  // a chip that stays missing counts once
    FakeSensor::present = true;      // plugged in
    std::uint32_t now = 2'000;
    run_until_reading(runner, now);
    EXPECT_TRUE(runner.reading().has_value());
}

TEST(SensorRunner, FailedReadoutDropsReadingAndRestartsWithProbe) {
    FakeSensor::reset();
    SensorRunner<FakeSensor, 500> runner;
    std::uint32_t now = 0;
    run_until_reading(runner, now);
    ASSERT_TRUE(runner.reading().has_value());
    FakeSensor::fail_readout = true;
    runner.poll(now = runner.next_ms());  // trigger
    runner.poll(now = runner.next_ms());  // readout fails
    EXPECT_EQ(runner.state(), SensorState::failed);
    EXPECT_FALSE(runner.reading().has_value());
    EXPECT_EQ(runner.next_ms(), now + 500);
    FakeSensor::fail_readout = false;
    const int inits = FakeSensor::inits;
    run_until_reading(runner, now);
    EXPECT_GT(FakeSensor::inits, inits);  // initialized again
    EXPECT_TRUE(runner.reading().has_value());
}

TEST(SensorRunner, TimeWrapsAround) {
    FakeSensor::reset();
    SensorRunner<FakeSensor, 1'000> runner;
    std::uint32_t now = 0xFFFF'FFF0u;
    const auto used = run_until_reading(runner, now);
    EXPECT_EQ(used, 60u);  // 7 + 3 + 50 ms across the wrap
    EXPECT_TRUE(runner.reading().has_value());
}

// ---- AHT2x ----------------------------------------------------------------------------------------

struct AhtModel {
    std::uint8_t status = 0x18;  // calibrated
    bool busy_once = false;
    std::vector<Bytes> commands;
    Bytes reply{0x18};
    Model model() {
        return {[this](const Bytes& t) {
                    commands.push_back(t);
                    if (t[0] == 0xAC) {
                        // 50.00 %RH (h = 2^19), 25.00 °C (t = 0.375 * 2^20)
                        const std::uint32_t h = 1u << 19, tt = 3u << 17;
                        reply = {static_cast<std::uint8_t>(busy_once ? 0x98 : 0x18), static_cast<std::uint8_t>(h >> 12),
                                 static_cast<std::uint8_t>(h >> 4), static_cast<std::uint8_t>((h & 0xF) << 4 | tt >> 16),
                                 static_cast<std::uint8_t>(tt >> 8), static_cast<std::uint8_t>(tt), 0};
                        reply[6] = crc8_31(reply.data(), 6);
                    } else if (t[0] == 0xBA) {
                        reply = {status};
                    } else if ((t[0] & 0xF0) == 0x10) {
                        reply = {0x00, 0x12, 0x34};
                    }
                    return true;
                },
                [this](Bytes& rx) {
                    for (std::size_t i = 0; i < rx.size(); ++i) rx[i] = i < reply.size() ? reply[i] : 0;
                    if (busy_once && rx.size() == 7) {
                        busy_once = false;
                        reply[0] = 0x18;
                        reply[6] = crc8_31(reply.data(), 6);
                    }
                    return true;
                }};
    }
};

TEST(Aht2x, MeasuresHumidityAndTemperature) {
    SimI2c::reset();
    AhtModel aht;
    aht.busy_once = true;  // the first readout finds it still busy: again 10 ms
    SimI2c::models[0x38] = aht.model();
    SensorRunner<Aht2x<SimI2c>> runner;
    std::uint32_t now = 0;
    const auto used = run_until_reading(runner, now);
    ASSERT_TRUE(runner.reading().has_value());
    EXPECT_EQ(runner.reading()->humidity_centi_pct, 5'000u);
    EXPECT_EQ(runner.reading()->temperature_centi_c, 2'500);
    EXPECT_EQ(used, 20u + 80u + 10u);  // reset, measurement, busy once
    EXPECT_EQ(aht.commands.front(), (Bytes{0xBA}));
    EXPECT_EQ(aht.commands.back(), (Bytes{0xAC, 0x33, 0x00}));
}

TEST(Aht2x, UncalibratedChipGetsItsRegistersInitialized) {
    SimI2c::reset();
    AhtModel aht;
    aht.status = 0x08;  // bit 4 missing
    SimI2c::models[0x38] = aht.model();
    SensorRunner<Aht2x<SimI2c>> runner;
    std::uint32_t now = 0;
    run_until_reading(runner, now);
    ASSERT_TRUE(runner.reading().has_value());
    // Aosong's sequence for 0x1B, 0x1C, 0x1E: {reg, 0, 0}, read 3, {0xB0 | reg, byte 1, byte 2}
    const std::vector<Bytes> expected{{0xBA},       {0x1B, 0, 0}, {0xBB, 0x12, 0x34}, {0x1C, 0, 0},
                                      {0xBC, 0x12, 0x34}, {0x1E, 0, 0}, {0xBE, 0x12, 0x34}, {0xAC, 0x33, 0x00}};
    EXPECT_EQ(aht.commands, expected);
}

TEST(Aht2x, CrcErrorFails) {
    std::array<std::uint8_t, 7> b{0x18, 0x80, 0x00, 0x06, 0x00, 0x00, 0x00};
    aht2x::Reading r;
    b[6] = static_cast<std::uint8_t>(crc8_31(b.data(), 6) ^ 1);
    EXPECT_FALSE(aht2x::decode(b, r));
    b[6] = crc8_31(b.data(), 6);
    EXPECT_TRUE(aht2x::decode(b, r));
}

// ---- BH1750 ---------------------------------------------------------------------------------------

TEST(Bh1750, ContinuousAndOneTimeModes) {
    SimI2c::reset();
    std::vector<Bytes> commands;
    SimI2c::models[0x23] = {[&](const Bytes& t) { commands.push_back(t); return true; },
                            [](Bytes& rx) { rx = {0x01, 0x2C}; return true; }};  // 300 counts = 250 lx
    SensorRunner<Bh1750<SimI2c>> continuous;
    std::uint32_t now = 0;
    EXPECT_EQ(run_until_reading(continuous, now), 180u);
    EXPECT_EQ(continuous.reading()->millilux, 250'000u);
    EXPECT_EQ(commands, (std::vector<Bytes>{{0x10}}));  // the mode once

    commands.clear();
    SensorRunner<Bh1750<SimI2c, bh1750::address_low, bh1750::Mode::once_high2>> once;
    run_until_reading(once, now);
    EXPECT_EQ(once.reading()->millilux, 125'000u);  // mode 2: half a lux per count
    run_until_reading(once, now);
    EXPECT_EQ(commands, (std::vector<Bytes>{{0x21}, {0x21}}));  // a command per measurement
}

// ---- HDC1080 --------------------------------------------------------------------------------------

TEST(Hdc1080, ConfiguresBothAcquisitionAndReadsBigEndian) {
    SimI2c::reset();
    std::vector<Bytes> writes;
    SimI2c::models[0x40] = {[&](const Bytes& t) { writes.push_back(t); return true; },
                            // T raw 0x6666 (0.4 * 165 - 40 = 26.00 °C), RH raw 0x8000 (50 %)
                            [](Bytes& rx) { rx = {0x66, 0x66, 0x80, 0x00}; return true; }};
    SensorRunner<Hdc1080<SimI2c, {.heater = true}>> runner;
    std::uint32_t now = 0;
    run_until_reading(runner, now);
    ASSERT_TRUE(runner.reading().has_value());
    EXPECT_EQ(runner.reading()->temperature_centi_c, 2'599);
    EXPECT_EQ(runner.reading()->humidity_centi_pct, 5'000u);
    ASSERT_EQ(writes.size(), 2u);
    EXPECT_EQ(writes[0], (Bytes{0x02, 0x30, 0x00}));  // MODE + HEAT in the high byte, 14 bit each
    EXPECT_EQ(writes[1], (Bytes{0x00}));              // trigger: the pointer alone
    EXPECT_EQ(SimI2c::log.back().tx.size(), 0u);      // the result read without a pointer write
}

// ---- CCS811 ---------------------------------------------------------------------------------------

TEST(Ccs811, StartsTheApplicationAndReadsResults) {
    SimI2c::reset();
    RegisterFile f;
    f.r[0x20] = 0x81;
    f.r[0x21] = 0x12;
    f.r[0x24] = 0x20;  // application 2.0.0
    f.r[0x00] = 0x10;  // boot mode, application valid
    Model m = f.model();
    auto write = m.write;
    m.write = [&, write](const Bytes& t) {
        if (t[0] == 0xF4) f.r[0x00] = 0x90;  // APP_START
        if (t[0] == 0xFF) {                  // SW_RESET: a mailbox, not a register
            f.writes.push_back(t);
            return true;
        }
        return write(t);
    };
    SimI2c::models[0x5A] = m;
    // eCO2 450, TVOC 12, STATUS data ready, raw 0x1234
    const Bytes result{0x01, 0xC2, 0x00, 0x0C, 0x98, 0x00, 0x12, 0x34};
    std::copy(result.begin(), result.end(), f.r.begin() + 0x02);
    SensorRunner<Ccs811<SimI2c>> runner;
    std::uint32_t now = 0;
    run_until_reading(runner, now);
    ASSERT_TRUE(runner.reading().has_value());
    EXPECT_EQ(runner.reading()->eco2_ppm, 450);
    EXPECT_EQ(runner.reading()->tvoc_ppb, 12);
    EXPECT_EQ(runner.reading()->raw, 0x1234);
    EXPECT_EQ(f.r[0x01], 0x10);  // MEAS_MODE: 1 s
    EXPECT_EQ(f.writes.front(), (Bytes{0xFF, 0x11, 0xE5, 0x72, 0x8A}));
    EXPECT_TRUE(Ccs811<SimI2c>::set_environment(2'500, 5'000));
    EXPECT_EQ(f.writes.back(), (Bytes{0x05, 0x64, 0x00, 0x64, 0x00}));  // 50 %, 25 °C + 25 = 50 * 512
}

TEST(Ccs811, WrongHardwareIdFails) {
    SimI2c::reset();
    RegisterFile f;
    f.r[0x20] = 0x55;
    SimI2c::models[0x5A] = f.model();
    SensorRunner<Ccs811<SimI2c>> runner;
    runner.poll(0);    // probe, software reset
    runner.poll(100);  // the identity check
    EXPECT_EQ(runner.state(), SensorState::failed);
    EXPECT_EQ(runner.errors(), 1u);
}

// ---- ADS1115 --------------------------------------------------------------------------------------

TEST(Ads1115, ConfigWordAndScaling) {
    using C = ads1115::Config;
    EXPECT_EQ(ads1115::config_word(C{}, ads1115::Mux::ain0_gnd), 0xC383);  // OS, AIN0-GND, ±4.096 V, single, 128 SPS, comparator off
    EXPECT_EQ(ads1115::microvolts(16'384, ads1115::Fsr::v4_096), 2'048'000);
    EXPECT_EQ(ads1115::microvolts(-32'768, ads1115::Fsr::v0_256), -256'000);
}

TEST(Ads1115, PolledSensorConvertsTheConfiguredChannels) {
    SimI2c::reset();
    // pointer register; CONVERSION (0x00) and CONFIG (0x01) are 16-bit registers
    std::uint8_t pointer = 0;
    std::uint16_t conversion = 0, config = 0x8583;
    std::vector<std::uint16_t> configs;
    SimI2c::models[0x48] = {[&](const Bytes& t) {
                                pointer = t[0];
                                if (t.size() == 3 && pointer == 0x01) {
                                    config = static_cast<std::uint16_t>(t[1] << 8 | t[2]);
                                    configs.push_back(config);
                                    const unsigned mux = config >> 12 & 0x7;  // 4..7: AIN0..3 against GND
                                    conversion = static_cast<std::uint16_t>(1'000 * (mux - 3));
                                }
                                return true;
                            },
                            [&](Bytes& rx) {
                                const std::uint16_t v = pointer == 0x00 ? conversion : config;
                                rx[0] = static_cast<std::uint8_t>(v >> 8);
                                rx[1] = static_cast<std::uint8_t>(v);
                                return true;
                            }};
    SensorRunner<Ads1115<SimI2c, {.channels = 0b0101}>> runner;
    std::uint32_t now = 0;
    run_until_reading(runner, now);
    ASSERT_TRUE(runner.reading().has_value());
    EXPECT_EQ(runner.reading()->microvolts[0], ads1115::microvolts(1'000, ads1115::Fsr::v4_096));
    EXPECT_EQ(runner.reading()->microvolts[2], ads1115::microvolts(3'000, ads1115::Fsr::v4_096));
    EXPECT_EQ(runner.reading()->microvolts[1], 0);
    EXPECT_EQ(configs, (std::vector<std::uint16_t>{0xC383, 0xE383}));  // AIN0, then AIN2
}

// ---- MS4525DO -------------------------------------------------------------------------------------

TEST(Ms4525do, PressureAndTemperature) {
    // type A, ±1 psi: the middle count (8192) is 0 Pa, 14746 is +p_max
    EXPECT_EQ(ms4525do::convert(8'192, 1'023, {}).pressure_mpa, 0);
    EXPECT_EQ(ms4525do::convert(14'746, 0, {}).pressure_mpa, 6'895'000);
    EXPECT_EQ(ms4525do::convert(1'638, 0, {}).pressure_mpa, -6'895'000);
    EXPECT_EQ(ms4525do::convert(0, 2'047, {}).temperature_centi_c, 15'000);
    EXPECT_EQ(ms4525do::convert(0, 0, {}).temperature_centi_c, -5'000);

    SimI2c::reset();
    int reads = 0;
    SimI2c::models[0x28] = {nullptr, [&](Bytes& rx) {
                                // stale once, then normal: P 8192, T 1023
                                rx = {static_cast<std::uint8_t>((reads++ == 0 ? 0x80 : 0x00) | 0x20), 0x00, 0x7F, 0xE0};
                                return true;
                            }};
    SensorRunner<Ms4525do<SimI2c>> runner;
    std::uint32_t now = 0;
    EXPECT_EQ(run_until_reading(runner, now), 1u);  // stale: again 1 ms
    EXPECT_EQ(runner.reading()->pressure_mpa, 0);
}

// ---- MPU-6050, LSM6DS3 ----------------------------------------------------------------------------

TEST(Mpu6050, ConfiguresAndScalesTheBurst) {
    SimI2c::reset();
    RegisterFile f;
    f.r[0x75] = 0x68;
    const Bytes burst{0x20, 0x00, 0xE0, 0x00, 0x00, 0x00,  // accel 8192, -8192, 0
                      0x00, 0x00,                          // temperature raw 0: 36.53 °C
                      0x00, 0x83, 0xFF, 0x7D, 0x00, 0x00}; // gyro 131, -131, 0
    std::copy(burst.begin(), burst.end(), f.r.begin() + 0x3B);
    SimI2c::models[0x68] = f.model();
    SensorRunner<Mpu6050<SimI2c, {.accel = mpu6050::AccelRange::g4, .gyro = mpu6050::GyroRange::dps500}>> runner;
    std::uint32_t now = 0;
    run_until_reading(runner, now);
    ASSERT_TRUE(runner.reading().has_value());
    const auto& r = *runner.reading();
    EXPECT_EQ(r.accel_mg[0], 1'000);   // ±4 g: 8192 LSB/g
    EXPECT_EQ(r.accel_mg[1], -1'000);
    EXPECT_EQ(r.gyro_mdps[0], 2'000);  // ±500 °/s: 65.5 LSB/(°/s)
    EXPECT_EQ(r.gyro_mdps[1], -2'000);
    EXPECT_EQ(r.temperature_centi_c, 3'653);
    EXPECT_EQ(f.r[0x6B], 0x01);
    EXPECT_EQ(f.r[0x1B], 0x08);
    EXPECT_EQ(f.r[0x1C], 0x08);
}

TEST(Lsm6ds3, WrongIdIsNotFound) {
    SimI2c::reset();
    RegisterFile f;
    f.r[0x0F] = 0x69;  // an LSM6DS3 without TR-C
    SimI2c::models[0x6A] = f.model();
    SensorRunner<Lsm6ds3<SimI2c>> runner;
    runner.poll(0);
    EXPECT_EQ(runner.state(), SensorState::not_found);
    f.r[0x0F] = 0x6A;
    f.r[0x22] = 0x83;  // gyro x = 131 (little-endian)
    f.r[0x28] = 0x00;
    f.r[0x29] = 0x20;  // accel x = 8192
    std::uint32_t now = 10'000;
    run_until_reading(runner, now);
    ASSERT_TRUE(runner.reading().has_value());
    EXPECT_EQ(runner.reading()->gyro_mdps[0], 1'000);
    EXPECT_EQ(runner.reading()->accel_mg[0], 1'000);
    EXPECT_EQ(f.r[0x10], 0x4A);
}

// ---- PCA9555 --------------------------------------------------------------------------------------

TEST(Pca9555, OutputsBeforeDirectionAndLittleEndianPairs) {
    SimI2c::reset();
    RegisterFile f;
    f.r[0x00] = 0xA5;
    f.r[0x01] = 0x0F;
    SimI2c::models[0x21] = f.model();
    using Io = Pca9555<SimI2c, {.address = 0x21, .inputs = 0x00FF, .outputs = 0x8000}>;
    ASSERT_TRUE(Io::init());
    ASSERT_EQ(f.writes.size(), 3u);
    EXPECT_EQ(f.writes[0], (Bytes{0x02, 0x00, 0x80}));  // outputs first
    EXPECT_EQ(f.writes[2], (Bytes{0x06, 0xFF, 0x00}));  // then the direction
    EXPECT_EQ(Io::read_inputs(), 0x0FA5);
    EXPECT_TRUE(Io::modify_outputs(0x0001, 0x8000));
    EXPECT_EQ(f.writes.back(), (Bytes{0x02, 0x01, 0x00}));
}

// ---- PCA9685 --------------------------------------------------------------------------------------

TEST(Pca9685, PrescaleAtCompileTime) {
    static_assert(Pca9685<SimI2c, {.frequency_hz = 200}>::prescale == 30);  // 25 MHz / (4096 * 200) = 30.5 -> 31 - 1
    static_assert(Pca9685<SimI2c, {.frequency_hz = 50}>::prescale == 121);
    static_assert(pca9685::prescale(1'526) == 3 && pca9685::prescale(24) == 253);
}

TEST(Pca9685, FlushWritesOnlyTheChangedRangeWithStaggeredOnTimes) {
    SimI2c::reset();
    RegisterFile f;
    SimI2c::models[0x40] = f.model();
    using Pwm = Pca9685<SimI2c, {.frequency_hz = 200}>;
    ASSERT_TRUE(Pwm::init());
    EXPECT_EQ(f.r[0xFE], 30);
    EXPECT_EQ(f.r[0x00], 0x20);  // auto increment, awake
    EXPECT_EQ(f.r[0x01], 0x04);  // totem pole
    EXPECT_EQ(f.writes.back(), (Bytes{0xFA, 0, 0, 0, 0x10}));  // all full off
    const auto before = f.writes.size();
    EXPECT_TRUE(Pwm::flush());
    EXPECT_EQ(f.writes.size(), before);  // nothing changed: no transfer
    Pwm::set(1, 0x8000);  // 2048 counts
    Pwm::set(2, 0xFFFF);  // full on
    Pwm::set(3, 0x4000);  // 1024 counts, starting where channel 1 ends
    EXPECT_TRUE(Pwm::flush());
    const Bytes expected{0x0A,                    // LED1_ON_L
                         0x00, 0x00, 0x00, 0x08,  // ch1: on 0, off 2048
                         0x00, 0x10, 0x00, 0x00,  // ch2: full on
                         0x00, 0x08, 0x00, 0x0C}; // ch3: on 2048, off 3072
    EXPECT_EQ(f.writes.back(), expected);
}

// ---- TAS5805M -------------------------------------------------------------------------------------

TEST(Tas5805m, StartSequenceAndVolume) {
    SimI2c::reset();
    std::vector<Bytes> writes;
    std::uint8_t ctrl2 = 0x10;
    SimI2c::models[0x2D] = {[&](const Bytes& t) {
                                if (t.size() > 1) writes.push_back(t);
                                if (t.size() == 2 && t[0] == 0x03) ctrl2 = t[1];
                                return true;
                            },
                            [&](Bytes& rx) { rx[0] = ctrl2; return true; }};
    using Amp = Tas5805m<SimI2c, {.analog_gain = 16, .mono_mix = true}>;
    ASSERT_TRUE(Amp::enter_hiz());
    EXPECT_EQ(writes.back(), (Bytes{0x03, 0x02}));  // HiZ, DIS_DSP 0
    writes.clear();
    ASSERT_TRUE(Amp::play());
    // the mixer: book 0x8C page 0x29, four times -6.02 dB from 0x18 on
    const Bytes mixer{0x18, 0x00, 0x40, 0x26, 0xE7, 0x00, 0x40, 0x26, 0xE7, 0x00, 0x40, 0x26, 0xE7, 0x00, 0x40, 0x26, 0xE7};
    EXPECT_NE(std::find(writes.begin(), writes.end(), mixer), writes.end());
    const auto has = [&](Bytes b) { return std::find(writes.begin(), writes.end(), b) != writes.end(); };
    EXPECT_TRUE(has({0x7F, 0x8C}));
    EXPECT_TRUE(has({0x00, 0x29}));
    EXPECT_TRUE(has({0x02, 0x10}));  // 384 kHz, BTL, BD
    EXPECT_TRUE(has({0x54, 16}));    // AGAIN -8 dB
    EXPECT_TRUE(has({0x4C, 0x48}));  // -12 dB
    EXPECT_TRUE(has({0x51, 0x11}));  // mute fading 53 ms
    EXPECT_EQ(writes.back(), (Bytes{0x03, 0x03}));  // PLAY last
    EXPECT_TRUE(Amp::mute(true));
    EXPECT_EQ(ctrl2, 0x0B);
    EXPECT_TRUE(Amp::power(false));
    EXPECT_EQ(ctrl2, 0x0A);  // HiZ, still muted
    EXPECT_TRUE(Amp::set_volume(0));
    EXPECT_EQ(writes.back(), (Bytes{0x4C, 0xFF}));
}

TEST(Tas5805m, AppliesAPpc3TableWithBurstAndDelay) {
    SimI2c::reset();
    std::vector<Bytes> writes;
    SimI2c::models[0x2C] = {[&](const Bytes& t) { writes.push_back(t); return true; }, nullptr};
    using Amp = Tas5805m<SimI2c, {.address = 0x2C}>;
    const std::array<tas5805m::RegisterWrite, 6> table{{{0x00, 0x00}, {0xFE, 5}, {0xFD, 4}, {0x18, 0x01}, {0x02, 0x03}, {0x04, 0x00}}};
    int delayed = 0;
    ASSERT_TRUE(Amp::apply(table, [&](int ms) { delayed += ms; }));
    EXPECT_EQ(delayed, 5);
    ASSERT_EQ(writes.size(), 2u);
    EXPECT_EQ(writes[1], (Bytes{0x18, 0x01, 0x02, 0x03, 0x04}));  // register 0x18 + 4 data bytes
}

// The codec's 9-bit registers: {address << 1 | D8, D7..D0}; the power-up order of datasheet 11.2.1.
TEST(Nau88c22, PowerUpSequenceBtl) {
    SimI2c::reset();
    std::map<std::uint8_t, std::uint16_t> regs;
    std::vector<std::pair<std::uint8_t, std::uint16_t>> order;
    std::uint8_t pointer = 0;
    SimI2c::models[0x1A] = {[&](const Bytes& t) {
                                pointer = static_cast<std::uint8_t>(t[0] >> 1);
                                if (t.size() == 2) {
                                    const auto v = static_cast<std::uint16_t>(((t[0] & 1) << 8) | t[1]);
                                    regs[pointer] = v;
                                    order.emplace_back(pointer, v);
                                }
                                return true;
                            },
                            [&](Bytes& rx) {
                                const std::uint16_t v = pointer == 63 ? 0x01A : regs[pointer];
                                rx[0] = static_cast<std::uint8_t>(v >> 8);
                                rx[1] = static_cast<std::uint8_t>(v);
                                return true;
                            }};
    using Codec = Nau88c22<SimI2c, {.mclk_hz = 11'289'600, .sample_hz = 44'100, .vddspk_above_3v6 = true, .initial_volume = 228}>;
    std::uint32_t waited = 0;
    ASSERT_TRUE(Codec::init([&](std::uint32_t ms) { waited += ms; }));
    EXPECT_EQ(waited, 250u);
    ASSERT_GE(order.size(), 6u);
    EXPECT_EQ(order[0], (std::pair<std::uint8_t, std::uint16_t>{0, 0}));        // software reset
    EXPECT_EQ(order[1], (std::pair<std::uint8_t, std::uint16_t>{49, 0x05E}));   // LDACRMX, boosts, TSEN
    const auto r1 = std::find_if(order.begin(), order.end(), [](auto& w) { return w.first == 1; });
    ASSERT_NE(r1, order.end());
    EXPECT_EQ(r1->second, 0x104);       // tie-off buffers first (datasheet value)
    EXPECT_EQ((r1 + 1)->second, 0x10D); // then VREF through 80 k
    EXPECT_EQ(regs[3], 0x06F);
    EXPECT_EQ(regs[4], 0x010);   // 16 bit, I2S
    EXPECT_EQ(regs[6], 0x000);   // MCLK pin, /1, slave
    EXPECT_EQ(regs[43], 0x010);  // RSUBBYP: BTL
    EXPECT_EQ(regs[54], 0x039);  // 0 dB
    EXPECT_EQ(regs[55], 0x139);  // with the update bit
    ASSERT_TRUE(Codec::set_volume(0));
    EXPECT_EQ(regs[55], 0x140);  // muted
    ASSERT_TRUE(Codec::set_volume(100));
    ASSERT_TRUE(Codec::mute(true));
    EXPECT_EQ(regs[54], 0x040);
    ASSERT_TRUE(Codec::mute(false));
    EXPECT_EQ(regs[55], 0x119);  // the volume comes back: 100 / 4 = 25 (-32 dB)
}

}  // namespace
