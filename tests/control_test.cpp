// SPDX-License-Identifier: MIT
//
// Controllers (rtos/control/pid.hpp): PID with conditional integration and PID-T1.
#include <gtest/gtest.h>

#include <cstdint>

#include "rtos/control/pid.hpp"

namespace {

using namespace rtos::control;

// The basic test: P, I and D parts of one step, once per cycle.
TEST(Pid, PartsAndCycle) {
    Pid<double> pid{{.out_min = -100, .out_max = 100, .cycle_ms = 100}};
    ASSERT_TRUE(pid.set_parameters(2.0, 1'000, 200));  // ki = T/Tn = 0.1, kd = Tv/T = 2
    pid.set_mode(Mode::closed_loop, 10.0, 10.0);      // no error: last P = 0
    auto y = pid.update(0, 15.0, 10.0);               // e = 5: P = 10, D = 2·(10-0) = 20, I = 0.1·10 = 1
    ASSERT_TRUE(y);
    EXPECT_DOUBLE_EQ(*y, 31.0);
    EXPECT_FALSE(pid.update(50, 15.0, 10.0));         // not due
    y = pid.update(100, 15.0, 10.0);                  // P = 10, D = 0, I = 2
    ASSERT_TRUE(y);
    EXPECT_DOUBLE_EQ(*y, 12.0);
}

TEST(Pid, ReverseDirectionAndNoIntegralForTn0) {
    Pid<float> pid{{.out_min = 0, .out_max = 100, .cycle_ms = 10, .direction = Direction::reverse}};
    ASSERT_TRUE(pid.set_parameters(1.0f, 0, 0));  // predecessor: division by zero
    pid.set_mode(Mode::closed_loop, 20.0f, 20.0f);
    EXPECT_FLOAT_EQ(*pid.update(0, 20.0f, 30.0f), 10.0f);  // too warm: a cooler runs
    EXPECT_FLOAT_EQ(*pid.update(10, 20.0f, 30.0f), 10.0f);
    EXPECT_FLOAT_EQ(pid.integral(), 0.0f);
}

TEST(Pid, AntiWindupHoldsTheIntegralWhileSaturated) {
    Pid<double> pid{{.out_min = 0, .out_max = 10, .cycle_ms = 1}};
    ASSERT_TRUE(pid.set_parameters(1.0, 10, 0));  // ki = 0.1
    pid.set_mode(Mode::closed_loop, 0.0, 0.0);
    for (std::uint32_t t = 0; t < 1'000; ++t) (void)pid.update(t, 100.0, 0.0);  // far away: saturated
    EXPECT_LT(pid.integral(), 10.0);
    EXPECT_TRUE(pid.anti_windup_active());
    // back below the setpoint: the output leaves the limit at once, no wound-up integral to unwind
    const auto y = pid.update(1'000, 0.0, 5.0);
    ASSERT_TRUE(y);
    EXPECT_LT(*y, 10.0);
}

TEST(Pid, WrapAroundOfTheMillisecondClock) {
    Pid<double> pid{{.out_min = -10, .out_max = 10, .cycle_ms = 100}};
    ASSERT_TRUE(pid.set_parameters(1.0, 0, 0));
    pid.set_mode(Mode::closed_loop, 0.0, 0.0);
    EXPECT_TRUE(pid.update(0xFFFF'FFC0u, 1.0, 0.0));
    EXPECT_FALSE(pid.update(0x0000'0010u, 1.0, 0.0));  // 80 ms later
    EXPECT_TRUE(pid.update(0x0000'0030u, 1.0, 0.0));   // 112 ms later
}

TEST(Pid, OpenLoopAndOff) {
    Pid<double> pid{{.out_min = 0, .out_max = 50, .cycle_ms = 1}};
    EXPECT_FALSE(pid.update(0, 1.0, 0.0));
    pid.set_mode(Mode::open_loop, 0.0, 0.0);
    EXPECT_DOUBLE_EQ(*pid.update(0, 70.0, 0.0), 50.0);
}

// The textbook example the predecessor quotes: Kp = 10, Tn = 4 s, Tv = 0.5 s, T1 = 0.1 s, T = 0.05 s
// gives a1 = -1.67, a2 = 0.67, b0 = 43.4, b1 = -83.31, b2 = 39.96.
TEST(PidT1, CoefficientsOfTheTextbookExample) {
    PidT1<double> c{{.out_min = -1e6, .out_max = 1e6, .cycle_ms = 50}};
    ASSERT_TRUE(c.set_parameters(10.0, 4'000, 500, 100));
    EXPECT_NEAR(c.coefficients().a1, -1.67, 0.005);
    EXPECT_NEAR(c.coefficients().a2, 0.67, 0.005);
    EXPECT_NEAR(c.coefficients().b0, 43.4, 0.05);
    EXPECT_NEAR(c.coefficients().b1, -83.31, 0.05);
    EXPECT_NEAR(c.coefficients().b2, 39.96, 0.05);
}

TEST(PidT1, StepResponseSettlesToTheIntegral) {
    PidT1<double> c{{.out_min = -1e6, .out_max = 1e6, .cycle_ms = 50}, AntiWindup::clamp_output};
    ASSERT_TRUE(c.set_parameters(10.0, 4'000, 500, 100));
    c.set_mode(Mode::closed_loop);
    double y = 0;
    for (std::uint32_t k = 0; k <= 80; ++k) y = *c.update(k * 50, 1.0, 0.0);  // 4 s of constant error 1
    // after the D part decays: Kp·(1 + t/Tn) = 10·(1 + 4/4) = 20 (trapezoidal: within half a step)
    EXPECT_NEAR(y, 20.0, 0.2);
}

TEST(PidT1, LimitStateUsesTheWorkingPointCorrectly) {
    PidT1<double> c{{.out_min = 0, .out_max = 100, .cycle_ms = 10}, AntiWindup::limit_state};
    ASSERT_TRUE(c.set_parameters(1.0, 1'000, 0, 0));
    c.set_working_point(30.0);
    c.set_mode(Mode::closed_loop);
    double y = 0;
    for (std::uint32_t k = 0; k < 100; ++k) y = *c.update(k * 10, 0.0, 1'000.0);  // far too high
    EXPECT_DOUBLE_EQ(y, 0.0);  // predecessor: clamped the state at out_min + working point = 30
}

}  // namespace
