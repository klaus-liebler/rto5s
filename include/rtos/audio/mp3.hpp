// SPDX-License-Identifier: MIT
//
// MP3 (MPEG-1/2/2.5 Layer III) decoding without heap, on minimp3 (third_party/minimp3, CC0):
//
//   rtos::audio::Mp3Stream stream{file};             // the whole file in memory, e.g. #embed
//   rtos::audio::Pcm pcm;
//   while (const auto f = stream.next(pcm)) {         // one frame per call
//       sink.write(f->channels, f->sample_rate_hz, f->samples(pcm));
//   }
//
// - The file is a span (a sound compiled into flash with #embed, a file read into RAM); the
//   stream keeps its position. Leading data (an ID3v2 tag) and garbage between frames are skipped.
// - The end: next() returns nullopt at the end of the file and also when the decoder cannot make
//   progress (minimp3 reports neither samples nor consumed bytes: the ESP-IDF predecessor,
//   AudioPlayer.hh, hung in that case once; tests Mp3.TruncatedLastFrameEnds, GarbageAndEmpty...).
// - Memory: the decoder state (`mp3dec_t`, 6.7 KB) is a member of Mp3Stream; the decoding of a
//   frame takes about 16 KB of STACK (minimp3's scratch: bit reservoir, granule and synthesis
//   buffers) - size the decoding thread's stack for it. PCM: interleaved int16, at most
//   max_samples_per_frame samples per channel.
// - Fixed build options (src/audio/mp3.cpp): Layer III only, no SIMD (the same results on every
//   target), MINIMP3_NONSTANDARD_BUT_LOGICAL (free-format streams with a constant frame size).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace rtos::audio {

/// Samples per channel of one Layer III frame (MPEG-1; MPEG-2/2.5: 576).
inline constexpr std::size_t max_samples_per_frame = 1152;
inline constexpr std::size_t max_channels = 2;

/// The PCM of one frame: interleaved (L, R, L, R ...), or mono.
using Pcm = std::array<std::int16_t, max_samples_per_frame * max_channels>;

struct Mp3Frame {
    std::size_t samples_per_channel = 0;
    std::uint8_t channels = 0;  ///< 1 or 2
    std::uint32_t sample_rate_hz = 0;
    std::uint16_t bitrate_kbps = 0;
    std::size_t frame_bytes = 0;  ///< bytes of the file this frame took (skipped data included)
    /// The decoded samples in `pcm` (samples_per_channel * channels values).
    [[nodiscard]] std::span<const std::int16_t> samples(const Pcm& pcm) const noexcept {
        return {pcm.data(), samples_per_channel * channels};
    }
    /// Playing time of the frame in microseconds.
    [[nodiscard]] std::uint32_t duration_us() const noexcept {
        return sample_rate_hz == 0 ? 0
                                   : static_cast<std::uint32_t>(samples_per_channel * 1'000'000ull / sample_rate_hz);
    }
};

/// minimp3's decoder state (mp3dec_t), opaque here: src/audio/mp3.cpp checks size and alignment.
struct alignas(4) Mp3DecoderState {
    std::array<std::byte, 6668> bytes;
};

class Mp3Stream {
public:
    Mp3Stream() noexcept { rewind(); }
    explicit Mp3Stream(std::span<const std::byte> file) noexcept : file_(file) { rewind(); }
    explicit Mp3Stream(std::span<const std::uint8_t> file) noexcept : Mp3Stream(std::as_bytes(file)) {}

    Mp3Stream(const Mp3Stream&) = delete;
    Mp3Stream& operator=(const Mp3Stream&) = delete;

    /// Starts over with `file`.
    void open(std::span<const std::byte> file) noexcept {
        file_ = file;
        rewind();
    }
    /// Back to the start of the file (the decoder state is reset: no bits of the old position).
    void rewind() noexcept;

    /// Decodes the next frame into `pcm`. nullopt: the end of the file, or no further frame can be
    /// decoded (truncated tail, no MP3 data at all).
    [[nodiscard]] std::optional<Mp3Frame> next(Pcm& pcm) noexcept;

    /// Bytes of the file consumed so far.
    [[nodiscard]] std::size_t position() const noexcept { return position_; }
    [[nodiscard]] bool finished() const noexcept { return finished_; }

private:
    std::span<const std::byte> file_{};
    std::size_t position_ = 0;
    bool finished_ = false;
    Mp3DecoderState state_{};
};

/// The first frame's format of a file and its total playing time, without keeping a stream
/// (decodes the whole file: for checks and tests, not for playback).
struct Mp3Summary {
    std::uint8_t channels = 0;
    std::uint32_t sample_rate_hz = 0;
    std::size_t frames = 0;
    std::size_t samples_per_channel = 0;
};
/// `pcm` is the scratch for the decoded frames.
[[nodiscard]] Mp3Summary summarize(std::span<const std::byte> file, Pcm& pcm) noexcept;

}  // namespace rtos::audio
