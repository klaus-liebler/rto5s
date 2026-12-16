// SPDX-License-Identifier: MIT
//
// Playing sounds (MP3 from mp3.hpp, raw PCM) on an audio output, without heap. Successor of the
// ESP-IDF AudioPlayer (espidf-components/audio): the same orders (play an MP3, play PCM, stop; a
// new order either cancels the current sound or waits for its end) and the same volume semantics
// (0 = mute), but the output is a concept instead of a virtual class, and no queue: the
// application's audio thread calls step() and the orders are a mailbox of one entry.
//
//   struct I2sOut { ... };                       // satisfies rtos::audio::AudioSink
//   rtos::audio::Player<I2sOut> player{i2s};
//   player.play_mp3(sound, 200);                 // from any thread
//   for (;;) { player.step(); }                  // audio thread: blocks inside sink.write()
//
// - step() decodes `frames_per_step` frames and writes them to the sink; the sink blocks until the
//   samples are queued (I2S DMA), which paces the thread. With nothing to play, step() returns
//   false and the thread may sleep.
// - Mono sounds go to the sink as mono; the sink duplicates them if its output is stereo (the
//   predecessor's makeStereoFromMono lives in the sink, which knows its format).
// - Volume: the sink's own volume (a codec register) if it has set_volume(); otherwise the samples
//   are scaled (volume/255, 0 = mute).
// - Thread safety: play_*()/stop() publish one order through a Seqlock (sync/seqlock.hpp); the last
//   order wins, as with the predecessor's xQueueOverwrite. One thread gives orders (several: a
//   SpinLock around them), step() runs in one thread.
#pragma once

#include <algorithm>
#include <cstring>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/audio/mp3.hpp"
#include "rtos/sync/seqlock.hpp"

namespace rtos::audio {

/// An audio output: write() takes interleaved int16 samples (`channels` 1 or 2, the samples of all
/// channels), blocks until they are queued, and returns false on an error. power() switches an
/// amplifier on and off.
template <class S>
concept AudioSink = requires(S& s, std::uint8_t channels, std::uint32_t rate, std::span<const std::int16_t> pcm,
                             bool on) {
    { s.write(channels, rate, pcm) } noexcept -> std::same_as<bool>;
    { s.power(on) } noexcept;
};

/// Sinks with a volume of their own (a codec's register): 0 = mute, 255 = full scale.
template <class S>
concept VolumeSink = AudioSink<S> && requires(S& s, std::uint8_t v) {
    { s.set_volume(v) } noexcept;
};

/// Scales samples by volume/255 (0: silence), in place.
constexpr void scale(std::span<std::int16_t> pcm, std::uint8_t volume) noexcept {
    if (volume == 255) {
        return;
    }
    for (auto& s : pcm) {
        s = static_cast<std::int16_t>(static_cast<std::int32_t>(s) * volume / 255);
    }
}

enum class SoundType : std::uint8_t { silence, mp3, pcm };

/// An order (trivial: it goes through a Seqlock). SoundOrder{} is "silence" after the current sound.
struct SoundOrder {
    SoundType type;
    const std::byte* data;  ///< the sound (pointer and size: std::span is not trivial)
    std::size_t size;
    std::uint32_t pcm_rate_hz;  ///< PCM: sample rate (MP3: from the file)
    std::uint8_t pcm_channels;  ///< PCM: interleaved int16
    std::uint8_t volume;        ///< 0 = mute, 255 = full scale
    bool cancel_previous;       ///< false: starts after the current sound ended
};

template <AudioSink Sink, std::size_t frames_per_step = 2>
class Player {
public:
    explicit Player(Sink& sink) noexcept : sink_(sink) {}

    void play_mp3(std::span<const std::byte> file, std::uint8_t volume, bool cancel_previous = true) noexcept {
        order(SoundOrder{.type = file.empty() ? SoundType::silence : SoundType::mp3,
                         .data = file.data(),
                         .size = file.size(),
                         .pcm_rate_hz = 0,
                         .pcm_channels = 0,
                         .volume = volume,
                         .cancel_previous = cancel_previous});
    }
    void play_pcm(std::span<const std::byte> samples, std::uint32_t rate_hz, std::uint8_t channels,
                  std::uint8_t volume, bool cancel_previous = true) noexcept {
        order(SoundOrder{.type = SoundType::pcm,
                         .data = samples.data(),
                         .size = samples.size(),
                         .pcm_rate_hz = rate_hz,
                         .pcm_channels = channels,
                         .volume = volume,
                         .cancel_previous = cancel_previous});
    }
    void stop() noexcept {
        SoundOrder o{};
        o.cancel_previous = true;
        order(o);
    }

    /// True while a sound plays (or an order waits).
    [[nodiscard]] bool busy() const noexcept {
        return current_.type != SoundType::silence || slot_.version() != taken_;
    }

    /// Takes a new order and plays the next frames. False: nothing to play.
    bool step() noexcept {
        take_order();
        if (play()) {
            return true;
        }
        if (slot_.version() != taken_) {  // an order waited for this sound's end
            take_order();
            return current_.type != SoundType::silence;
        }
        return false;
    }

private:
    void order(const SoundOrder& o) noexcept { slot_.write(o); }

    bool play() noexcept {
        switch (current_.type) {
            case SoundType::mp3: return step_mp3();
            case SoundType::pcm: return step_pcm();
            case SoundType::silence: break;
        }
        return false;
    }

    void take_order() noexcept {
        const std::uint32_t version = slot_.version();
        if (version == taken_) {
            return;
        }
        const auto o = slot_.try_read();
        if (!o || slot_.version() != version) {
            return;  // a write in progress or a newer order: the next step takes it
        }
        if (current_.type != SoundType::silence && !o->cancel_previous) {
            return;  // waits for the end of the current sound
        }
        taken_ = version;
        start(*o);
    }

    void start(const SoundOrder& o) noexcept {
        current_ = o;
        offset_ = 0;
        if (o.type == SoundType::silence) {
            sink_.power(false);
            return;
        }
        if (o.type == SoundType::mp3) {
            stream_.open(std::span<const std::byte>(o.data, o.size));
        }
        if constexpr (VolumeSink<Sink>) {
            sink_.set_volume(o.volume);
        }
        sink_.power(true);
    }

    void finish() noexcept {
        current_ = SoundOrder{};
        if (slot_.version() == taken_) {
            sink_.power(false);
        }
    }

    void apply_volume(std::span<std::int16_t> pcm) noexcept {
        if constexpr (!VolumeSink<Sink>) {
            scale(pcm, current_.volume);
        }
    }

    bool step_mp3() noexcept {
        for (std::size_t i = 0; i < frames_per_step; ++i) {
            const auto f = stream_.next(pcm_);
            if (!f) {
                finish();
                return i != 0;
            }
            std::span<std::int16_t> s(pcm_.data(), f->samples_per_channel * f->channels);
            apply_volume(s);
            if (!sink_.write(f->channels, f->sample_rate_hz, s)) {
                finish();
                return false;
            }
        }
        return true;
    }

    bool step_pcm() noexcept {
        const std::size_t total = current_.size / sizeof(std::int16_t);
        if (offset_ >= total || current_.pcm_channels == 0) {
            finish();
            return false;
        }
        const std::size_t n = std::min(pcm_.size() - pcm_.size() % current_.pcm_channels, total - offset_);
        std::memcpy(pcm_.data(), current_.data + offset_ * sizeof(std::int16_t), n * sizeof(std::int16_t));
        offset_ += n;
        std::span<std::int16_t> s(pcm_.data(), n);
        apply_volume(s);
        if (!sink_.write(current_.pcm_channels, current_.pcm_rate_hz, s)) {
            finish();
            return false;
        }
        return true;
    }

    Sink& sink_;
    Seqlock<SoundOrder> slot_{};
    std::uint32_t taken_ = 0;  ///< slot_.version() of the order taken last
    SoundOrder current_{};
    std::size_t offset_ = 0;
    Mp3Stream stream_{};
    Pcm pcm_{};
};

}  // namespace rtos::audio
