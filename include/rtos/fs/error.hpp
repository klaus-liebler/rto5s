// SPDX-License-Identifier: EUPL-1.2
//
// Errors of the file systems (rtos::fs): every operation returns Result<T> = std::expected<T, Error>.
//
//   if (auto f = fs.open("/LOG.TXT", OpenMode::read); f) { ... } else { log(describe(f.error())); }
#pragma once

#include <cstdint>
#include <expected>
#include <string_view>

namespace rtos::fs {

enum class Error : std::uint8_t {
    NotFound,         ///< no such file or directory (or a path component is missing)
    Exists,           ///< the name is taken
    NotEmpty,         ///< a directory to remove still has entries
    NotADirectory,    ///< a path component, or the target of open_directory(), is a file
    IsADirectory,     ///< open() of a directory, or a file operation on one
    NoSpace,          ///< no free cluster, or a full fixed root directory
    TooManyOpen,      ///< every file slot is in use (FatConfig::max_open_files)
    Busy,             ///< the file is open (remove, rename, a second writer)
    ReadOnly,         ///< writing a file with the read-only attribute
    InvalidName,      ///< not a valid path or name (characters, length, not absolute)
    InvalidArgument,  ///< a mode, offset or option that makes no sense here
    NoMedia,          ///< the device has no medium (SD card pulled)
    Io,               ///< the device failed a transfer
    Corrupt,          ///< the on-disk structures are inconsistent
    Unsupported,      ///< a valid layout this implementation does not handle (e.g. 4 KB sectors)
    NotMounted,       ///< no file system mounted, or a handle from before an unmount
};

[[nodiscard]] constexpr std::string_view describe(Error e) noexcept {
    switch (e) {
        case Error::NotFound: return "not found";
        case Error::Exists: return "exists";
        case Error::NotEmpty: return "directory not empty";
        case Error::NotADirectory: return "not a directory";
        case Error::IsADirectory: return "is a directory";
        case Error::NoSpace: return "no space left";
        case Error::TooManyOpen: return "too many open files";
        case Error::Busy: return "file is open";
        case Error::ReadOnly: return "read-only";
        case Error::InvalidName: return "invalid name";
        case Error::InvalidArgument: return "invalid argument";
        case Error::NoMedia: return "no medium";
        case Error::Io: return "i/o error";
        case Error::Corrupt: return "file system corrupt";
        case Error::Unsupported: return "unsupported";
        case Error::NotMounted: return "not mounted";
    }
    return "?";
}

template <class T = void>
using Result = std::expected<T, Error>;

/// `return fail(Error::NotFound);`
[[nodiscard]] constexpr std::unexpected<Error> fail(Error e) noexcept { return std::unexpected(e); }

}  // namespace rtos::fs
