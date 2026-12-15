// SPDX-License-Identifier: MIT
//
// RTTTL ringtones (Nokia "Ring Tone Text Transfer Language"), parsed at compile time, and a
// melody player for a tone output (buzzer on a PWM, ...).
//
//   constexpr auto jingle = rtos::audio::rtttl::melody<"Jingle:d=8,o=5,b=140:c,e,g,c6,4p,g,2c6">;
//   struct Buzzer { void tone(std::uint32_t hz); void silence(); };   // ToneOutput
//   rtos::audio::MelodyPlayer<Buzzer> player{buzzer};
//   player.play(jingle);   loop: player.poll(now_ms);
//
// Format: name:d=<default duration>,o=<default octave>,b=<beats per minute>:notes. A note is
// [duration]note[#][.][octave][.], note one of c d e f g a b (h = b) or p (pause); duration
// 1, 2, 4, 8, 16, 32 (fraction of a whole note), a dot makes it 1.5 times as long. Defaults:
// d=4, o=6, b=63. A whole note lasts 4 beats.
//
// Taken over from espidf-components/ringtones (Klaus, MIT): there a TypeScript build step
// turned the files into C arrays; here the C++ compiler does it (consteval, errors at compile
// time), and frequencies are integral Hz from equal temperament (A4 = 440 Hz). Between notes
// the player leaves a short gap so that repeated notes are heard as two.
#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/time.hpp"

namespace rtos::audio {

struct Note {
    std::uint16_t hz = 0;           ///< 0: pause
    std::uint16_t duration_ms = 0;
    constexpr bool operator==(const Note&) const = default;
};

namespace rtttl {

/// A string literal as a template argument.
template <std::size_t N>
struct Text {
    char chars[N]{};
    consteval Text(const char (&s)[N]) noexcept { std::copy_n(s, N, chars); }
    [[nodiscard]] constexpr std::string_view view() const noexcept { return {chars, N - 1}; }
};

/// Equal temperament from A4 = 440 Hz, rounded: semitone 0 = C4.
[[nodiscard]] consteval std::uint16_t frequency(int semitone_from_c4) {
    // 2^(n/12) for n = 0..11, × 1e6
    constexpr std::array<std::uint64_t, 12> ratio{1'000'000, 1'059'463, 1'122'462, 1'189'207, 1'259'921, 1'334'840,
                                                  1'414'214, 1'498'307, 1'587'401, 1'681'793, 1'781'797, 1'887'749};
    const int n = semitone_from_c4 - 9;  // from A4
    int octave = n >= 0 ? n / 12 : -((-n + 11) / 12);
    const int step = n - octave * 12;
    std::uint64_t milli_hz = 440'000 * ratio[static_cast<std::size_t>(step)] / 1'000'000;
    for (; octave > 0; --octave) {
        milli_hz *= 2;
    }
    for (; octave < 0; ++octave) {
        milli_hz /= 2;
    }
    return static_cast<std::uint16_t>((milli_hz + 500) / 1000);
}
static_assert(frequency(9) == 440 && frequency(0) == 262 && frequency(21) == 880 && frequency(12) == 523);

/// Not constexpr: reaching it during constant evaluation is the compile error, the message
/// shows in the diagnostic.
inline void invalid(const char* /*why*/) noexcept {}

struct Header {
    int duration = 4, octave = 6, bpm = 63;
    std::size_t notes_at = 0;
};

consteval int number(std::string_view s, std::size_t& i) {
    int v = 0;
    bool any = false;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (s[i++] - '0');
        any = true;
    }
    return any ? v : -1;
}

consteval void skip_spaces(std::string_view s, std::size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) {
        ++i;
    }
}

consteval bool valid_duration(int d) { return d == 1 || d == 2 || d == 4 || d == 8 || d == 16 || d == 32; }

consteval Header header(std::string_view s) {
    const std::size_t c1 = s.find(':');
    const std::size_t c2 = c1 == std::string_view::npos ? c1 : s.find(':', c1 + 1);
    if (c2 == std::string_view::npos) {
        invalid("RTTTL: expected name:defaults:notes");
    }
    Header h;
    std::size_t i = c1 + 1;
    while (i < c2) {
        skip_spaces(s, i);
        if (s[i] == ',') {
            ++i;
            continue;
        }
        const char key = s[i++];
        skip_spaces(s, i);
        if (i >= c2 || s[i++] != '=') {
            invalid("RTTTL: expected key=value in the defaults");
        }
        skip_spaces(s, i);
        const int v = number(s, i);
        switch (key) {
            case 'd':
                if (!valid_duration(v)) invalid("RTTTL: duration must be 1, 2, 4, 8, 16 or 32");
                h.duration = v;
                break;
            case 'o':
                if (v < 4 || v > 7) invalid("RTTTL: octave must be 4..7");
                h.octave = v;
                break;
            case 'b':
                if (v < 1 || v > 900) invalid("RTTTL: beats per minute must be 1..900");
                h.bpm = v;
                break;
            default:
                invalid("RTTTL: unknown default (d, o, b)");
        }
        skip_spaces(s, i);
    }
    h.notes_at = c2 + 1;
    return h;
}

consteval std::size_t count(std::string_view s) {
    const Header h = header(s);
    const std::string_view notes = s.substr(h.notes_at);
    if (notes.find_first_not_of(" \t\r\n,") == std::string_view::npos) {
        return 0;
    }
    return static_cast<std::size_t>(std::count(notes.begin(), notes.end(), ',')) + 1;
}

template <std::size_t N>
consteval std::array<Note, N> parse(std::string_view s) {
    const Header h = header(s);
    const int whole_ms = 4 * 60'000 / h.bpm;
    std::array<Note, N> out{};
    std::size_t i = h.notes_at;
    for (std::size_t n = 0; n < N; ++n) {
        skip_spaces(s, i);
        int duration = number(s, i);
        if (duration < 0) {
            duration = h.duration;
        } else if (!valid_duration(duration)) {
            invalid("RTTTL: note duration must be 1, 2, 4, 8, 16 or 32");
        }
        if (i >= s.size()) {
            invalid("RTTTL: note expected");
        }
        constexpr std::string_view names = "c d ef g a b";  // semitone of each letter
        const char letter = s[i] == 'h' ? 'b' : s[i];
        ++i;
        int semitone = -1;
        if (letter != 'p') {
            const std::size_t at = names.find(letter);
            if (at == std::string_view::npos || letter == ' ') {
                invalid("RTTTL: note must be c, d, e, f, g, a, b, h or p");
            }
            semitone = static_cast<int>(at);
            if (i < s.size() && s[i] == '#') {
                ++semitone;
                ++i;
            }
        }
        bool dotted = false;
        if (i < s.size() && s[i] == '.') {
            dotted = true;
            ++i;
        }
        int octave = number(s, i);
        if (octave < 0) {
            octave = h.octave;
        } else if (octave < 4 || octave > 7) {
            invalid("RTTTL: note octave must be 4..7");
        }
        if (i < s.size() && s[i] == '.') {  // the dot may also follow the octave
            dotted = true;
            ++i;
        }
        skip_spaces(s, i);
        if (n + 1 < N) {
            if (i >= s.size() || s[i] != ',') {
                invalid("RTTTL: ',' expected between notes");
            }
            ++i;
        } else if (i != s.size()) {
            invalid("RTTTL: text after the last note");
        }
        const int ms = whole_ms / duration * (dotted ? 3 : 2) / 2;
        out[n] = {.hz = semitone < 0 ? std::uint16_t{0} : frequency(semitone + (octave - 4) * 12),
                  .duration_ms = static_cast<std::uint16_t>(ms)};
    }
    return out;
}

/// The notes of an RTTTL text, as a constant array.
template <Text T>
inline constexpr auto melody = parse<count(T.view())>(T.view());

/// The ringtone's name (before the first ':').
template <Text T>
inline constexpr std::string_view name = T.view().substr(0, T.view().find(':'));

}  // namespace rtttl

/// A tone generator: a buzzer on a PWM output (square wave at `hz`), a DAC, ...
template <class T>
concept ToneOutput = requires(T& t, std::uint32_t hz) {
    t.tone(hz);
    t.silence();
};

/// Plays a melody without blocking: poll() from any loop with the current time.
template <ToneOutput Out, std::uint16_t GapMs = 10>
class MelodyPlayer {
public:
    constexpr explicit MelodyPlayer(Out& out) noexcept : out_(out) {}

    /// Start `notes` (must stay alive while it plays; rtttl::melody is a constant).
    void play(std::span<const Note> notes) noexcept {
        notes_ = notes;
        index_ = 0;
        sounding_ = false;
        started_ = false;
    }
    void stop() noexcept {
        notes_ = {};
        out_.silence();
    }
    [[nodiscard]] bool playing() const noexcept { return !notes_.empty(); }

    void poll(std::uint32_t now_ms) noexcept {
        if (notes_.empty()) {
            return;
        }
        if (started_ && !rtos::reached(now_ms, next_ms_)) {
            return;
        }
        if (!started_) {
            started_ = true;
            next_ms_ = now_ms;
        }
        if (sounding_) {  // the note's end: a short gap
            out_.silence();
            sounding_ = false;
            next_ms_ += GapMs;
            return;
        }
        if (index_ == notes_.size()) {
            stop();
            return;
        }
        const Note& n = notes_[index_++];
        const std::uint16_t gap = std::min<std::uint16_t>(GapMs, n.duration_ms);
        if (n.hz != 0) {
            out_.tone(n.hz);
            sounding_ = true;
            next_ms_ += n.duration_ms - gap;
        } else {
            out_.silence();
            next_ms_ += n.duration_ms;
        }
    }

private:
    Out& out_;
    std::span<const Note> notes_{};
    std::size_t index_ = 0;
    std::uint32_t next_ms_ = 0;
    bool sounding_ = false;
    bool started_ = false;
};

}  // namespace rtos::audio
