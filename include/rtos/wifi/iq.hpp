// SPDX-License-Identifier: MIT
//
// Baseband I/Q samples of a receiver: statistics and a spectrum, for diagnosing the radio's
// receive path (DC offset, I/Q imbalance, level, clipping, what occupies the band). Independent of
// the chip: the samples are signed integers of `bits` bits; the chip's capture
// (rtos/port/esp32s3/wifi/iq_capture.hpp) unpacks its words into IqSample.
//
// I/Q imbalance is estimated blindly from the statistics of a signal that is circular in the
// ideal receiver (noise, OFDM, several overlapping signals): amplitude imbalance
// sqrt(E[I^2] / E[Q^2]), phase imbalance asin(E[IQ] / sqrt(E[I^2] E[Q^2])), both after removing
// the DC offset. A single narrow tone or an empty, DC-dominated capture does not satisfy that.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>

namespace rtos::wifi::iq {

struct IqSample {
    std::int16_t i = 0;
    std::int16_t q = 0;
    std::uint8_t gain = 0;  ///< the receiver's gain index for this sample (AGC), chip-specific scale
};

/// A `bits`-bit two's-complement field at `shift` of `word`, sign-extended.
[[nodiscard]] constexpr std::int16_t signed_field(std::uint32_t word, unsigned shift, unsigned bits) noexcept {
    const std::uint32_t v = (word >> shift) & ((1u << bits) - 1u);
    const std::uint32_t sign = 1u << (bits - 1);
    return static_cast<std::int16_t>(static_cast<std::int32_t>(v ^ sign) - static_cast<std::int32_t>(sign));
}

struct Stats {
    std::size_t samples = 0;
    float dc_i = 0, dc_q = 0;            ///< mean, in LSB
    float power = 0;                     ///< mean |x - dc|^2, in LSB^2
    float power_dbfs = -200;             ///< relative to a full-scale sine (amplitude 2^(bits-1))
    float dc_dbfs = -200;                ///< |dc|^2 relative to full scale
    int peak = 0;                        ///< largest |I| or |Q|
    std::size_t clipped = 0;             ///< samples with I or Q at the converter's limit
    float amplitude_imbalance_db = 0;    ///< 20 log10 sqrt(E[I^2]/E[Q^2])
    float phase_imbalance_deg = 0;       ///< asin(E[IQ]/sqrt(E[I^2]E[Q^2])): Q = sin(t + phi) for I = cos(t)
    std::uint8_t gain_min = 255, gain_max = 0, gain_mode = 0;  ///< gain indices seen; the most frequent
};

/// Statistics of `samples` from a converter of `bits` bits (I and Q in -2^(bits-1)..2^(bits-1)-1).
[[nodiscard]] inline Stats stats(std::span<const IqSample> samples, unsigned bits) noexcept {
    Stats s;
    s.samples = samples.size();
    if (samples.empty()) {
        return s;
    }
    const int limit = (1 << (bits - 1)) - 1;
    double si = 0, sq = 0;
    std::array<std::uint32_t, 256> gains{};
    for (const IqSample& x : samples) {
        si += x.i;
        sq += x.q;
        s.peak = std::max({s.peak, std::abs(int{x.i}), std::abs(int{x.q})});
        if (x.i >= limit || x.i <= -limit - 1 || x.q >= limit || x.q <= -limit - 1) {
            ++s.clipped;
        }
        ++gains[x.gain];
    }
    const double n = static_cast<double>(samples.size());
    const double mi = si / n, mq = sq / n;
    double ii = 0, qq = 0, iq = 0;
    for (const IqSample& x : samples) {
        const double a = x.i - mi, b = x.q - mq;
        ii += a * a;
        qq += b * b;
        iq += a * b;
    }
    ii /= n;
    qq /= n;
    iq /= n;
    s.dc_i = static_cast<float>(mi);
    s.dc_q = static_cast<float>(mq);
    s.power = static_cast<float>(ii + qq);
    const double full = std::ldexp(1.0, 2 * static_cast<int>(bits - 1));  // a full-scale sine: |x|^2 = A^2
    if (s.power > 0) {
        s.power_dbfs = static_cast<float>(10 * std::log10(s.power / full));
    }
    if (const double dc = mi * mi + mq * mq; dc > 0) {
        s.dc_dbfs = static_cast<float>(10 * std::log10(dc / full));
    }
    if (ii > 0 && qq > 0) {
        s.amplitude_imbalance_db = static_cast<float>(10 * std::log10(ii / qq));
        s.phase_imbalance_deg =
            static_cast<float>(std::asin(std::clamp(iq / std::sqrt(ii * qq), -1.0, 1.0)) * 180 / std::numbers::pi);
    }
    std::uint32_t best = 0;
    for (std::size_t g = 0; g < gains.size(); ++g) {
        if (gains[g] == 0) {
            continue;
        }
        s.gain_min = std::min<std::uint8_t>(s.gain_min, static_cast<std::uint8_t>(g));
        s.gain_max = std::max<std::uint8_t>(s.gain_max, static_cast<std::uint8_t>(g));
        if (gains[g] > best) {
            best = gains[g];
            s.gain_mode = static_cast<std::uint8_t>(g);
        }
    }
    return s;
}

/// In-place radix-2 FFT (decimation in time) of N points.
template <std::size_t N>
void fft(std::array<std::complex<float>, N>& x) noexcept {
    static_assert(N >= 2 && (N & (N - 1)) == 0, "N: a power of two");
    for (std::size_t i = 1, j = 0; i < N; ++i) {
        std::size_t bit = N >> 1;
        for (; (j & bit) != 0; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            std::swap(x[i], x[j]);
        }
    }
    for (std::size_t len = 2; len <= N; len <<= 1) {
        const float angle = -2 * std::numbers::pi_v<float> / static_cast<float>(len);
        const std::complex<float> step(std::cos(angle), std::sin(angle));
        for (std::size_t i = 0; i < N; i += len) {
            std::complex<float> w(1, 0);
            for (std::size_t k = 0; k < len / 2; ++k) {
                const std::complex<float> u = x[i + k], v = x[i + k + len / 2] * w;
                x[i + k] = u + v;
                x[i + k + len / 2] = u - v;
                w *= step;
            }
        }
    }
}

/// The averaged power spectrum of `samples` (Welch: Hann-windowed blocks of N, no overlap), in
/// dB relative to a full-scale sine in one bin, ordered from -fs/2 to +fs/2 (bin N/2 is DC).
/// `work` is the caller's (no large frame on the stack).
template <std::size_t N>
void spectrum(std::span<const IqSample> samples, unsigned bits, std::array<std::complex<float>, N>& work,
              std::array<float, N>& out_db) noexcept {
    std::array<float, N> acc{};
    std::size_t blocks = 0;
    float window_gain = 0;
    for (std::size_t k = 0; k < N; ++k) {
        const float w = 0.5f - 0.5f * std::cos(2 * std::numbers::pi_v<float> * static_cast<float>(k) / N);
        window_gain += w;
    }
    for (std::size_t at = 0; at + N <= samples.size(); at += N, ++blocks) {
        for (std::size_t k = 0; k < N; ++k) {
            const float w = 0.5f - 0.5f * std::cos(2 * std::numbers::pi_v<float> * static_cast<float>(k) / N);
            work[k] = {w * samples[at + k].i, w * samples[at + k].q};
        }
        fft(work);
        for (std::size_t k = 0; k < N; ++k) {
            acc[k] += std::norm(work[k]);
        }
    }
    const float full = std::ldexp(1.0f, static_cast<int>(bits - 1)) * window_gain;  // a full-scale tone's bin
    for (std::size_t k = 0; k < N; ++k) {
        const float p = blocks == 0 ? 0 : acc[(k + N / 2) % N] / static_cast<float>(blocks);
        out_db[k] = p > 0 ? 10 * std::log10(p / (full * full)) : -200;
    }
}

}  // namespace rtos::wifi::iq
