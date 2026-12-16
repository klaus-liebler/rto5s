// SPDX-License-Identifier: MIT
// ProfileStepper: step periods of a ramp chosen at run time (linear or sigmoid acceleration).
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "rtos/motion/profile_stepper.hpp"

namespace {

using rtos::motion::ProfileStepper;
using rtos::motion::RampShape;
using rtos::motion::StepProfile;

constexpr std::uint32_t tick_hz = 1'000'000;

ProfileStepper make(RampShape shape, std::uint32_t start = 200, std::uint32_t cruise = 4000, std::uint32_t accel = 20'000) {
    ProfileStepper p;
    EXPECT_EQ(p.configure({.start_hz = start, .cruise_hz = cruise, .accel = accel, .shape = shape}, tick_hz, 0xFFFF), nullptr);
    return p;
}

// A TimerStepper (with its ProfileStepper) lives in a DMA section: zeroed at start-up, not loaded
// from flash. Its start values must therefore all be 0 - non-zero defaults (the former default
// profile) never arrived, and with an unzeroed section the stepper read SRAM garbage at boot (FCU
// revision 1 locked up). Zero means "not configured": no move until configure().
TEST(ProfileStepper, StartsAllZeroAndPlansNothingUntilConfigured) {
    static constinit ProfileStepper fresh;  // static: zero-initialized first, then the defaults
    const auto* bytes = reinterpret_cast<const unsigned char*>(&fresh);
    EXPECT_TRUE(std::all_of(bytes, bytes + sizeof fresh, [](unsigned char b) { return b == 0; }));
    ProfileStepper p;
    EXPECT_EQ(p.begin(100), 0u);
    EXPECT_EQ(p.total(), 0u);
}

TEST(ProfileStepper, LinearRampHasConstantAcceleration) {
    auto p = make(RampShape::Linear);
    // S = (4000^2 - 200^2) / (2 * 20000) = 399 steps
    EXPECT_EQ(p.ramp_steps(), 399u);
    p.begin(2000);
    EXPECT_EQ(p.period(0), 5000u) << "first step at the start rate";
    // v(s) = sqrt(v0^2 + 2 a s): the rate at the start of each step
    for (std::uint32_t s : {1u, 50u, 200u, 398u}) {
        const double v = std::sqrt(200.0 * 200 + 2.0 * 20'000 * s);
        EXPECT_NEAR(p.period(s), 1e6 / v, 1.0) << s;
    }
    // the time over the ramp is (vc - v0) / a = 0.19 s
    double t = 0;
    for (std::uint32_t s = 0; s < p.ramp_steps(); ++s) t += p.period(s);
    EXPECT_NEAR(t / 1e6, 0.19, 0.01);
    EXPECT_EQ(p.period(1000), 250u) << "cruise at 4000 steps/s";
}

TEST(ProfileStepper, SigmoidIsGentleAtBothEndsAndCoversTheSameDistance) {
    auto lin = make(RampShape::Linear), sig = make(RampShape::Sigmoid);
    EXPECT_EQ(sig.ramp_steps(), lin.ramp_steps());
    sig.begin(2000);
    lin.begin(2000);
    // near the start the sigmoid accelerates more slowly than the linear ramp, in the middle faster:
    // the acceleration dv/dt = v dv/ds peaks at k / (4 (sig(k/2) - sig(-k/2))) a = 2.5 a (k = 10)
    EXPECT_GT(sig.period(20), lin.period(20));
    double peak = 0;
    for (std::uint32_t s = 1; s < sig.ramp_steps(); ++s) peak = std::max(peak, double(sig.rate(s)) * (sig.rate(s) - sig.rate(s - 1)));
    EXPECT_NEAR(peak / 20'000, 2.5, 0.2);
    // the rate never falls during the ramp, and it reaches the cruise rate at its end
    for (std::uint32_t s = 1; s < sig.ramp_steps(); ++s) EXPECT_GE(sig.rate(s), sig.rate(s - 1)) << s;
    EXPECT_NEAR(sig.rate(0), 200.0f, 0.5f);
    EXPECT_NEAR(sig.rate(sig.ramp_steps() - 1), 4000.0f, 40.0f);
}

// The sigmoid runs over the time of the linear ramp, not over its distance: over the distance, the
// rate stayed near the start rate for the first fifth of the steps, and with a low start rate those
// steps took seconds - the FCU's stepper 2 needed 17 s for 400 steps (v0 6.25/s, vc 250/s,
// a 112.5/s^2) where the linear ramp needs 3.9 s.
TEST(ProfileStepper, SigmoidTakesAboutTheTimeOfTheLinearRamp) {
    const auto move_s = [](ProfileStepper& p, std::int32_t n) {
        p.begin(n);
        double t = 0;
        for (std::uint32_t k = 0; k < p.total(); ++k) t += p.period(k);
        return t / tick_hz;
    };
    // FCU stepper 2 in 1/16 microsteps: 400 full steps = 6400 steps, rates x 16
    auto lin = make(RampShape::Linear, 100, 4000, 1800), sig = make(RampShape::Sigmoid, 100, 4000, 1800);
    const double t_lin = move_s(lin, 6400), t_sig = move_s(sig, 6400);
    EXPECT_NEAR(t_lin, 3.7, 0.1);
    EXPECT_LT(t_sig, 1.3 * t_lin) << "sigmoid " << t_sig << " s, linear " << t_lin << " s";
    // a full ramp takes the linear ramp's time T = (vc - v0) / a
    sig.begin(20'000);
    double ramp = 0;
    for (std::uint32_t s = 0; s < sig.ramp_steps(); ++s) ramp += sig.period(s);
    EXPECT_NEAR(ramp / tick_hz, (4000.0 - 100) / 1800, 0.03);
}

TEST(ProfileStepper, DecelerationMirrorsTheRampAndShortMovesAreTriangles) {
    for (const auto shape : {RampShape::Linear, RampShape::Sigmoid}) {
        auto p = make(shape);
        p.begin(2000);
        for (std::uint32_t k = 0; k < 2000; ++k) EXPECT_EQ(p.period(k), p.period(1999 - k)) << k;
        // 101 steps: 50 up, the middle step, 50 down - never at the cruise rate
        p.begin(-101);
        EXPECT_EQ(p.total(), 101u);
        for (std::uint32_t k = 0; k < 101; ++k) EXPECT_GT(p.period(k), 250u) << k;
        EXPECT_LE(p.period(50), p.period(49));
        EXPECT_EQ(p.begin(0), 0u);
    }
}

TEST(ProfileStepper, RefusesWhatTheTimerCannotMakeAndKeepsTheOldProfile) {
    auto p = make(RampShape::Linear);
    EXPECT_NE(p.configure({.start_hz = 0, .cruise_hz = 100, .accel = 10}, tick_hz, 0xFFFF), nullptr);
    EXPECT_NE(p.configure({.start_hz = 100, .cruise_hz = 50, .accel = 10}, tick_hz, 0xFFFF), nullptr);
    EXPECT_NE(p.configure({.start_hz = 100, .cruise_hz = 200, .accel = 0}, tick_hz, 0xFFFF), nullptr);
    EXPECT_NE(p.configure({.start_hz = 10, .cruise_hz = 200, .accel = 10}, tick_hz, 0xFFFF), nullptr) << "100000 ticks > 16 bit";
    EXPECT_NE(p.configure({.start_hz = 100, .cruise_hz = 150'000, .accel = 10}, tick_hz, 0xFFFF), nullptr) << "< 10 ticks per step";
    EXPECT_EQ(p.profile().cruise_hz, 4000u) << "the old profile stays";
}

}  // namespace
