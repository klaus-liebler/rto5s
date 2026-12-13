// SPDX-License-Identifier: EUPL-1.2
//
// Absolute, normalized paths of at most max_path bytes (UTF-8), for every rtos::fs file system.
//
//   fs.open("/PLC/project.fcuplc.json", OpenMode::read);    // a literal: checked at compile time
//   auto p = Path::parse(name_from_the_network);              // anything else: Result<Path>
//   auto q = Path("/MISSIONS").join("12.msn");                // Result<Path>
//
// Normalization: "//" and "." are dropped, ".." removes the previous name (never above "/"), a
// trailing "/" is dropped. A name is 1..255 UTF-16 code units of valid UTF-8 without control
// characters and without " * / : < > ? \ |, and does not end with a space or a dot (the rules of
// FAT's long names, which Windows enforces). There is no current directory: paths start with "/".
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string_view>

#include "rtos/fs/error.hpp"

namespace rtos::fs {

/// The longest normalized path in bytes: a longest name (max_name_units ASCII units) fits below "/".
inline constexpr std::size_t max_path = 260;
/// The longest name (one path component) in UTF-16 code units: FAT's long-name limit.
inline constexpr std::size_t max_name_units = 255;

namespace detail {

/// Not constexpr and never defined: a Path literal that fails the check calls it, which ends the
/// constant evaluation with an error naming this function.
void path_literal_is_invalid() noexcept;

/// The first c in s from rom, or npos. Workaround (CLAUDE.md): GCC 16.2 folds a constexpr
/// call with constant arguments that is not manifestly constant-evaluated (`auto r = f("/a/b")`)
/// with `__builtin_memchr` counting from the start of the literal instead of from the pointer it
/// was given - `std::string_view::find` on a `substr` of a literal returns a wrong index. Use
/// `std::string_view::find` again when the repro in CLAUDE.md prints 1.
[[nodiscard]] constexpr std::size_t find(std::string_view s, char c, std::size_t from = 0) noexcept {
    for (std::size_t i = from; i < s.size(); ++i) {
        if (s[i] == c) {
            return i;
        }
    }
    return std::string_view::npos;
}

}  // namespace detail

/// The next code point of `s` from `i` (advanced past it); -1 for invalid UTF-8 (overlong forms,
/// surrogates, beyond U+10FFFF, truncated sequences).
[[nodiscard]] constexpr std::int32_t next_code_point(std::string_view s, std::size_t& i) noexcept {
    const auto byte = [&](std::size_t k) { return static_cast<std::uint8_t>(s[k]); };
    const std::uint8_t b0 = byte(i);
    if (b0 < 0x80) {
        ++i;
        return b0;
    }
    std::size_t extra = 0;
    std::int32_t cp = 0;
    std::int32_t min = 0;
    if ((b0 & 0xE0) == 0xC0) {
        extra = 1;
        cp = b0 & 0x1F;
        min = 0x80;
    } else if ((b0 & 0xF0) == 0xE0) {
        extra = 2;
        cp = b0 & 0x0F;
        min = 0x800;
    } else if ((b0 & 0xF8) == 0xF0) {
        extra = 3;
        cp = b0 & 0x07;
        min = 0x10000;
    } else {
        ++i;
        return -1;
    }
    if (i + extra >= s.size()) {  // truncated
        i = s.size();
        return -1;
    }
    for (std::size_t k = 1; k <= extra; ++k) {
        const std::uint8_t b = byte(i + k);
        if ((b & 0xC0) != 0x80) {
            i += k;
            return -1;
        }
        cp = (cp << 6) | (b & 0x3F);
    }
    i += extra + 1;
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return -1;
    }
    return cp;
}

/// `name` is a valid file or directory name (see the header).
[[nodiscard]] constexpr bool valid_name(std::string_view name) noexcept {
    if (name.empty() || name == "." || name == ".." || name.back() == ' ' || name.back() == '.') {
        return false;
    }
    constexpr std::string_view forbidden = "\"*/:<>?\\|";
    std::size_t units = 0;
    for (std::size_t i = 0; i < name.size();) {
        const std::int32_t cp = next_code_point(name, i);
        if (cp < 0x20 || cp == 0x7F || (cp < 0x80 && detail::find(forbidden, static_cast<char>(cp)) != std::string_view::npos)) {
            return false;
        }
        units += cp >= 0x10000 ? 2 : 1;
    }
    return units <= max_name_units;
}

class Path {
public:
    /// "/"
    constexpr Path() noexcept { data_[0] = '/'; }

    /// A literal, checked at compile time: an invalid one does not compile.
    template <std::size_t N>
    consteval Path(const char (&literal)[N]) noexcept {
        const auto p = parse(std::string_view(literal, N - 1));
        if (!p) {
            detail::path_literal_is_invalid();
        }
        *this = *p;
    }

    /// Any absolute path; InvalidName if it is not one or too long.
    [[nodiscard]] static constexpr Result<Path> parse(std::string_view s) noexcept {
        if (s.empty() || s.front() != '/') {
            return fail(Error::InvalidName);
        }
        Path p;
        if (!p.append(s)) {
            return fail(Error::InvalidName);
        }
        return p;
    }

    /// This path with a relative path appended ("a", "a/b", "../c"); InvalidName if `relative`
    /// is absolute, invalid or the result too long.
    [[nodiscard]] constexpr Result<Path> join(std::string_view relative) const noexcept {
        if (!relative.empty() && relative.front() == '/') {
            return fail(Error::InvalidName);
        }
        Path p = *this;
        if (!p.append(relative)) {
            return fail(Error::InvalidName);
        }
        return p;
    }

    [[nodiscard]] constexpr std::string_view str() const noexcept { return {data_.data(), size_}; }
    /// NUL-terminated (logs).
    [[nodiscard]] constexpr const char* c_str() const noexcept { return data_.data(); }
    [[nodiscard]] constexpr bool is_root() const noexcept { return size_ == 1; }

    /// The last name; "" for "/".
    [[nodiscard]] constexpr std::string_view filename() const noexcept {
        const std::string_view s = str();
        return is_root() ? std::string_view{} : s.substr(s.rfind('/') + 1);
    }

    /// The directory that contains this path ("/" for "/" and for "/a").
    [[nodiscard]] constexpr Path parent() const noexcept {
        Path p = *this;
        if (!is_root()) {
            const std::size_t slash = str().rfind('/');
            p.size_ = static_cast<std::uint16_t>(slash == 0 ? 1 : slash);
            p.terminate();
        }
        return p;
    }

    /// The names from the root, in order: for (std::string_view name : path.components()).
    class Components {
    public:
        class iterator {
        public:
            using value_type = std::string_view;
            using difference_type = std::ptrdiff_t;
            constexpr iterator() noexcept = default;
            constexpr iterator(std::string_view rest) noexcept : rest_(rest) { take(); }
            constexpr std::string_view operator*() const noexcept { return current_; }
            constexpr iterator& operator++() noexcept {
                take();
                return *this;
            }
            constexpr iterator operator++(int) noexcept {
                iterator old = *this;
                take();
                return old;
            }
            constexpr bool operator==(const iterator& o) const noexcept {
                return current_.data() == o.current_.data() && current_.size() == o.current_.size();
            }

        private:
            constexpr void take() noexcept {
                if (rest_.empty()) {
                    current_ = {};
                    return;
                }
                rest_.remove_prefix(1);  // the '/'
                const std::size_t end = detail::find(rest_, '/');
                current_ = rest_.substr(0, end);
                rest_ = end == std::string_view::npos ? std::string_view{} : rest_.substr(end);
            }
            std::string_view rest_{};
            std::string_view current_{};
        };
        constexpr explicit Components(std::string_view path) noexcept : path_(path) {}
        constexpr iterator begin() const noexcept { return path_ == "/" ? iterator{} : iterator{path_}; }
        constexpr iterator end() const noexcept { return {}; }

    private:
        std::string_view path_;
    };
    [[nodiscard]] constexpr Components components() const noexcept { return Components{str()}; }

    friend constexpr bool operator==(const Path& a, const Path& b) noexcept { return a.str() == b.str(); }

private:
    /// Appends the names of `s` ("/"-separated, leading "/" allowed), normalizing.
    constexpr bool append(std::string_view s) noexcept {
        while (!s.empty()) {
            const std::size_t end = detail::find(s, '/');
            const std::string_view name = s.substr(0, end);
            s = end == std::string_view::npos ? std::string_view{} : s.substr(end + 1);
            if (name.empty() || name == ".") {
                continue;
            }
            if (name == "..") {
                if (is_root()) {
                    return false;
                }
                *this = parent();
                continue;
            }
            if (!valid_name(name)) {
                return false;
            }
            const std::size_t at = is_root() ? 1 : size_ + 1u;
            if (at + name.size() > max_path) {
                return false;
            }
            if (!is_root()) {
                data_[size_] = '/';
            }
            for (std::size_t k = 0; k < name.size(); ++k) {
                data_[at + k] = name[k];
            }
            size_ = static_cast<std::uint16_t>(at + name.size());
            terminate();
        }
        return true;
    }
    constexpr void terminate() noexcept { data_[size_] = '\0'; }

    std::array<char, max_path + 1> data_{};
    std::uint16_t size_ = 1;
};

}  // namespace rtos::fs
