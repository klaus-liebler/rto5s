// SPDX-License-Identifier: EUPL-1.2
//
// A fixed-size text buffer for what the UI shows (labels, values with units), without printf and heap:
//   Text<24> t;  t << "U " << fixed(12345, 3) << " V";   // "U 12.345 V"
// Overlong text is cut at a whole UTF-8 sequence.
#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace rtos::ui {

/// An integer shown with `decimals` places: fixed(-1234, 2) -> "-12.34".
struct Fixed {
    std::int64_t value;
    std::uint8_t decimals;
};
[[nodiscard]] constexpr Fixed fixed(std::int64_t value, std::uint8_t decimals) noexcept { return {value, decimals}; }

template <std::size_t N>
class Text {
public:
    constexpr Text() noexcept = default;
    constexpr Text(std::string_view s) noexcept { *this << s; }  // NOLINT: implicit on purpose

    constexpr Text& operator<<(std::string_view s) noexcept {
        std::size_t n = std::min(s.size(), N - size_);
        if (n < s.size()) {
            while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) {
                --n;  // do not split a UTF-8 sequence
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            buf_[size_ + i] = s[i];
        }
        size_ += n;
        return *this;
    }
    constexpr Text& operator<<(const char* s) noexcept { return *this << std::string_view{s}; }
    constexpr Text& operator<<(char c) noexcept { return *this << std::string_view{&c, 1}; }

    template <std::integral I>
        requires(!std::same_as<I, char> && !std::same_as<I, bool>)
    constexpr Text& operator<<(I v) noexcept {
        std::array<char, 24> d{};
        const auto r = std::to_chars(d.data(), d.data() + d.size(), v);
        return *this << std::string_view{d.data(), static_cast<std::size_t>(r.ptr - d.data())};
    }

    constexpr Text& operator<<(Fixed f) noexcept {
        std::int64_t scale = 1;
        for (int i = 0; i < f.decimals; ++i) {
            scale *= 10;
        }
        const bool neg = f.value < 0;
        const std::uint64_t mag = neg ? 0 - static_cast<std::uint64_t>(f.value) : static_cast<std::uint64_t>(f.value);
        if (neg) {
            *this << '-';
        }
        *this << mag / static_cast<std::uint64_t>(scale);
        if (f.decimals > 0) {
            *this << '.';
            std::uint64_t frac = mag % static_cast<std::uint64_t>(scale);
            for (std::int64_t s = scale / 10; s > 0; s /= 10) {
                *this << static_cast<char>('0' + frac / static_cast<std::uint64_t>(s));
                frac %= static_cast<std::uint64_t>(s);
            }
        }
        return *this;
    }

    constexpr void clear() noexcept { size_ = 0; }
    [[nodiscard]] constexpr std::string_view view() const noexcept { return {buf_.data(), size_}; }
    constexpr operator std::string_view() const noexcept { return view(); }  // NOLINT

private:
    std::array<char, N> buf_{};
    std::size_t size_ = 0;
};

/// The text a menu line or a tile line shows.
using Line = Text<40>;

}  // namespace rtos::ui
