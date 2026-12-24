// SPDX-License-Identifier: MIT
//
// Target hooks that send stdout and stderr into the log journal (logic: stdio.hpp). Included
// exactly once per firmware image, by the port's start-up (port/cortex_m, port/esp32s3): the
// definitions below are not inline.
//
// printf, vprintf, puts and putchar replace the C library's: they format on the caller's stack
// (as RTOS_LOG_* does) and never touch the library's FILE buffers, whose allocation would need a
// heap. Everything else that reaches file descriptor 1 or 2 (fprintf(stdout/stderr), fputs,
// fwrite) arrives through the library at _write. newlib-nano prints no floating point (%f).
// All hooks are weak: code that needs its own defines a strong one (the ESP32-S3 Wi-Fi
// libraries' puts in port/esp32s3/wifi/src/stubs.cpp goes straight to the console). And "used":
// link-time optimisation does not see the calls from the C library and those the compiler makes late
// (printf("x\n") -> puts), and would drop the hook: an undefined _write, or the library's own puts
// (test: fcu_selftest_lto).
#pragma once

#include <sys/stat.h>
#include <sys/types.h>

#include <array>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <string_view>

#include "rtos/log/stdio.hpp"

extern "C" {

[[gnu::weak, gnu::used]] int vprintf(const char* format, std::va_list args) {
    [[indeterminate]] std::array<char, rtos::log::max_line> text;
    const int n = std::vsnprintf(text.data(), text.size(), format, args);
    if (n > 0) {
        rtos::log::stdio::write(1, {text.data(), std::min<std::size_t>(static_cast<std::size_t>(n), text.size() - 1)});
    }
    return n;
}

[[gnu::weak, gnu::used]] int printf(const char* format, ...) {
    std::va_list args;
    va_start(args, format);
    const int n = vprintf(format, args);
    va_end(args);
    return n;
}

[[gnu::weak, gnu::used]] int puts(const char* s) {
    const std::string_view text{s};
    rtos::log::stdio::write(1, text);
    rtos::log::stdio::write(1, "\n");
    return static_cast<int>(text.size()) + 1;
}

[[gnu::weak, gnu::used]] int putchar(int c) {
    const char ch = static_cast<char>(c);
    rtos::log::stdio::write(1, {&ch, 1});
    return static_cast<unsigned char>(ch);
}

/// newlib's system call for every other write to a file descriptor (nosys.specs' stub replaced).
[[gnu::weak, gnu::used]] int _write(int fd, const char* data, int length) {
    if (fd != 1 && fd != 2) {
        return -1;
    }
    if (length > 0) {
        rtos::log::stdio::write(fd, {data, static_cast<std::size_t>(length)});
    }
    return length;
}

// The rest of newlib's system calls that its FILE layer references (fprintf(stderr) pulls
// them in): there are no files behind the C library. Defined here instead of taking libnosys'
// stubs, which the ESP32-S3 toolchain does not link and which warn at every link on ARM.
[[gnu::weak, gnu::used]] int _close(int) {
    errno = EBADF;
    return -1;
}
[[gnu::weak, gnu::used]] int _fstat(int, struct stat*) {
    errno = ENOSYS;  // newlib then picks no buffer size of its own; the buffer allocation fails anyway
    return -1;
}
[[gnu::weak, gnu::used]] int _isatty(int fd) { return fd >= 0 && fd <= 2 ? 1 : 0; }
[[gnu::weak, gnu::used]] off_t _lseek(int, off_t, int) {
    errno = ESPIPE;
    return -1;
}
[[gnu::weak, gnu::used]] int _read(int, char*, int) {
    errno = ENOSYS;
    return -1;
}

}  // extern "C"
