// SPDX-License-Identifier: MIT
//
// stdout and stderr into the log journal: printf, puts, putchar and everything else that writes
// to file descriptor 1 or 2 ends up as log records, so existing code prints without changes.
//
//   printf("adc %d\n", raw);       -> INF stdout  adc 1234
//   fprintf(stderr, "oops\n");     -> WRN stderr  oops
//
// Text is collected into lines; a '\n' ends a record, so printf("a"); printf("b\n") gives one
// record "ab". A line longer than log::max_line is cut into several records. Records carry the
// level Info (stdout) or Warn (stderr) and the file name "stdout"/"stderr"; the level filter
// applies (log::set_level(Level::Warn) silences stdout). Without a sink (log::set_sink) the
// text is dropped, as before.
//
// Thread and interrupt safety without a lock: one context owns the line buffer at a time. A
// second context that writes meanwhile (another thread, a kernel-aware ISR) does not wait: its
// text goes out at once, one record per line, without joining a pending partial line.
//
// The target hooks (printf, vprintf, puts, putchar, _write) are in stdio_retarget.hpp, which
// each port's start-up includes once. This header is the logic, testable on the host.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <string_view>

#include "rtos/log/log.hpp"

namespace rtos::log::stdio {

namespace detail {
inline std::array<char, max_line> g_line{};
inline std::size_t g_used = 0;
inline int g_fd = 1;
inline std::atomic_flag g_busy{};

[[nodiscard]] inline Level level_of(int fd) noexcept { return fd == 2 ? Level::Warn : Level::Info; }
[[nodiscard]] inline const char* name_of(int fd) noexcept { return fd == 2 ? "stderr" : "stdout"; }

inline void emit(int fd, std::string_view text) noexcept {
    const Level level = level_of(fd);
    if (enabled(level)) {
        append(level, name_of(fd), 0, text);
    }
}

inline void flush_line() noexcept {
    emit(g_fd, {g_line.data(), g_used});
    g_used = 0;
}

/// Another context owns the line buffer: every complete or partial line is a record of its own.
inline void write_direct(int fd, std::string_view text) noexcept {
    while (!text.empty()) {
        std::size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, std::min(end, g_line.size()));
        if (line.size() < end) {
            end = line.size() - 1;  // cut: the rest follows as the next record
        }
        emit(fd, line);
        text.remove_prefix(std::min(end + 1, text.size()));
    }
}
}  // namespace detail

/// What a write to file descriptor `fd` (1: stdout, 2: stderr) does with `text`.
inline void write(int fd, std::string_view text) noexcept {
    using namespace detail;
    if (g_busy.test_and_set(std::memory_order_acquire)) {
        write_direct(fd, text);
        return;
    }
    if (g_used != 0 && fd != g_fd) {
        flush_line();  // stdout and stderr do not share a line
    }
    g_fd = fd;
    for (const char c : text) {
        if (c == '\n') {
            flush_line();
        } else {
            g_line[g_used++] = c;
            if (g_used == g_line.size()) {
                flush_line();
            }
        }
    }
    g_busy.clear(std::memory_order_release);
}

/// Sends a pending partial line (text without a final '\n') as a record.
inline void flush() noexcept {
    using namespace detail;
    if (g_busy.test_and_set(std::memory_order_acquire)) {
        return;
    }
    if (g_used != 0) {
        flush_line();
    }
    g_busy.clear(std::memory_order_release);
}

}  // namespace rtos::log::stdio
