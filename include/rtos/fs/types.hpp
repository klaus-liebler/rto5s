// SPDX-License-Identifier: EUPL-1.2
//
// What every rtos::fs file system shares: open modes, directory entries, time stamps, the clock a
// file system takes its time from, and the FileSystem concept the application is written against.
#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

#include "rtos/fs/error.hpp"
#include "rtos/fs/path.hpp"

namespace rtos::fs {

/// How a file is opened; combine with |. One of read and write is needed; create, truncate and
/// append need write.
enum class OpenMode : std::uint8_t {
    read = 1,
    write = 2,
    create = 4,     ///< create the file if it does not exist
    truncate = 8,   ///< cut an existing file to 0 bytes
    append = 16,    ///< every write goes to the end
    exclusive = 32, ///< with create: fail with Exists if the file exists
};
[[nodiscard]] constexpr OpenMode operator|(OpenMode a, OpenMode b) noexcept {
    return static_cast<OpenMode>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}
[[nodiscard]] constexpr bool has(OpenMode set, OpenMode flag) noexcept {
    return (static_cast<std::uint8_t>(set) & static_cast<std::uint8_t>(flag)) != 0;
}
/// write | create | truncate: a new file, or an existing one emptied.
inline constexpr OpenMode replace = OpenMode::write | OpenMode::create | OpenMode::truncate;

/// The element types a file reads into and writes from.
template <class T>
concept ByteLike = std::same_as<std::remove_const_t<T>, std::byte> || std::same_as<std::remove_const_t<T>, char> ||
                   std::same_as<std::remove_const_t<T>, unsigned char>;

/// A calendar time (UTC or local, as the clock delivers it).
struct DateTime {
    std::uint16_t year = 1980;
    std::uint8_t month = 1;
    std::uint8_t day = 1;
    std::uint8_t hour = 0;
    std::uint8_t minute = 0;
    std::uint8_t second = 0;
    friend constexpr bool operator==(const DateTime&, const DateTime&) noexcept = default;
};

/// Where a file system takes the time of its time stamps from: `static DateTime now() noexcept`.
template <class C>
concept Clock = requires {
    { C::now() } noexcept -> std::same_as<DateTime>;
};
/// No clock: every time stamp is 1980-01-01 00:00:00 (FAT's epoch).
struct NoClock {
    static constexpr DateTime now() noexcept { return {}; }
};

/// UTC calendar time of `seconds` since 1970-01-01 (proleptic Gregorian, H. Hinnant's civil_from_days).
[[nodiscard]] constexpr DateTime from_unix_seconds(std::uint64_t seconds) noexcept {
    const std::int64_t days = static_cast<std::int64_t>(seconds / 86'400) + 719'468;
    const std::uint32_t in_day = static_cast<std::uint32_t>(seconds % 86'400);
    const std::int64_t era = days / 146'097;
    const auto doe = static_cast<std::uint32_t>(days - era * 146'097);
    const std::uint32_t yoe = (doe - doe / 1460 + doe / 36'524 - doe / 146'096) / 365;
    const std::uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::uint32_t mp = (5 * doy + 2) / 153;
    const std::uint32_t month = mp < 10 ? mp + 3 : mp - 9;
    const std::int64_t year = static_cast<std::int64_t>(yoe) + era * 400 + (month <= 2 ? 1 : 0);
    return {.year = static_cast<std::uint16_t>(year),
            .month = static_cast<std::uint8_t>(month),
            .day = static_cast<std::uint8_t>(doy - (153 * mp + 2) / 5 + 1),
            .hour = static_cast<std::uint8_t>(in_day / 3600),
            .minute = static_cast<std::uint8_t>(in_day / 60 % 60),
            .second = static_cast<std::uint8_t>(in_day % 60)};
}

/// The longest entry name in UTF-8 bytes (a longer long name is reported by its short name).
inline constexpr std::size_t max_entry_name = max_path;

/// A file or directory as a directory lists it.
struct Entry {
    std::uint32_t size = 0;
    DateTime modified{};
    bool directory = false;
    bool read_only = false;
    bool hidden = false;
    bool system = false;

    [[nodiscard]] constexpr std::string_view name() const noexcept { return {name_.data(), name_size_}; }
    constexpr void set_name(std::string_view n) noexcept {
        name_size_ = static_cast<std::uint16_t>(std::min(n.size(), max_entry_name));
        std::copy_n(n.data(), name_size_, name_.data());
        name_[name_size_] = '\0';
    }
    /// NUL-terminated (logs).
    [[nodiscard]] constexpr const char* c_name() const noexcept { return name_.data(); }

private:
    std::array<char, max_entry_name + 1> name_{};
    std::uint16_t name_size_ = 0;
};

/// Capacity and free space in bytes.
struct SpaceInfo {
    std::uint64_t capacity = 0;
    std::uint64_t free = 0;
};

/// What the application uses of a file system. File: read, write, seek, truncate, sync, close
/// (closes on destruction too), size, position. Directory: next() until std::nullopt ("." and ".."
/// are not listed).
template <class F>
concept FileSystem = requires(F& fs, const Path& path, OpenMode mode) {
    typename F::File;
    typename F::Directory;
    { fs.open(path, mode) } noexcept -> std::same_as<Result<typename F::File>>;
    { fs.open_directory(path) } noexcept -> std::same_as<Result<typename F::Directory>>;
    { fs.create_directory(path) } noexcept -> std::same_as<Result<>>;
    { fs.remove(path) } noexcept -> std::same_as<Result<>>;
    { fs.rename(path, path) } noexcept -> std::same_as<Result<>>;
    { fs.status(path) } noexcept -> std::same_as<Result<Entry>>;
    { fs.space() } noexcept -> std::same_as<Result<SpaceInfo>>;
    { fs.sync() } noexcept -> std::same_as<Result<>>;
};

}  // namespace rtos::fs
