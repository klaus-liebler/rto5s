// SPDX-License-Identifier: MIT
//
// rtos::audio::Mp3Stream on minimp3 (third_party/minimp3/minimp3.h, CC0): the one translation
// unit that compiles the decoder (include/rtos/audio/mp3.hpp).
#include "rtos/audio/mp3.hpp"

#include <cstring>
#include <new>

#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#define MINIMP3_NONSTANDARD_BUT_LOGICAL
#define MINIMP3_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wuseless-cast"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wpedantic"
#include "minimp3.h"
#pragma GCC diagnostic pop

namespace rtos::audio {

static_assert(sizeof(mp3dec_t) == sizeof(Mp3DecoderState), "Mp3DecoderState must match minimp3's mp3dec_t");
static_assert(alignof(mp3dec_t) <= alignof(Mp3DecoderState));
static_assert(MINIMP3_MAX_SAMPLES_PER_FRAME == max_samples_per_frame * max_channels);

namespace {
mp3dec_t* decoder(Mp3DecoderState& s) noexcept {
    return std::launder(reinterpret_cast<mp3dec_t*>(s.bytes.data()));
}
}  // namespace

void Mp3Stream::rewind() noexcept {
    position_ = 0;
    finished_ = file_.empty();
    ::new (static_cast<void*>(state_.bytes.data())) mp3dec_t{};
    mp3dec_init(decoder(state_));
}

std::optional<Mp3Frame> Mp3Stream::next(Pcm& pcm) noexcept {
    // A frame that decodes to no samples but consumes bytes (the bit reservoir filling up at the
    // start, an ID3 tag, garbage) is skipped; nothing consumed means: no frame can follow.
    while (!finished_ && position_ < file_.size()) {
        mp3dec_frame_info_t info{};
        const auto* data = reinterpret_cast<const std::uint8_t*>(file_.data()) + position_;
        const std::size_t left = file_.size() - position_;
        const int samples = mp3dec_decode_frame(decoder(state_), data, static_cast<int>(left), pcm.data(), &info);
        if (info.frame_bytes <= 0) {
            break;
        }
        position_ += static_cast<std::size_t>(info.frame_bytes);
        if (samples > 0 && info.channels >= 1 && info.channels <= 2) {
            return Mp3Frame{.samples_per_channel = static_cast<std::size_t>(samples),
                            .channels = static_cast<std::uint8_t>(info.channels),
                            .sample_rate_hz = static_cast<std::uint32_t>(info.hz),
                            .bitrate_kbps = static_cast<std::uint16_t>(info.bitrate_kbps),
                            .frame_bytes = static_cast<std::size_t>(info.frame_bytes)};
        }
    }
    finished_ = true;
    return std::nullopt;
}

Mp3Summary summarize(std::span<const std::byte> file, Pcm& pcm) noexcept {
    Mp3Summary s;
    Mp3Stream stream{file};
    while (const auto f = stream.next(pcm)) {
        if (s.frames == 0) {
            s.channels = f->channels;
            s.sample_rate_hz = f->sample_rate_hz;
        }
        ++s.frames;
        s.samples_per_channel += f->samples_per_channel;
    }
    return s;
}

}  // namespace rtos::audio
