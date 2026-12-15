// SPDX-License-Identifier: MIT
//
// rtos::audio: MP3 decoding on minimp3 (mp3.hpp) and the player (player.hpp).
// audio/ok.mp3: a spoken "OK" (MPEG-2 Layer III, 24 kHz, mono, 64 kb/s, 12288 bytes), from Klaus's
// ESP-IDF audio component (espidf-components/audio/speech_de).
#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "rtos/audio/mp3.hpp"
#include "rtos/audio/player.hpp"
#include "rtos/audio/rtttl.hpp"

namespace {

constexpr unsigned char ok_mp3[] = {
#embed "ok.mp3"
};

std::span<const std::byte> ok() { return std::as_bytes(std::span(ok_mp3)); }

using namespace rtos::audio;

TEST(Mp3, DecodesAFile) {
    static Pcm pcm;
    const Mp3Summary s = summarize(ok(), pcm);
    EXPECT_EQ(s.channels, 1);
    EXPECT_EQ(s.sample_rate_hz, 24000u);
    // 12288 bytes of 192-byte frames (72 * 64 kb/s / 24 kHz): 64 frames of 576 samples; the decoder
    // gives no samples for frames whose bit reservoir is not filled yet
    EXPECT_GE(s.frames, 62u);
    EXPECT_LE(s.frames, 64u);
    EXPECT_EQ(s.samples_per_channel, s.frames * 576);
}

TEST(Mp3, SamplesAreSpeechNotSilence) {
    static Pcm pcm;
    Mp3Stream stream{ok()};
    double energy = 0;
    std::size_t n = 0;
    std::int16_t peak = 0;
    while (const auto f = stream.next(pcm)) {
        EXPECT_EQ(f->frame_bytes, 192u);
        EXPECT_EQ(f->bitrate_kbps, 64);
        EXPECT_EQ(f->duration_us(), 24000u);
        for (const std::int16_t v : f->samples(pcm)) {
            energy += static_cast<double>(v) * v;
            peak = std::max<std::int16_t>(peak, static_cast<std::int16_t>(std::abs(v)));
            ++n;
        }
    }
    EXPECT_TRUE(stream.finished());
    EXPECT_EQ(stream.position(), sizeof ok_mp3);
    const double rms = std::sqrt(energy / static_cast<double>(n));
    EXPECT_GT(rms, 300.0);
    EXPECT_GT(peak, 4000);
}

// A file whose last frame is cut off ends after the last whole frame, wherever the cut is (the
// ESP-IDF predecessor hung in such a case: its loop did not stop on "no samples, no bytes").
TEST(Mp3, TruncatedLastFrameEnds) {
    static Pcm pcm;
    for (std::size_t cut = sizeof ok_mp3 - 2 * 192; cut <= sizeof ok_mp3; cut += 7) {
        Mp3Stream stream{ok().first(cut)};
        std::size_t frames = 0;
        while (stream.next(pcm)) {
            ASSERT_LT(++frames, 100u) << "cut at " << cut;
        }
        EXPECT_TRUE(stream.finished());
        EXPECT_LE(stream.position(), cut);
        EXPECT_GE(frames, 60u);
    }
}

TEST(Mp3, GarbageAndEmptyInputEnd) {
    static Pcm pcm;
    std::vector<std::byte> junk(4000, std::byte{0x5A});
    Mp3Stream a{std::span<const std::byte>(junk)};
    EXPECT_FALSE(a.next(pcm));
    Mp3Stream b{std::span<const std::byte>{}};
    EXPECT_FALSE(b.next(pcm));
    // leading garbage (an unknown tag) before the frames is skipped
    std::vector<std::byte> prefixed(300, std::byte{0});
    prefixed.insert(prefixed.end(), ok().begin(), ok().end());
    EXPECT_EQ(summarize(prefixed, pcm).sample_rate_hz, 24000u);
}

TEST(Mp3, RewindDecodesTheSameSamples) {
    static Pcm a, b;
    Mp3Stream s{ok()};
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(s.next(a));
    }
    s.rewind();
    Mp3Stream t{ok()};
    for (int i = 0; i < 5; ++i) {
        const auto fa = s.next(a);
        const auto fb = t.next(b);
        ASSERT_TRUE(fa && fb);
        EXPECT_TRUE(std::ranges::equal(fa->samples(a), fb->samples(b)));
    }
}

struct FakeSink {
    std::vector<std::int16_t> written;
    std::uint8_t channels = 0;
    std::uint32_t rate = 0;
    bool on = false;
    int power_changes = 0;
    bool write(std::uint8_t ch, std::uint32_t hz, std::span<const std::int16_t> pcm) noexcept {
        channels = ch;
        rate = hz;
        written.insert(written.end(), pcm.begin(), pcm.end());
        return true;
    }
    void power(bool p) noexcept {
        power_changes += p != on;
        on = p;
    }
};
static_assert(AudioSink<FakeSink> && !VolumeSink<FakeSink>);

struct VolumeFakeSink : FakeSink {
    std::uint8_t volume = 0;
    void set_volume(std::uint8_t v) noexcept { volume = v; }
};
static_assert(VolumeSink<VolumeFakeSink>);

TEST(AudioPlayer, PlaysAnMp3ToTheEndAndSwitchesThePowerOff) {
    static FakeSink sink;
    static Player<FakeSink> player{sink};
    EXPECT_FALSE(player.step());
    player.play_mp3(ok(), 255);
    EXPECT_TRUE(player.busy());
    int steps = 0;
    while (player.step()) {
        ASSERT_LT(++steps, 100);
        EXPECT_TRUE(sink.on);
    }
    EXPECT_FALSE(player.busy());
    EXPECT_FALSE(sink.on);
    EXPECT_EQ(sink.channels, 1);
    EXPECT_EQ(sink.rate, 24000u);
    static Pcm pcm;
    EXPECT_EQ(sink.written.size(), summarize(ok(), pcm).samples_per_channel);
}

TEST(AudioPlayer, VolumeScalesOrGoesToTheSink) {
    static FakeSink full, half;
    static Player<FakeSink> a{full}, b{half};
    a.play_mp3(ok(), 255);
    b.play_mp3(ok(), 0);
    while (a.step() | b.step()) {
    }
    ASSERT_EQ(full.written.size(), half.written.size());
    EXPECT_TRUE(std::ranges::all_of(half.written, [](std::int16_t v) { return v == 0; }));  // 0 = mute
    static VolumeFakeSink codec;
    static Player<VolumeFakeSink> c{codec};
    c.play_mp3(ok(), 77);
    while (c.step()) {
    }
    EXPECT_EQ(codec.volume, 77);
    EXPECT_EQ(codec.written, full.written);  // the codec scales, not the player
}

TEST(AudioPlayer, NewOrderCancelsOrWaits) {
    static FakeSink sink;
    static Player<FakeSink> player{sink};
    std::vector<std::int16_t> tone(480 * 2, 1000);
    const auto pcm = std::as_bytes(std::span(tone));
    player.play_mp3(ok(), 255);
    ASSERT_TRUE(player.step());
    player.play_pcm(pcm, 48000, 2, 255, /*cancel_previous=*/false);  // waits for the MP3's end
    ASSERT_TRUE(player.step());
    EXPECT_EQ(sink.rate, 24000u);
    while (sink.rate == 24000u && player.step()) {
    }
    EXPECT_EQ(sink.rate, 48000u);
    EXPECT_EQ(sink.channels, 2);
    player.play_mp3(ok(), 255);  // cancels at once
    ASSERT_TRUE(player.step());
    EXPECT_EQ(sink.rate, 24000u);
    player.stop();
    EXPECT_FALSE(player.step());
    EXPECT_FALSE(sink.on);
}

TEST(AudioPlayer, ScaleIsLinearAndMutes) {
    std::array<std::int16_t, 4> s{32767, -32768, 100, -100};
    scale(s, 255);
    EXPECT_EQ(s[0], 32767);
    scale(s, 128);
    EXPECT_EQ(s[0], 16447);
    EXPECT_EQ(s[1], -16448);
    scale(s, 0);
    EXPECT_TRUE(std::ranges::all_of(s, [](std::int16_t v) { return v == 0; }));
}

// RTTTL parsed by the compiler: defaults, durations, dots (before and after the octave), sharps, pauses.
constexpr auto jingle = rtttl::melody<"Jingle:d=8,o=5,b=120:c,e.,4g#6,p,2h,16c.6">;
static_assert(jingle.size() == 6);
static_assert(rtttl::name<"Jingle:d=8,o=5,b=120:c"> == "Jingle");
// b = 120: a whole note is 2000 ms
static_assert(jingle[0] == Note{523, 250});           // c5, eighth
static_assert(jingle[1] == Note{659, 375});           // e5 dotted
static_assert(jingle[2] == Note{1661, 500});          // g#6 quarter
static_assert(jingle[3] == Note{0, 250});             // pause
static_assert(jingle[4] == Note{988, 1000});          // h = b5, half
static_assert(jingle[5] == Note{1047, 187});          // c6 sixteenth dotted (dot after the octave)
// the defaults without d/o/b: d=4, o=6, b=63
static_assert(rtttl::melody<"x::a">[0] == Note{1760, 952});

struct FakeTone {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> log;  // (time, hz), hz 0: silence
    std::uint32_t now = 0;
    void tone(std::uint32_t hz) { log.emplace_back(now, hz); }
    void silence() { log.emplace_back(now, 0); }
};
static_assert(ToneOutput<FakeTone>);

TEST(Rtttl, PlayerTimesNotesWithAGap) {
    constexpr auto m = rtttl::melody<"t:d=4,o=5,b=60:c,c,p,d">;  // quarter = 1000 ms
    FakeTone out;
    MelodyPlayer<FakeTone, 10> player{out};
    player.play(m);
    for (out.now = 0; out.now < 5'000 && player.playing(); ++out.now) player.poll(out.now);
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> expect{
        {0, 523}, {990, 0}, {1'000, 523}, {1'990, 0}, {2'000, 0}, {3'000, 587}, {3'990, 0}, {4'000, 0}};
    EXPECT_EQ(out.log, expect);
    EXPECT_FALSE(player.playing());
}

}  // namespace
