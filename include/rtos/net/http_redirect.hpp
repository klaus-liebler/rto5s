// SPDX-License-Identifier: MIT
//
// HttpRedirectServer: plain HTTP (port 80) that sends every request on to HTTPS (HttpsServer
// runs one next to itself), so a
// browser that is given only the device's name or address ("esp32s3-xxxx.local",
// "192.168.4.1") ends up on the web server instead of a refused connection.
//
//   * answers each request with "301 Moved Permanently" to https://<host><target>: the
//     host from the request's Host header (its port dropped), without one the address the
//     connection arrived at; the target from the request line, "/" when it is absent or
//     not a plain origin-form path
//   * the HTTPS port goes into the location when it is not 443
//   * the Host header and the target only pass with characters that cannot end the header
//     line or the URL authority (no CR/LF, no '@', no spaces): the location cannot be
//     turned into a header injection or a redirect to another site
//   * one request per connection (Connection: close), a fixed buffer per session, an idle
//     timeout; no heap. A NetService for NetRuntime, a TcpSession for TcpServer.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/net/address.hpp"
#include "rtos/net/interface.hpp"
#include "rtos/net/tcp_server.hpp"
#include "rtos/time.hpp"

namespace rtos::net {

namespace http_redirect {

// inline, not constexpr: GCC 16.2 folds a constexpr call with literal arguments and gets
// string_view::find wrong on a substr of the literal (CLAUDE.md, compiler workarounds)

inline constexpr std::size_t max_host = 253;   ///< a DNS name (RFC 1035) or "[IPv6]"
inline constexpr std::size_t max_target = 512;  ///< longer paths are sent to "/"

/// The host of a Host header value (OWS around it, its ":port" dropped), or empty when it is
/// not a DNS name, an IPv4 address or a bracketed IPv6 address.
[[nodiscard]] inline std::string_view host_of(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1);
    }
    std::string_view host = value;
    std::string_view port;
    if (!value.empty() && value.front() == '[') {
        const std::size_t close = value.find(']');
        if (close == std::string_view::npos) {
            return {};
        }
        host = value.substr(0, close + 1);
        port = value.substr(close + 1);
        for (const char c : host.substr(1, host.size() - 2)) {
            const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex && c != ':' && c != '.') {
                return {};
            }
        }
    } else {
        const std::size_t colon = value.find(':');
        host = value.substr(0, colon);
        port = colon == std::string_view::npos ? std::string_view{} : value.substr(colon);
        for (const char c : host) {
            const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' ||
                            c == '.';
            if (!ok) {
                return {};
            }
        }
    }
    if (!port.empty()) {
        if (port.front() != ':' || port.size() > 6) {
            return {};
        }
        for (const char c : port.substr(1)) {
            if (c < '0' || c > '9') {
                return {};
            }
        }
    }
    return host.size() <= max_host ? host : std::string_view{};
}

/// The request target if it is an origin-form path ("/..." with visible ASCII only), else "/".
[[nodiscard]] inline std::string_view target_of(std::string_view target) noexcept {
    if (target.empty() || target.front() != '/' || target.size() > max_target ||
        (target.size() > 1 && target[1] == '/')) {  // "//host/...": a scheme-relative URL
        return "/";
    }
    for (const char c : target) {
        if (c <= ' ' || c > '~' || c == '\\') {
            return "/";
        }
    }
    return target;
}

/// The request head's request target and Host header value (empty when absent). `head` is
/// what has arrived of the request, at most up to the empty line.
struct Request {
    std::string_view target;
    std::string_view host;
};
[[nodiscard]] inline Request parse(std::string_view head) noexcept {
    Request r;
    const std::size_t line_end = head.find("\r\n");
    const std::string_view line = head.substr(0, line_end);
    if (const std::size_t sp = line.find(' '); sp != std::string_view::npos) {
        const std::string_view rest = line.substr(sp + 1);
        r.target = rest.substr(0, rest.find(' '));
    }
    if (line_end == std::string_view::npos) {
        return r;
    }
    for (std::string_view fields = head.substr(line_end + 2); !fields.empty();) {
        const std::size_t end = fields.find("\r\n");
        const std::string_view field = fields.substr(0, end);
        if (field.empty()) {
            break;
        }
        constexpr std::string_view name = "host:";
        if (field.size() >= name.size() &&
            std::ranges::equal(field.substr(0, name.size()), name,
                               [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b; })) {
            r.host = field.substr(name.size());
            break;
        }
        if (end == std::string_view::npos) {
            break;
        }
        fields.remove_prefix(end + 2);
    }
    return r;
}

}  // namespace http_redirect

struct HttpRedirectConfig {
    std::uint16_t https_port = 443;
    std::uint32_t idle_timeout_ms = 5000;  ///< a connection that sends no complete request
};

struct HttpRedirectStats {
    std::uint32_t redirects = 0;
    std::uint32_t without_host = 0;  ///< no usable Host header: the arrival address was used
};

template <class Stack, std::size_t MaxClients = 2>
class HttpRedirectServer {
public:
    using Connection = typename Stack::TcpConnection;
    static constexpr std::uint16_t default_port = 80;
    static constexpr std::size_t head_bytes = 1024;  ///< what is read of a request

    explicit HttpRedirectServer(Stack& stack, HttpRedirectConfig config = {}) noexcept
        : tcp_(stack), config_(config) {
        for (std::size_t i = 0; i < MaxClients; ++i) {
            tcp_.session(static_cast<std::uint8_t>(i)).owner = this;
        }
    }
    HttpRedirectServer(const HttpRedirectServer&) = delete;
    HttpRedirectServer& operator=(const HttpRedirectServer&) = delete;

    /// Listen on `port` on the interfaces in `on` (default: all).
    [[nodiscard]] bool start(NetGrant<HttpRedirectServer> grant, std::uint16_t port = default_port,
                             InterfaceSet on = InterfaceSet::all()) noexcept {
        return tcp_.start(grant.part(tcp_), port, on);
    }

    // ---- NetService ------------------------------------------------------------
    void service() noexcept { tcp_.service(); }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept { return tcp_.next_deadline(); }

    /// The HTTPS port the location names (443: none).
    void redirect_to(std::uint16_t https_port) noexcept { config_.https_port = https_port; }

    [[nodiscard]] const HttpRedirectStats& stats() const noexcept { return stats_; }
    [[nodiscard]] const TcpServerStats& connection_stats() const noexcept { return tcp_.stats(); }

private:
    struct Session {
        HttpRedirectServer* owner = nullptr;
        std::array<char, head_bytes> head{};
        std::size_t size = 0;
        std::array<char, 160 + http_redirect::max_host + http_redirect::max_target> reply{};
        std::size_t reply_size = 0;
        std::size_t sent = 0;
        std::uint32_t opened = 0;
        bool answered = false;
        bool done = false;

        bool open(Connection&, std::uint32_t now) noexcept {
            size = reply_size = sent = 0;
            opened = now;
            answered = done = false;
            return true;
        }

        void pump(Connection& c, std::uint32_t now, bool) noexcept {
            if (done) {
                return;
            }
            if (!answered) {
                size += c.read(std::as_writable_bytes(std::span(head)).subspan(size));
                const std::string_view text(head.data(), size);
                const bool complete = text.find("\r\n\r\n") != std::string_view::npos;
                if (complete || size == head.size() || (c.eof() && size != 0)) {
                    answer(c, text);
                } else if (c.eof() || rtos::reached(now, opened + owner->config_.idle_timeout_ms)) {
                    c.close();
                    done = true;
                    return;
                }
            }
            if (answered) {
                sent += c.write(std::as_bytes(std::span(reply)).subspan(sent, reply_size - sent));
                if (sent == reply_size) {
                    c.close();
                    done = true;
                }
            }
        }

        void answer(const Connection& c, std::string_view text) noexcept {
            const http_redirect::Request r = http_redirect::parse(text);
            std::string_view host = http_redirect::host_of(r.host);
            IpText address;
            if (host.empty()) {
                ++owner->stats_.without_host;
                const IpAddress local = c.local_address();
                address = to_text(local);
                host = address.view();
            }
            const bool bracket = host.empty() ? false : (host.front() != '[' && host.find(':') != std::string_view::npos);
            reply_size = 0;
            put("HTTP/1.1 301 Moved Permanently\r\nLocation: https://");
            if (bracket) {
                put("[");
            }
            put(host);
            if (bracket) {
                put("]");
            }
            if (owner->config_.https_port != 443) {
                put(":");
                std::array<char, 5> digits{};
                std::size_t n = 0;
                for (std::uint16_t p = owner->config_.https_port; p != 0; p /= 10) {
                    digits[n++] = static_cast<char>('0' + p % 10);
                }
                while (n != 0) {
                    put(std::string_view(&digits[--n], 1));
                }
            }
            put(http_redirect::target_of(r.target));
            put("\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            answered = true;
            ++owner->stats_.redirects;
        }

        void put(std::string_view s) noexcept {
            const std::size_t n = std::min(s.size(), reply.size() - reply_size);
            std::copy_n(s.begin(), n, reply.begin() + static_cast<std::ptrdiff_t>(reply_size));
            reply_size += n;
        }

        void closed() noexcept { done = false; }
        [[nodiscard]] bool finished() const noexcept { return done; }
        [[nodiscard]] bool evictable() const noexcept { return !answered; }
        [[nodiscard]] std::uint32_t deadline() const noexcept {
            return done || answered ? 0 : opened + owner->config_.idle_timeout_ms;
        }
    };

    TcpServer<Stack, Session, MaxClients> tcp_;
    HttpRedirectConfig config_;
    HttpRedirectStats stats_{};

public:
    using NetParts = NetPartList<decltype(tcp_)>;
};

}  // namespace rtos::net
