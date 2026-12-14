// SPDX-License-Identifier: MIT
//
// Interactive command console: keystrokes in, the bytes a terminal shows out - echo, line editing,
// the command's output, the prompt. Independent of the transport: a CDC-ACM serial port, an SSH
// session or a UART pump bytes through it the same way.
//
//   rtos::terminal::Console<> console{&run_command, nullptr, "esp32s3> "};
//   console.start("rto5s console - try help");            // banner and prompt
//   n = console.input(keys);                              // consumes up to and including one Enter
//   transport.write(console.pending()); console.consumed(sent);
//
// Keys: printable ASCII is echoed and added to the line (at most MaxLine characters, more are
// dropped with a bell); Backspace/DEL erase the last character; CR, LF or CR LF end the line; Ctrl-C
// drops the line; Ctrl-D on an empty line and the command `exit` end the session (closed()).
// ESC sequences (cursor keys) are skipped. Output lines end with CR LF.
//
// input() stops after a command ran, so that its output is out before the next keys are echoed:
// the caller keeps the rest of its keys and calls again once pending() is empty (or right away:
// input() takes nothing while output is pending).
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/terminal/terminal.hpp"

namespace rtos::terminal {

template <std::size_t MaxLine = 80, std::size_t OutCapacity = 1024>
class Console {
public:
    using Out = Output<OutCapacity>;
    /// Runs one command line (never empty) into `out`.
    using Run = void (*)(std::string_view line, Out& out, void* context);

    Console(Run run, void* context, std::string_view prompt) noexcept : run_(run), context_(context), prompt_(prompt) {
        contract_assert(prompt.size() <= max_prompt);
    }

    void set_prompt(std::string_view prompt) noexcept {
        contract_assert(prompt.size() <= max_prompt);
        prompt_ = prompt;
    }

    /// Begin a session: `banner` (may be empty) and the prompt.
    void start(std::string_view banner = {}) noexcept {
        size_ = sent_ = length_ = 0;
        closed_ = false;
        last_cr_ = false;
        escape_ = 0;
        if (!banner.empty()) {
            put_text(banner);
            put("\r\n");
        }
        put(prompt_);
    }

    /// Process keys; returns how many were taken (all of them, unless a command ran or output is
    /// still pending).
    std::size_t input(std::span<const std::byte> keys) noexcept {
        std::size_t taken = 0;
        while (taken < keys.size() && !closed_) {
            if (sent_ == size_) {
                size_ = sent_ = 0;
            }
            if (out_.size() - size_ < worst_case) {
                break;  // the terminal has not taken enough yet
            }
            if (key(std::to_integer<char>(keys[taken++]))) {
                break;  // a command ran
            }
        }
        return taken;
    }

    /// Bytes for the terminal, not yet taken.
    [[nodiscard]] std::span<const char> pending() const noexcept { return std::span(out_).subspan(sent_, size_ - sent_); }
    void consumed(std::size_t n) noexcept { sent_ = std::min(size_, sent_ + n); }

    /// The session ended (Ctrl-D, exit): the transport closes it after pending() is out.
    [[nodiscard]] bool closed() const noexcept { return closed_; }
    [[nodiscard]] std::string_view line() const noexcept { return {line_.data(), length_}; }

private:
    static constexpr std::size_t max_prompt = 32;
    /// The worst case of one key: a command's output with every LF doubled, line ends, the prompt.
    static constexpr std::size_t worst_case = 2 * OutCapacity + max_prompt + 16;
    static constexpr std::size_t buffer_size = worst_case + 2 * MaxLine;

    bool key(char k) noexcept {
        const bool after_cr = last_cr_;
        last_cr_ = k == '\r';
        if (escape_ != 0) {  // ESC [ ... final byte (0x40..0x7E), or ESC x
            if (escape_ == 1 && k != '[' && k != 'O') {
                escape_ = 0;
            } else if (escape_ == 1) {
                escape_ = 2;
            } else if (k >= 0x40 && k <= 0x7E) {
                escape_ = 0;
            }
            return false;
        }
        switch (k) {
            case '\x1b': escape_ = 1; return false;
            case '\n':
                if (after_cr) {
                    return false;  // CR LF: the CR ended the line
                }
                [[fallthrough]];
            case '\r': return enter();
            case '\b':
            case '\x7f':
                if (length_ > 0) {
                    --length_;
                    put("\b \b");
                }
                return false;
            case '\x03':
                length_ = 0;
                put("^C\r\n");
                put(prompt_);
                return false;
            case '\x04':
                if (length_ == 0) {
                    put("\r\n");
                    closed_ = true;
                }
                return false;
            default:
                if (k < ' ' || k > '~') {
                    return false;
                }
                if (length_ == MaxLine) {
                    put("\a");
                    return false;
                }
                line_[length_++] = k;
                out_[size_++] = k;
                return false;
        }
    }

    bool enter() noexcept {
        put("\r\n");
        const std::string_view l = line();
        length_ = 0;
        if (l.find_first_not_of(' ') == std::string_view::npos) {
            put(prompt_);
            return false;
        }
        if (split_first(l) == "exit") {
            closed_ = true;
            return true;
        }
        Out out;
        run_(l, out, context_);
        const std::string_view text = out.c_str();
        if (!text.empty()) {
            put_text(text);
            put("\r\n");
        }
        put(prompt_);
        return true;
    }

    static std::string_view split_first(std::string_view l) noexcept {
        std::array<std::string_view, 1> w{};
        return split(l, w) == 0 ? std::string_view{} : w[0];
    }

    void put(std::string_view s) noexcept {
        const std::size_t n = std::min(s.size(), out_.size() - size_);
        std::copy_n(s.data(), n, out_.data() + size_);
        size_ += n;
    }
    /// Text with LF line ends, written with CR LF.
    void put_text(std::string_view s) noexcept {
        for (const char c : s) {
            if (c == '\n') {
                put("\r\n");
            } else if (size_ < out_.size()) {
                out_[size_++] = c;
            }
        }
    }

    Run run_;
    void* context_;
    std::string_view prompt_;
    std::array<char, MaxLine> line_{};
    std::size_t length_ = 0;
    std::array<char, buffer_size> out_{};
    std::size_t size_ = 0, sent_ = 0;
    bool closed_ = false;
    bool last_cr_ = false;
    std::uint8_t escape_ = 0;
};

}  // namespace rtos::terminal
