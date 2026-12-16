// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <numbers>
#include <vector>

#include "rtos/wifi/iq.hpp"

namespace iq = rtos::wifi::iq;

namespace {

// a complex tone at bin `bin` of 256, amplitude `a`, with DC and I/Q imbalance
std::vector<iq::IqSample> tone(std::size_t n, double bin, double a, double dc_i = 0, double dc_q = 0, double gain = 1,
                               double phase_deg = 0) {
    std::vector<iq::IqSample> v(n);
    const double phi = phase_deg * std::numbers::pi / 180;
    for (std::size_t k = 0; k < n; ++k) {
        const double t = 2 * std::numbers::pi * bin * static_cast<double>(k) / 256;
        v[k].i = static_cast<std::int16_t>(std::lround(dc_i + a * gain * std::cos(t)));
        v[k].q = static_cast<std::int16_t>(std::lround(dc_q + a * std::sin(t + phi)));
        v[k].gain = 40;
    }
    return v;
}

}  // namespace

TEST(WifiIq, SignedFieldsOfTheCaptureWord) {
    // the ESP32-S3 dump word: I bits 0..9, Q bits 10..19, both 10-bit two's complement
    const std::uint32_t w = 0x3FFu | (0x200u << 10) | (77u << 20);
    EXPECT_EQ(iq::signed_field(w, 0, 10), -1);
    EXPECT_EQ(iq::signed_field(w, 10, 10), -512);
    EXPECT_EQ(iq::signed_field(0x1FF, 0, 10), 511);
    EXPECT_EQ((w >> 20) & 0xFF, 77u);
}

TEST(WifiIq, StatsOfAToneWithOffsetAndImbalance) {
    const auto v = tone(4096, 16, 200, 10, -6, std::pow(10.0, 1.0 / 20), 5);  // +1 dB on I, 5 degrees
    const iq::Stats s = iq::stats(v, 10);
    EXPECT_NEAR(s.dc_i, 10, 0.5);
    EXPECT_NEAR(s.dc_q, -6, 0.5);
    EXPECT_NEAR(s.amplitude_imbalance_db, 1.0, 0.05);
    EXPECT_NEAR(s.phase_imbalance_deg, 5.0, 0.3);
    // power: (a^2 g^2 + a^2) / 2 = 0.5 * 200^2 * (1.259 + 1); full scale 512^2
    EXPECT_NEAR(s.power_dbfs, 10 * std::log10(0.5 * 200.0 * 200 * (std::pow(10.0, 0.1) + 1) / (512.0 * 512)), 0.1);
    EXPECT_EQ(s.clipped, 0u);
    EXPECT_EQ(s.gain_mode, 40);
    EXPECT_EQ(s.gain_min, 40);
    EXPECT_EQ(s.gain_max, 40);
}

TEST(WifiIq, ClippingIsCounted) {
    auto v = tone(1024, 3, 600);  // beyond 10 bits: clamp like a converter
    for (auto& x : v) {
        x.i = static_cast<std::int16_t>(std::clamp<int>(x.i, -512, 511));
        x.q = static_cast<std::int16_t>(std::clamp<int>(x.q, -512, 511));
    }
    const iq::Stats s = iq::stats(v, 10);
    EXPECT_GT(s.clipped, 100u);
    EXPECT_EQ(s.peak, 512);
}

TEST(WifiIq, SpectrumPutsAToneInItsBin) {
    const auto v = tone(256 * 8, 32, 256);  // +fs/8
    std::array<std::complex<float>, 256> work;
    std::array<float, 256> db;
    iq::spectrum<256>(v, 10, work, db);
    const auto peak = static_cast<std::size_t>(std::max_element(db.begin(), db.end()) - db.begin());
    EXPECT_EQ(peak, 128u + 32);  // DC in the middle
    EXPECT_NEAR(db[peak], 20 * std::log10(256.0 / 512), 0.2);  // half full scale: -6 dB
    EXPECT_LT(db[128 - 32], db[peak] - 60);  // no image: no imbalance
    // a negative frequency lands left of DC
    const auto w = tone(256 * 8, -40, 256);
    iq::spectrum<256>(w, 10, work, db);
    EXPECT_EQ(static_cast<std::size_t>(std::max_element(db.begin(), db.end()) - db.begin()), 128u - 40);
}
