// SPDX-License-Identifier: MIT
//
// Measuring sensors in steps, without blocking: the common upward interface of the I2C sensor
// drivers (rtos/devices/), the same on every chip - a driver is a template over an I2C bus
// (devices::I2cBus: stm32::I2cMaster, stm32::v1::I2cMaster, esp32s3::I2cMaster, a simulated bus
// in the host tests), and its steps never wait: each returns how long to wait before the next.
//
//   using Climate = rtos::devices::Aht2x<I2c1>;
//   rtos::devices::SensorRunner<Climate> climate;
//   for (;;) {                                       // an I/O thread
//       if (climate.poll(now_ms())) { auto r = *climate.reading(); ... }
//       sleep_until(climate.next_ms());              // or poll several runners, sleep until the earliest
//   }
//
// A sensor (concept PolledSensor) has a Reading type and four static steps:
//   probe()           does the chip answer (and is it the right one)?
//   init()            reset and configure, once after the probe
//   trigger()         start one measurement (sensors that measure continuously: nothing to do)
//   readout(reading)  fetch and convert the measurement
// Each step but probe() returns a SensorStep: done (go on with the next step after wait_ms),
// again (call the same step again after wait_ms: a multi-phase reset, a measurement not ready
// yet) or failed. The runner's cycle: probe -> init -> trigger -> readout -> trigger -> ...;
// a failure or a missing chip ends the cycle and it starts over with the probe after RetryMs
// (a sensor plugged in later, or one that lost its power, comes back by itself).
//
// Successor of the ESP-IDF component i2c_sensor (espidf-components, I2CSensor: Probe ->
// Initialize -> Trigger -> Readout as a state machine, MIT): the same cycle, but the steps are
// static functions of a template instead of virtual methods, no step blocks (the predecessor's
// drivers slept inside Initialize with vTaskDelay), the time is passed in (milliseconds of any
// wrapping clock, rtos/time.hpp) and a failed sensor is probed again instead of staying failed.
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "rtos/devices/i2c.hpp"
#include "rtos/time.hpp"

namespace rtos::devices {

/// The result of one sensor step.
struct SensorStep {
    enum class Result : std::uint8_t { done, again, failed };
    Result result = Result::failed;
    std::uint32_t wait_ms = 0;  ///< before the next step (done) or the same step (again)

    [[nodiscard]] static constexpr SensorStep done(std::uint32_t ms = 0) noexcept { return {Result::done, ms}; }
    [[nodiscard]] static constexpr SensorStep again(std::uint32_t ms) noexcept { return {Result::again, ms}; }
    [[nodiscard]] static constexpr SensorStep failed() noexcept { return {Result::failed, 0}; }
    /// done(ms) if `ok`, else failed() - for steps that are one bus transfer.
    [[nodiscard]] static constexpr SensorStep done_if(bool ok, std::uint32_t ms = 0) noexcept {
        return ok ? done(ms) : failed();
    }
    [[nodiscard]] constexpr bool operator==(const SensorStep&) const = default;
};

template <class S>
concept PolledSensor = requires(typename S::Reading& r) {
    typename S::Reading;
    { S::probe() } noexcept -> std::same_as<bool>;
    { S::init() } noexcept -> std::same_as<SensorStep>;
    { S::trigger() } noexcept -> std::same_as<SensorStep>;
    { S::readout(r) } noexcept -> std::same_as<SensorStep>;
};

enum class SensorState : std::uint8_t {
    idle,         ///< probe due
    initializing, ///< init() in progress (again)
    ready,        ///< trigger due
    measuring,    ///< readout due
    not_found,    ///< the probe failed; probed again after the retry time
    failed,       ///< a step failed; probed again after the retry time
};

/// Drives one PolledSensor: call poll() with the current time in milliseconds whenever
/// next_ms() is reached (calling it earlier does nothing). The last reading stays valid until a
/// step fails or the probe misses the chip.
template <PolledSensor S, std::uint32_t RetryMs = 5'000>
class SensorRunner {
public:
    using Reading = typename S::Reading;

    /// One step if it is due. True when it produced a new reading.
    bool poll(std::uint32_t now_ms) noexcept {
        if (!started_) {
            started_ = true;
            next_ = now_ms;
        }
        if (!reached(now_ms, next_)) {
            return false;
        }
        switch (state_) {
            case SensorState::idle:
            case SensorState::not_found:
            case SensorState::failed:
                if (!S::probe()) {
                    fail(SensorState::not_found, now_ms);
                    return false;
                }
                state_ = SensorState::initializing;
                run(S::init(), SensorState::ready, now_ms);
                return false;
            case SensorState::initializing:
                run(S::init(), SensorState::ready, now_ms);
                return false;
            case SensorState::ready:
                run(S::trigger(), SensorState::measuring, now_ms);
                return false;
            case SensorState::measuring: {
                Reading r{};
                const SensorStep step = S::readout(r);
                if (step.result == SensorStep::Result::done) {
                    reading_ = r;
                    ++readings_;
                }
                return run(step, SensorState::ready, now_ms) && step.result == SensorStep::Result::done;
            }
        }
        return false;
    }

    [[nodiscard]] const std::optional<Reading>& reading() const noexcept { return reading_; }
    [[nodiscard]] SensorState state() const noexcept { return state_; }
    /// When poll() has work again (only meaningful after the first poll()).
    [[nodiscard]] std::uint32_t next_ms() const noexcept { return next_; }
    [[nodiscard]] std::uint32_t errors() const noexcept { return errors_; }
    [[nodiscard]] std::uint32_t readings() const noexcept { return readings_; }

private:
    bool run(SensorStep step, SensorState next_state, std::uint32_t now_ms) noexcept {
        switch (step.result) {
            case SensorStep::Result::done:
                state_ = next_state;
                next_ = now_ms + step.wait_ms;
                return true;
            case SensorStep::Result::again:
                next_ = now_ms + step.wait_ms;
                return false;
            case SensorStep::Result::failed:
                break;
        }
        fail(SensorState::failed, now_ms);
        return false;
    }
    void fail(SensorState s, std::uint32_t now_ms) noexcept {
        if (s == SensorState::failed || state_ != SensorState::not_found) {
            ++errors_;
        }
        state_ = s;
        reading_.reset();
        next_ = now_ms + RetryMs;
    }

    std::optional<Reading> reading_;
    SensorState state_ = SensorState::idle;
    bool started_ = false;
    std::uint32_t next_ = 0;
    std::uint32_t errors_ = 0;
    std::uint32_t readings_ = 0;
};

/// The 8-bit CRC of Sensirion-style and Aosong sensors: polynomial 0x31 (x^8 + x^5 + x^4 + 1),
/// start 0xFF, no reflection, no final XOR.
[[nodiscard]] constexpr std::uint8_t crc8_31(const std::uint8_t* data, std::size_t length) noexcept {
    std::uint8_t crc = 0xFF;
    for (std::size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = static_cast<std::uint8_t>((crc & 0x80) != 0 ? (crc << 1) ^ 0x31 : crc << 1);
        }
    }
    return crc;
}
inline constexpr std::array<std::uint8_t, 2> crc8_31_example{0xBE, 0xEF};
static_assert(crc8_31(crc8_31_example.data(), 2) == 0x92);  // Sensirion SHT3x datasheet example

/// Plain transfers of one device: what the sensor drivers need beyond I2cRegisters.
template <class Bus, std::uint8_t Address>
struct I2cDevice {
    template <class R>
    static constexpr bool ok(R r) noexcept {
        return r == R::Ok;
    }
    static bool write(std::span<const std::byte> tx) noexcept { return ok(Bus::write_read(Address, tx, {})); }
    static bool read(std::span<std::byte> rx) noexcept { return ok(Bus::write_read(Address, {}, rx)); }
    static bool write_read(std::span<const std::byte> tx, std::span<std::byte> rx) noexcept {
        return ok(Bus::write_read(Address, tx, rx));
    }
    template <class... B>
    static bool command(B... bytes) noexcept {
        const std::byte tx[]{std::byte{static_cast<std::uint8_t>(bytes)}...};
        return write(tx);
    }
    /// Address only (write, no data): does the device acknowledge?
    static bool present() noexcept { return ok(Bus::write_read(Address, {}, {})); }
};

}  // namespace rtos::devices
