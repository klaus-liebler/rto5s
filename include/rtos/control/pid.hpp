// SPDX-License-Identifier: MIT
//
// Controllers: PID in parallel form with conditional integration, and PID-T1 as a discrete
// difference equation (Tustin-like, from a textbook example; test vector in pid_test.cpp).
//
//   rtos::control::Pid<float> pid{{.out_min = 0, .out_max = 100, .cycle_ms = 100}};
//   pid.set_parameters(2.0f, 30'000, 500);        // Kp, Tn (0: no I part), Tv (0: no D part)
//   pid.set_mode(Mode::closed_loop, now, setpoint, input);
//   loop:  if (auto y = pid.update(now, setpoint, input)) { fan.set(*y); }
//
// update() computes once per cycle (wrap-safe millisecond time) and returns nullopt in
// between, or when the controller is off. Inputs are values, not pointers: the caller decides
// where they come from.
//
// Taken over from espidf-components/pidcontroller (Klaus, MIT), with fixes:
// - Direction::reverse is honoured (the predecessor ignored it);
// - Tn = 0 means "no integral part" instead of a division by zero;
// - the PID's anti-windup stops integrating only while the output is saturated *and* the
//   integral would push it further out (the predecessor stopped whenever P + D alone were out
//   of range, and let I grow while P + D + I saturated);
// - PID-T1 limit_state clamps against out_min - working point (the predecessor added it);
// - the time of the last computation starts defined (the predecessor's could be garbage).
#pragma once

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <optional>

#include "rtos/time.hpp"

namespace rtos::control {

enum class Direction : std::uint8_t {
    direct,  ///< output rises while input < setpoint (heater)
    reverse, ///< output rises while input > setpoint (cooler)
};

enum class Mode : std::uint8_t {
    off,         ///< update() returns nothing
    open_loop,   ///< update() returns the setpoint (clamped): manual control
    closed_loop, ///< update() returns the controller output
};

template <std::floating_point T>
struct ControllerConfig {
    T out_min = 0;  ///< absolute output limits (e.g. 0..100 % fan power); the working point
    T out_max = 1;  ///< does not shift them
    std::uint32_t cycle_ms = 100;
    Direction direction = Direction::direct;
};

/// Shared by Pid and PidT1: mode, cycle timing, working point.
template <std::floating_point T>
class ControllerBase {
public:
    constexpr explicit ControllerBase(const ControllerConfig<T>& c) noexcept : cfg_(c) {}

    [[nodiscard]] constexpr Mode mode() const noexcept { return mode_; }
    /// Added to the controller output (the output at zero error), e.g. the feed-forward value.
    constexpr void set_working_point(T offset) noexcept { working_point_ = offset; }
    [[nodiscard]] constexpr const ControllerConfig<T>& config() const noexcept { return cfg_; }

protected:
    [[nodiscard]] constexpr T error(T setpoint, T input) const noexcept {
        return cfg_.direction == Direction::direct ? setpoint - input : input - setpoint;
    }
    [[nodiscard]] constexpr T clamp(T y) const noexcept { return std::clamp(y, cfg_.out_min, cfg_.out_max); }
    /// True once per cycle; the first call after start() is due at once.
    constexpr bool due(std::uint32_t now_ms) noexcept {
        if (!started_) {
            started_ = true;
        } else if (!rtos::reached(now_ms, last_ms_ + cfg_.cycle_ms)) {
            return false;
        }
        last_ms_ = now_ms;
        return true;
    }
    constexpr void restart() noexcept { started_ = false; }

    ControllerConfig<T> cfg_;
    Mode mode_ = Mode::off;
    T working_point_ = 0;

private:
    std::uint32_t last_ms_ = 0;
    bool started_ = false;
};

/// PID, parallel form: y = Kp·e + Kp·T/Tn·Σe + Kp·Tv/T·Δe (+ working point).
template <std::floating_point T>
class Pid : public ControllerBase<T> {
    using Base = ControllerBase<T>;

public:
    constexpr explicit Pid(const ControllerConfig<T>& c) noexcept : Base(c) {}

    /// Kp ≥ 0, Tn (reset time) and Tv (derivative time) in ms; Tn = 0 disables the I part.
    constexpr bool set_parameters(T kp, std::uint32_t tn_ms, std::uint32_t tv_ms) noexcept {
        if (kp < 0) {
            return false;
        }
        const T cycle = static_cast<T>(this->cfg_.cycle_ms);
        kp_ = kp;
        ki_ = tn_ms == 0 ? T{0} : cycle / static_cast<T>(tn_ms);
        kd_ = static_cast<T>(tv_ms) / cycle;
        return true;
    }

    /// Entering closed_loop starts from a clean state (no integral, no derivative kick).
    constexpr void set_mode(Mode m, T setpoint, T input) noexcept {
        if (m == Mode::closed_loop && this->mode_ != Mode::closed_loop) {
            integral_ = 0;
            last_p_ = kp_ * this->error(setpoint, input);
            this->restart();
        }
        this->mode_ = m;
    }

    constexpr std::optional<T> update(std::uint32_t now_ms, T setpoint, T input) noexcept {
        switch (this->mode_) {
            case Mode::off:
                return std::nullopt;
            case Mode::open_loop:
                return this->clamp(setpoint);
            case Mode::closed_loop:
                break;
        }
        if (!this->due(now_ms)) {
            return std::nullopt;
        }
        const T p = kp_ * this->error(setpoint, input);
        const T d = kd_ * (p - last_p_);
        last_p_ = p;
        const T step = ki_ * p;
        const T raw = p + d + integral_ + step + this->working_point_;
        const T out = this->clamp(raw);
        // conditional integration: hold the integral while it would drive a saturated output further
        const bool saturated_high = raw > this->cfg_.out_max && step > 0;
        const bool saturated_low = raw < this->cfg_.out_min && step < 0;
        windup_ = saturated_high || saturated_low;
        if (!windup_) {
            integral_ += step;
        }
        return out;
    }

    [[nodiscard]] constexpr T integral() const noexcept { return integral_; }
    [[nodiscard]] constexpr bool anti_windup_active() const noexcept { return windup_; }

private:
    T kp_ = 0, ki_ = 0, kd_ = 0;
    T integral_ = 0, last_p_ = 0;
    bool windup_ = false;
};

enum class AntiWindup : std::uint8_t {
    clamp_output,       ///< the output is limited, the internal state is not
    limit_state,        ///< the state y(k) is limited to the output range
    integrator_off,     ///< while saturated, the coefficients without I part are used
};

/// PID-T1 (PID with a first-order lag on the D part) as a difference equation:
///   y(k) = -a1·y(k-1) - a2·y(k-2) + b0·e(k) + b1·e(k-1) + b2·e(k-2)
/// Rule of thumb: T1 = 0.2·Tv.
template <std::floating_point T>
class PidT1 : public ControllerBase<T> {
    using Base = ControllerBase<T>;

public:
    struct Coefficients {
        T a1 = 0, a2 = 0, b0 = 0, b1 = 0, b2 = 0;
    };

    constexpr explicit PidT1(const ControllerConfig<T>& c, AntiWindup aw = AntiWindup::integrator_off) noexcept
        : Base(c), anti_windup_(aw) {}

    /// Kp ≥ 0, Tn > 0, Tv ≥ 0, T1 ≥ 0 (all in ms).
    constexpr bool set_parameters(T kp, std::uint32_t tn_ms, std::uint32_t tv_ms, std::uint32_t t1_ms) noexcept {
        if (kp < 0 || tn_ms == 0) {
            return false;
        }
        const T tn = static_cast<T>(tn_ms) / 1000, tv = static_cast<T>(tv_ms) / 1000;
        const T tc = static_cast<T>(this->cfg_.cycle_ms) / 1000, t1 = static_cast<T>(t1_ms) / 1000;
        const T k = kp / (1 + t1 / tc);
        const T d = (tv + t1) / tc;
        const T two_tn = 2 * tn;
        c_.a1 = -1 - t1 / (t1 + tc);
        c_.a2 = t1 / (t1 + tc);
        c_.b0 = k * (1 + (tc + t1) / two_tn + d);
        c_.b1 = k * (-1 + tc / two_tn - 2 * d);
        c_.b2 = k * (-t1 / two_tn + d);
        no_i_ = c_;
        no_i_.b0 = k * (1 + d);
        no_i_.b1 = k * (-1 - 2 * d);
        no_i_.b2 = k * d;
        return true;
    }

    constexpr void set_mode(Mode m) noexcept {
        if (m == Mode::closed_loop && this->mode_ != Mode::closed_loop) {
            y1_ = y2_ = e1_ = e2_ = 0;
            this->restart();
        }
        this->mode_ = m;
    }

    constexpr std::optional<T> update(std::uint32_t now_ms, T setpoint, T input) noexcept {
        switch (this->mode_) {
            case Mode::off:
                return std::nullopt;
            case Mode::open_loop:
                return this->clamp(setpoint);
            case Mode::closed_loop:
                break;
        }
        if (!this->due(now_ms)) {
            return std::nullopt;
        }
        const T lo = this->cfg_.out_min - this->working_point_, hi = this->cfg_.out_max - this->working_point_;
        const T e = this->error(setpoint, input);
        const bool saturated = y1_ >= hi || y1_ <= lo;
        const Coefficients& c = anti_windup_ == AntiWindup::integrator_off && saturated ? no_i_ : c_;
        T y = -c.a1 * y1_ - c.a2 * y2_ + c.b0 * e + c.b1 * e1_ + c.b2 * e2_;
        if (anti_windup_ != AntiWindup::clamp_output) {
            y = std::clamp(y, lo, hi);
        }
        y2_ = y1_;
        y1_ = y;
        e2_ = e1_;
        e1_ = e;
        return this->clamp(y + this->working_point_);
    }

    [[nodiscard]] constexpr const Coefficients& coefficients() const noexcept { return c_; }

private:
    AntiWindup anti_windup_;
    Coefficients c_{}, no_i_{};
    T y1_ = 0, y2_ = 0, e1_ = 0, e2_ = 0;
};

}  // namespace rtos::control
