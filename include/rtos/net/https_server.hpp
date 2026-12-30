// SPDX-License-Identifier: MIT
//
// HTTPS server with WebSocket endpoint: TCP (stack) -> TLS 1.3 (wolfSSL) -> HTTP/1.1
// -> static resources or a WebSocket session. Built on TcpServer (tcp_server.hpp),
// which handles the session table, eviction of idle keep-alive connections and
// deadlines; this file is the protocol: one Session per connection.
//
//   * Resources are spans (e.g. a brotli-compressed web app compiled into flash with
//     #embed); the body is handed to TLS straight from there.
//   * One WebSocket path; binary/text messages up to MaxMessage bytes in both
//     directions. Each outgoing frame (header + payload) is one TLS record, sent at
//     once (the stack has no Nagle).
//   * Timeouts (HttpsServerConfig): a handshake must finish, a keep-alive connection
//     must send its next request in time; a WebSocket peer that has been silent for
//     ws_ping_interval_ms is pinged and closed if nothing arrives within
//     ws_pong_timeout_ms (a vanished browser does not hold its session forever).
//
// Fairness (service.hpp): the TLS handshake and responses with a body larger than
// inline_response_max are background work - one handshake flight or one record of
// at most bulk_quantum_bytes per step - and such a response marks its connection
// bulk (TCP bulk budget). Small responses and WebSocket traffic stay inline. At most
// max_handshakes handshakes run at a time (each holds several KB of the TLS pool
// between its flights); further clients wait with their ClientHello in TCP.
//
// Security: TLS only; the WebSocket upgrade requires Origin == https://<Host>
// (cross-site WebSocket hijacking); a resource stored with Content-Encoding br is
// only served to clients that accept br (406 otherwise).
//
// API (optional, set_api()): requests under a path prefix ("/api/") go to the application's
// ApiHandler - GET and POST with a small body (login, logout, password change). The handler answers
// at once or returns Pending and finishes in background steps (a PBKDF2 password check costs
// 100-300 ms: it must not run inline). Its response may set a cookie; API responses are never
// cached. The same handler can authorize the WebSocket upgrade (a session cookie): refused
// upgrades get 401, after the Origin check. Cross-origin POSTs are refused like the upgrade
// (Origin must match Host when present): no login CSRF from another site.
//
// Uploads (optional, set_upload()): a POST under the upload prefix ("/upload/") whose body is
// larger than the request buffer (a firmware image, an update file) streams to the application's
// UploadHandler: begin() decides on the head (authorization, size), data() gets the body in pieces
// as it arrives, end() answers. Background work: one step reads at most upload_quantum_bytes (the
// handler may write flash in data()); a refusal answers at once and closes the connection (the
// rest of the body is never read). Other requests with such a body get 413.
//
// Plain HTTP: start() also listens on port 80 and answers every request there with a
// redirect to https:// on the same host and path (HttpRedirectServer, http_redirect.hpp):
// always on, so the stack needs a listener (counted at compile time, slots.hpp) and a
// connection for it next to the HTTPS sessions (Cfg::tcp_listeners, tcp_connections).
//
// No heap: sessions are a fixed table; wolfSSL allocates from the TLS context's
// static pool.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

#include "rtos/time.hpp"
#include "rtos/net/activity.hpp"
#include "rtos/net/http.hpp"
#include "rtos/net/http_redirect.hpp"
#include "rtos/net/tcp.hpp"
#include "rtos/net/tcp_server.hpp"
#include "rtos/net/tls.hpp"
#include "rtos/net/websocket.hpp"
#include "rtos/trace.hpp"

namespace rtos::net {

struct HttpResource {
    std::string_view path;              ///< exact path, e.g. "/"; "*": every GET path no other
                                        ///< resource matches (single-page apps with client routes)
    std::string_view content_type;      ///< e.g. "text/html; charset=utf-8"
    std::string_view content_encoding;  ///< "br" for pre-compressed content, or empty
    std::span<const std::byte> body;
};

struct HttpsServerConfig {
    std::uint32_t handshake_timeout_ms = 10'000;
    /// A TLS handshake older than this may be dropped for a new connection when every session is
    /// taken: a browser finishes far sooner, so it is a client that holds a session without using it
    /// (slowloris: a few idle TCP connections would otherwise lock everyone else out).
    std::uint32_t handshake_evict_ms = 2'000;
    std::uint32_t keep_alive_timeout_ms = 10'000;  ///< for the next request
    std::uint32_t ws_ping_interval_ms = 20'000;    ///< peer silent this long: ping
    std::uint32_t ws_pong_timeout_ms = 10'000;     ///< no data after the ping: close
    std::size_t inline_response_max = 1024;        ///< larger bodies are background work
    std::size_t bulk_quantum_bytes = 2048;         ///< body bytes (one record) per step
    std::uint8_t max_handshakes = 2;               ///< concurrent TLS handshakes
    std::size_t upload_quantum_bytes = 4096;       ///< upload body bytes per step
};

template <class Stack, std::size_t MaxSessions = 4, std::size_t MaxMessage = 512, std::size_t TxQueue = 4>
class HttpsServer {
public:
    using SessionId = std::uint8_t;
    static constexpr std::size_t max_message = MaxMessage;  ///< WebSocket messages, both directions
    using Connection = typename Stack::TcpConnection;

    struct WebSocketHandler {
        void* context = nullptr;
        void (*opened)(void* context, SessionId id) noexcept = nullptr;
        void (*message)(void* context, SessionId id, std::span<const std::byte> data, bool binary) noexcept = nullptr;
        void (*closed)(void* context, SessionId id) noexcept = nullptr;
    };

    using Request = HttpRequestParser<1536>;

    /// An API request: valid during ApiHandler::begin() only (views into the session's buffer).
    struct ApiRequest {
        SessionId id = 0;
        std::string_view method;
        std::string_view path;   ///< without the query
        std::string_view query;  ///< after '?', may be empty
        std::string_view body;
        const Request* http = nullptr;  ///< headers (Cookie, ...)
        IpAddress peer{};
        InterfaceId interface = any_interface;  ///< where the connection came in
        [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const noexcept {
            return http != nullptr ? http->header(name) : std::nullopt;
        }
    };

    /// What the handler answers. Body and cookie are copied into the session.
    struct ApiResponse {
        static constexpr std::size_t max_body = 384;
        static constexpr std::size_t max_cookie = 160;
        std::string_view status = "200 OK";  ///< static storage (a literal)
        std::string_view content_type = "application/json";
        std::uint32_t retry_after_s = 0;  ///< 429/503: Retry-After header
        void write(std::string_view text) noexcept {
            const std::size_t n = std::min(text.size(), max_body - body_size);
            std::copy_n(text.begin(), n, body.begin() + static_cast<std::ptrdiff_t>(body_size));
            body_size += n;
        }
        void set_cookie(std::string_view value) noexcept {
            cookie_size = std::min(value.size(), max_cookie);
            std::copy_n(value.begin(), cookie_size, cookie.begin());
        }
        void clear() noexcept {
            *this = ApiResponse{};
        }
        std::array<char, max_body> body{};
        std::size_t body_size = 0;
        std::array<char, max_cookie> cookie{};
        std::size_t cookie_size = 0;
    };

    enum class ApiResult : std::uint8_t { Done, Pending };

    struct ApiHandler {
        void* context = nullptr;
        std::string_view prefix = "/api/";
        /// A request under `prefix`: fill `response` and return Done, or Pending (then step() runs
        /// as background work until it returns Done).
        ApiResult (*begin)(void* context, const ApiRequest& request, ApiResponse& response) noexcept = nullptr;
        ApiResult (*step)(void* context, SessionId id, ApiResponse& response) noexcept = nullptr;
        /// The connection closed while a request was pending.
        void (*cancel)(void* context, SessionId id) noexcept = nullptr;
        /// The WebSocket upgrade (after the Origin check): false answers 401.
        bool (*authorize_upgrade)(void* context, const ApiRequest& request) noexcept = nullptr;
    };

    /// Streamed request bodies (uploads). The ApiRequest of begin() has an empty body.
    struct UploadHandler {
        void* context = nullptr;
        std::string_view prefix = "/upload/";
        /// The head of a POST under `prefix` with `length` body bytes: true takes the body; false
        /// refuses it with `response` (401, 413 ...).
        bool (*begin)(void* context, const ApiRequest& request, std::uint64_t length, ApiResponse& response) noexcept = nullptr;
        /// The next body bytes, in order. False: stop (fill `response`; the connection closes).
        bool (*data)(void* context, SessionId id, std::span<const std::byte> bytes, ApiResponse& response) noexcept = nullptr;
        /// The whole body is in: the answer.
        void (*end)(void* context, SessionId id, ApiResponse& response) noexcept = nullptr;
        /// The connection closed or timed out during the body.
        void (*cancel)(void* context, SessionId id) noexcept = nullptr;
    };

    HttpsServer(Stack& stack, TlsServerContext& tls, std::span<const HttpResource> resources,
                std::string_view websocket_path, const WebSocketHandler& websocket,
                const HttpsServerConfig& config = {}) noexcept
        : tcp_(stack), stack_(stack), tls_(tls), resources_(resources), ws_path_(websocket_path), ws_(websocket),
          config_(config), redirect_(stack) {
        for (std::size_t i = 0; i < MaxSessions; ++i) {
            tcp_.session(static_cast<SessionId>(i)).bind(this, static_cast<SessionId>(i));
        }
    }

    HttpsServer(const HttpsServer&) = delete;
    HttpsServer& operator=(const HttpsServer&) = delete;

    /// Port of the redirect from plain HTTP (always on).
    static constexpr std::uint16_t http_port = 80;

    /// Serve HTTPS on `port` on the interfaces in `on` (default: all), and the redirect to it on
    /// http_port. False when either listener could not be set up.
    [[nodiscard]] bool start(NetGrant<HttpsServer> grant, std::uint16_t port = 443,
                             InterfaceSet on = InterfaceSet::all()) noexcept {
        redirect_.redirect_to(port);
        return tcp_.start(grant.part(tcp_), port, on) && redirect_.start(grant.part(redirect_), http_port, on);
    }

    // ---- NetService ------------------------------------------------------------
    void service() noexcept {
        tcp_.service();
        redirect_.service();
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        return earliest(tcp_.next_deadline(), redirect_.next_deadline());
    }
    /// The redirect from plain HTTP (its statistics).
    [[nodiscard]] const HttpRedirectServer<Stack, 1>& http_redirect() const noexcept { return redirect_; }
    [[nodiscard]] bool background_pending() const noexcept { return tcp_.background_pending(); }
    void background_step() noexcept { tcp_.background_step(); }

    /// Route requests under handler.prefix to `handler` (before start()).
    void set_api(const ApiHandler& handler) noexcept { api_ = handler; }
    /// Stream request bodies under handler.prefix to `handler` (before start()).
    void set_upload(const UploadHandler& handler) noexcept { upload_ = handler; }

    // ---- WebSocket ---------------------------------------------------------------

    /// Close WebSocket session `id` with status `code` (e.g. 1008 policy violation: its login
    /// expired). False if it is no open WebSocket.
    bool close(SessionId id, std::uint16_t code = 1000) noexcept {
        if (!tcp_.active(id) || !tcp_.session(id).websocket()) {
            return false;
        }
        tcp_.session(id).close_with(code);
        return true;
    }

    /// Queue a message for WebSocket session `id` (sent as one TLS record). False if
    /// not connected or the queue is full (the caller may retry later).
    bool send(SessionId id, std::span<const std::byte> message, bool binary = true) noexcept {
        if (!tcp_.active(id) || message.size() > MaxMessage) {
            return false;
        }
        return tcp_.session(id).send(message, binary);
    }

    /// send() to every open WebSocket session; returns how many accepted it.
    std::size_t broadcast(std::span<const std::byte> message, bool binary = true) noexcept {
        std::size_t n = 0;
        for (std::size_t i = 0; i < MaxSessions; ++i) {
            n += send(static_cast<SessionId>(i), message, binary);
        }
        return n;
    }

    [[nodiscard]] std::size_t websocket_clients() const noexcept {
        std::size_t n = 0;
        for (std::size_t i = 0; i < MaxSessions; ++i) {
            n += tcp_.active(static_cast<SessionId>(i)) && tcp_.session(static_cast<SessionId>(i)).websocket();
        }
        return n;
    }

    // ---- statistics --------------------------------------------------------------
    /// HTTP requests and WebSocket messages, errors and the last peer per interface (activity.hpp).
    [[nodiscard]] const auto& activity() const noexcept { return activity_; }
    /// f(const Connection&, std::uint32_t last_event_ms) for every client.
    template <class F>
    void each_client(F&& f) const noexcept { tcp_.each_client(f); }
    /// Every answered HTTP request: method, path without the query, status; no WebSocket messages (trace.hpp).
    void set_trace(const trace::Sink& sink) noexcept { trace_ = sink; }
    [[nodiscard]] std::uint32_t requests() const noexcept { return requests_; }
    [[nodiscard]] std::uint32_t handshake_failures() const noexcept { return handshake_failures_; }
    [[nodiscard]] std::uint32_t evictions() const noexcept { return tcp_.stats().evictions; }
    /// Connections refused (RST): no session free or evictable, or the TLS session did not open.
    [[nodiscard]] std::uint32_t refused() const noexcept { return tcp_.stats().refused; }
    /// Handshakes older than handshake_evict_ms that gave up their turn to another one.
    [[nodiscard]] std::uint32_t stale_handshakes() const noexcept { return stale_handshakes_; }
    [[nodiscard]] std::uint32_t timeouts() const noexcept { return timeouts_; }
    [[nodiscard]] std::uint32_t dead_websockets() const noexcept { return dead_websockets_; }
    /// Open sessions reset because TLS failed (and the wolfSSL error of the last one).
    [[nodiscard]] std::uint32_t tls_failures() const noexcept { return tls_failures_; }
    [[nodiscard]] int last_tls_error() const noexcept { return last_tls_error_; }
    [[nodiscard]] int last_handshake_error() const noexcept { return last_handshake_error_; }
    /// Cycle counter value when the TLS read that delivered the current message
    /// started (valid inside the message handler).
    [[nodiscard]] std::uint32_t read_cycle_stamp(SessionId id) const noexcept {
        return tcp_.session(id).read_cycle_stamp();
    }

private:
    enum class Phase : std::uint8_t { Free, Handshake, Request, Api, Upload, Response, WebSocket };

    /// A handshake turn became free: let the sessions waiting for one try again.
    /// Every handshake turn is taken and session `except` wants one: the oldest handshake past
    /// handshake_evict_ms gives up its connection (a client that holds a turn without finishing its
    /// handshake - slowloris with a partial ClientHello). True when a turn is free now.
    bool drop_stale_handshake(SessionId except) noexcept {
        const std::uint32_t now = stack_.now_ms();
        std::size_t victim = MaxSessions;
        for (std::size_t i = 0; i < MaxSessions; ++i) {
            const auto id = static_cast<SessionId>(i);
            if (id != except && tcp_.active(id) && tcp_.session(id).stale_handshake(now) &&
                (victim == MaxSessions ||
                 rtos::earlier(tcp_.session(id).handshake_start_ms(), tcp_.session(static_cast<SessionId>(victim)).handshake_start_ms()))) {
                victim = i;
            }
        }
        if (victim == MaxSessions) {
            return false;
        }
        ++stale_handshakes_;
        tcp_.session(static_cast<SessionId>(victim)).abort();
        return handshakes_ < config_.max_handshakes;
    }

    void wake_handshake_waiters(SessionId except) noexcept {
        for (std::size_t i = 0; i < MaxSessions; ++i) {
            const auto id = static_cast<SessionId>(i);
            if (id != except && tcp_.active(id) && tcp_.session(id).waiting_for_handshake_turn()) {
                tcp_.pump(id);  // background session: marked ready
            }
        }
    }

    /// One connection: TLS -> HTTP request/response or WebSocket (TcpSession).
    class Session {
    public:
        void bind(HttpsServer* owner, SessionId id) noexcept {
            owner_ = owner;
            id_ = id;
        }

        // ---- TcpSession -------------------------------------------------------------
        bool open(Connection& c, std::uint32_t now) noexcept {
            conn_ = &c;
            phase_ = Phase::Handshake;
            last_event_ms_ = handshake_start_ms_ = now;
            io_.template emplace<Http>();
            closing_ = upgrade_ = finishing_ = finished_ = false;
            tx_head_ = tx_count_ = tx_sent_ = 0;
            if (!tls_.open(owner_->tls_, c)) {
                ++owner_->handshake_failures_;
                ++activity().errors;
                return false;
            }
            return true;
        }

        void pump(Connection&, std::uint32_t now, bool event) noexcept {
            if (event) {
                last_event_ms_ = now;
            }
            if (finishing_) {
                close_when_flushed();
                return;
            }
            if (expired(now)) {
                switch (phase_) {
                    case Phase::Handshake:
                        ++owner_->timeouts_;
                        conn_->abort();  // -> closed()
                        return;
                    case Phase::Request:
                        ++owner_->timeouts_;
                        finish();
                        return;
                    case Phase::WebSocket:
                        if (ping_outstanding_) {
                            ++owner_->dead_websockets_;
                            conn_->abort();  // the peer is gone
                            return;
                        }
                        ping_outstanding_ = true;
                        ping_sent_ms_ = now;
                        queue_control(ws_opcode::ping, {});
                        break;
                    case Phase::Upload:  // the client stopped sending the body
                        ++owner_->timeouts_;
                        conn_->abort();  // -> closed(): cancel
                        return;
                    case Phase::Api:
                    case Phase::Response:
                    case Phase::Free: break;
                }
            }
            for (int guard = 0; guard < 16 && conn_ != nullptr && phase_ != Phase::Free && !finishing_; ++guard) {
                if (background()) {
                    break;  // expensive from here on: continues as background steps
                }
                const Phase before = phase_;
                switch (phase_) {
                    case Phase::Handshake: handshake(); break;
                    case Phase::Request: read_request(); break;
                    case Phase::Api: break;  // background()
                    case Phase::Upload: break;  // background()
                    case Phase::Response: send_response(); break;
                    case Phase::WebSocket: websocket(now); break;
                    case Phase::Free: return;
                }
                if (phase_ == before) {
                    break;  // no state change: wait for the next event
                }
            }
            if (conn_ != nullptr && phase_ != Phase::Free && !finishing_ && phase_ != Phase::Response && conn_->eof()) {
                finish();
            }
            abort_if_failed();
        }

        void closed() noexcept {
            if (phase_ == Phase::WebSocket && owner_->ws_.closed != nullptr) {
                owner_->ws_.closed(owner_->ws_.context, id_);
            }
            if (phase_ == Phase::Api && owner_->api_.cancel != nullptr) {
                owner_->api_.cancel(owner_->api_.context, id_);
            }
            if (phase_ == Phase::Upload && owner_->upload_.cancel != nullptr) {
                owner_->upload_.cancel(owner_->upload_.context, id_);
            }
            end_handshake_turn();
            tls_.reset();
            conn_ = nullptr;
            phase_ = Phase::Free;
            bulk_ = false;
        }

        // ---- BackgroundSession -------------------------------------------------------
        [[nodiscard]] bool background() const noexcept {
            return !finishing_ && (phase_ == Phase::Handshake || phase_ == Phase::Api || phase_ == Phase::Upload ||
                                   (phase_ == Phase::Response && bulk_));
        }

        bool step(Connection&, std::uint32_t now) noexcept {
            bool more = false;
            switch (phase_) {
                case Phase::Handshake:
                    if (take_handshake_turn()) {
                        handshake();  // the next flight needs the peer
                    }
                    break;
                case Phase::Api:
                    if (owner_->api_.step == nullptr ||
                        owner_->api_.step(owner_->api_.context, id_, api_response_) == ApiResult::Done) {
                        respond_api();  // interactive again: TcpServer pumps the response out
                    } else {
                        more = true;  // another unit of the expensive work
                    }
                    break;
                case Phase::Upload: more = receive_upload(now); break;
                case Phase::Response: more = send_response(owner_->config_.bulk_quantum_bytes); break;
                default: break;
            }
            return !abort_if_failed() && more;
        }

        [[nodiscard]] bool finished() const noexcept { return finished_; }

        /// Holds a handshake turn, but its handshake is older than handshake_evict_ms.
        [[nodiscard]] bool stale_handshake(std::uint32_t now) const noexcept {
            return handshake_turn_ && phase_ == Phase::Handshake &&
                   rtos::reached(now, handshake_start_ms_ + owner_->config_.handshake_evict_ms);
        }
        [[nodiscard]] std::uint32_t handshake_start_ms() const noexcept { return handshake_start_ms_; }
        void abort() noexcept {
            if (conn_ != nullptr) conn_->abort();  // -> closed(): the turn and the session are free
        }

        /// Keep-alive connection waiting for its next request (nothing received yet), or a TLS
        /// handshake older than handshake_evict_ms (HttpsServerConfig).
        [[nodiscard]] bool evictable() const noexcept {
            if (phase_ == Phase::Handshake) {
                return rtos::reached(owner_->stack_.now_ms(), handshake_start_ms_ + owner_->config_.handshake_evict_ms);
            }
            return phase_ == Phase::Request && !finishing_ && request().empty() && conn_ != nullptr &&
                   conn_->readable() == 0;
        }

        [[nodiscard]] std::uint32_t deadline() const noexcept {
            const HttpsServerConfig& cfg = owner_->config_;
            switch (phase_) {
                case Phase::Handshake: return last_event_ms_ + cfg.handshake_timeout_ms;
                case Phase::Request: return finishing_ ? 0 : last_event_ms_ + cfg.keep_alive_timeout_ms;
                case Phase::Upload: return last_event_ms_ + cfg.keep_alive_timeout_ms;  // body bytes keep it
                case Phase::WebSocket:
                    return ping_outstanding_ ? ping_sent_ms_ + cfg.ws_pong_timeout_ms
                                             : last_rx_ms_ + cfg.ws_ping_interval_ms;
                case Phase::Api:
                case Phase::Response:
                case Phase::Free: return 0;
            }
            return 0;
        }

        // ---- used by the server ---------------------------------------------------
        [[nodiscard]] bool websocket() const noexcept { return phase_ == Phase::WebSocket; }
        [[nodiscard]] bool waiting_for_handshake_turn() const noexcept {
            return conn_ != nullptr && phase_ == Phase::Handshake && !handshake_turn_;
        }
        [[nodiscard]] std::uint32_t read_cycle_stamp() const noexcept { return tls_.read_cycle_stamp(); }

        void close_with(std::uint16_t code) noexcept {
            if (phase_ != Phase::WebSocket || closing_ || finishing_) {
                return;
            }
            const std::array<std::byte, 2> payload{static_cast<std::byte>(code >> 8), static_cast<std::byte>(code)};
            close_websocket(payload);
        }

        bool send(std::span<const std::byte> message, bool binary) noexcept {
            if (phase_ != Phase::WebSocket || tx_count_ == TxQueue || closing_ || finishing_) {
                return false;
            }
            queue_frame(binary ? ws_opcode::binary : ws_opcode::text, message);
            ++activity().sent;
            flush_queue();  // output only: never re-enters the message handler
            return true;
        }

    private:
        /// Of the interface the browser came in on.
        Activity& activity() noexcept {
            return owner_->activity_.at(conn_ != nullptr ? conn_->arrival_interface() : any_interface);
        }

        struct Frame {
            std::array<std::byte, 4 + MaxMessage> bytes{};
            std::size_t size = 0;
        };

        /// A failed TLS session (a fatal alert, MEMORY_E from the static pool) never sends
        /// application data again: end the connection instead of keeping a session that waits
        /// forever (close_failed: the alert first).
        bool abort_if_failed() noexcept {
            if (conn_ == nullptr || tls_.status() != TlsStatus::Failed || phase_ == Phase::Handshake) {
                return false;  // (a failed handshake closes in handshake())
            }
            ++owner_->tls_failures_;
            ++activity().errors;
            owner_->last_tls_error_ = tls_.last_error();
            close_failed();
            return true;
        }

        /// The end of a failed TLS session: the fatal alert wolfSSL queued goes out (RFC 8446
        /// 6.2: the peer learns why; tlsfuzzer expects it), then TCP FIN - no close_notify after
        /// a fatal alert. An abort (RST) instead lost the alert: Windows' TCP discards received
        /// data that the application has not read yet when the RST arrives (tlsfuzzer on the
        /// FCU: "Unexpected closure from peer" instead of the alert in 44 of 57 scripts).
        /// What does not fit (the pool failed too) is dropped; the FIN goes out regardless.
        void close_failed() noexcept {
            (void)tls_.flush();
            conn_->close();
            finishing_ = finished_ = true;  // no more steps; TcpServer frees the session
        }

        [[nodiscard]] bool expired(std::uint32_t now) const noexcept {
            const std::uint32_t d = deadline();
            return d != 0 && rtos::reached(now, d);
        }

        /// True if this session may run its handshake now (max_handshakes).
        bool take_handshake_turn() noexcept {
            if (!handshake_turn_) {
                if (owner_->handshakes_ >= owner_->config_.max_handshakes && !owner_->drop_stale_handshake(id_)) {
                    return false;  // end_handshake_turn() of another session wakes us
                }
                handshake_turn_ = true;
                ++owner_->handshakes_;
            }
            return true;
        }

        void end_handshake_turn() noexcept {
            if (handshake_turn_) {
                handshake_turn_ = false;
                --owner_->handshakes_;
                owner_->wake_handshake_waiters(id_);
            }
        }

        void handshake() noexcept {
            switch (tls_.advance()) {
                case TlsStatus::Open:
                    phase_ = Phase::Request;
                    end_handshake_turn();
                    break;
                case TlsStatus::Failed:
                case TlsStatus::Closed:
                    ++owner_->handshake_failures_;
                    ++activity().errors;
                    owner_->last_handshake_error_ = tls_.last_error();
                    end_handshake_turn();
                    close_failed();
                    break;
                default: break;
            }
        }

        void read_request() noexcept {
            using State = typename HttpRequestParser<1536>::State;
            State state = request().state();
            while (state == State::Incomplete) {
                auto space = request().free_space();
                const std::size_t n = tls_.read(std::as_writable_bytes(space));
                if (n == 0) {
                    if (tls_.status() != TlsStatus::Open) {
                        finish();
                    }
                    return;
                }
                state = request().commit(n);
            }
            if (request().streamable()) {
                ++owner_->requests_;
                activity().message(conn_->remote_address(), owner_->stack_.now_ms());
                ++activity().sent;
                route_upload();
                return;
            }
            if (state != State::Complete) {
                ++activity().errors;
                respond_error("400 Bad Request");
                return;
            }
            ++owner_->requests_;
            activity().message(conn_->remote_address(), owner_->stack_.now_ms());
            ++activity().sent;  // every request is answered
            route();
        }

        void route() noexcept {
            const auto& r = request();
            keep_alive_ = r.keep_alive();
            std::string_view path = r.target();
            if (const std::size_t q = path.find('?'); q != std::string_view::npos) {
                path = path.substr(0, q);
            }
            const ApiHandler& api = owner_->api_;
            if (api.begin != nullptr && path.starts_with(api.prefix)) {
                if (r.method() != "GET" && r.method() != "POST") {
                    respond_error("405 Method Not Allowed");
                    return;
                }
                if (r.method() == "POST" && !same_origin()) {
                    respond_error("403 Forbidden");  // a form or fetch of another site (CSRF)
                    return;
                }
                api_response_.clear();
                if (api.begin(api.context, api_request(path), api_response_) == ApiResult::Pending) {
                    phase_ = Phase::Api;  // background(): step() continues it
                    return;
                }
                respond_api();
                return;
            }
            if (r.method() != "GET") {
                respond_error("405 Method Not Allowed");
                return;
            }
            if (path == owner_->ws_path_) {
                upgrade();
                return;
            }
            const HttpResource* match = nullptr;
            for (const auto& res : owner_->resources_) {
                if (res.path == path) {
                    match = &res;
                    break;
                }
                if (res.path == "*" && match == nullptr) {
                    match = &res;  // fallback, unless an exact path follows
                }
            }
            if (match != nullptr) {
                const HttpResource& res = *match;
                if (!res.content_encoding.empty()) {
                    const auto accept = r.header("Accept-Encoding");
                    if (!accept || !contains_token(*accept, res.content_encoding)) {
                        respond_error("406 Not Acceptable");
                        return;
                    }
                }
                begin_header("200 OK");
                add_header("Content-Type", res.content_type);
                if (!res.content_encoding.empty()) {
                    add_header("Content-Encoding", res.content_encoding);
                }
                add_length(res.body.size());
                add_header("Cache-Control", "no-cache");
                end_header();
                set_body(res.body);
                bulk_ = body_.size() > owner_->config_.inline_response_max;
                conn_->set_bulk(bulk_);
                return;
            }
            respond_error("404 Not Found");
        }

        /// A request whose body does not fit the buffer: an upload, or 413.
        void route_upload() noexcept {
            const auto& r = request();
            keep_alive_ = r.keep_alive();
            std::string_view path = r.target();
            path = path.substr(0, path.find('?'));
            const UploadHandler& up = owner_->upload_;
            if (up.begin == nullptr || r.method() != "POST" || !path.starts_with(up.prefix)) {
                respond_error("413 Content Too Large");
                return;
            }
            if (!same_origin()) {
                respond_error("403 Forbidden");
                return;
            }
            api_response_.clear();
            ApiRequest req = api_request(path);
            req.body = {};
            if (!up.begin(up.context, req, r.content_length(), api_response_)) {
                keep_alive_ = false;  // the body stays unread
                respond_api();
                return;
            }
            upload_left_ = r.content_length();
            upload_buffered_ = false;
            phase_ = Phase::Upload;  // background(): receive_upload() steps
        }

        /// One step of an upload: at most upload_quantum_bytes body bytes to the handler. True if
        /// more are waiting.
        bool receive_upload(std::uint32_t now) noexcept {
            const UploadHandler& up = owner_->upload_;
            std::size_t budget = owner_->config_.upload_quantum_bytes;
            if (!upload_buffered_) {  // what came with the head
                upload_buffered_ = true;
                const std::string_view first = request().buffered_body();
                if (!first.empty() && !upload_deliver(std::as_bytes(std::span(first.data(), first.size())))) {
                    return false;
                }
                budget -= std::min(budget, first.size());
            }
            [[indeterminate]] std::array<std::byte, 1024> chunk;
            while (upload_left_ != 0 && budget != 0) {
                const std::size_t want = static_cast<std::size_t>(
                    std::min<std::uint64_t>({chunk.size(), budget, upload_left_}));
                const std::size_t n = tls_.read(std::span(chunk.data(), want));
                if (n == 0) {
                    if (tls_.status() != TlsStatus::Open) {
                        conn_->abort();  // -> closed(): cancel
                    }
                    return false;  // the next segment marks the session ready again
                }
                last_event_ms_ = now;
                if (!upload_deliver(std::span(chunk.data(), n))) {
                    return false;
                }
                budget -= n;
            }
            if (upload_left_ != 0) {
                return true;
            }
            api_response_.clear();
            if (up.end != nullptr) {
                up.end(up.context, id_, api_response_);
            }
            respond_api();  // interactive again: TcpServer pumps the response out
            return false;
        }

        /// False: the handler refused (its answer is queued, the connection closes after it).
        bool upload_deliver(std::span<const std::byte> bytes) noexcept {
            bytes = bytes.first(static_cast<std::size_t>(std::min<std::uint64_t>(bytes.size(), upload_left_)));
            upload_left_ -= bytes.size();
            const UploadHandler& up = owner_->upload_;
            if (up.data != nullptr && !up.data(up.context, id_, bytes, api_response_)) {
                keep_alive_ = false;
                respond_api();
                return false;
            }
            return true;
        }

        void upgrade() noexcept {
            const auto& r = request();
            const auto upgrade = r.header("Upgrade");
            const auto connection = r.header("Connection");
            const auto version = r.header("Sec-WebSocket-Version");
            const auto key = r.header("Sec-WebSocket-Key");
            std::array<char, 29> accept{};
            if (!upgrade || !iequals(*upgrade, "websocket") || !connection || !contains_token(*connection, "upgrade") ||
                !version || *version != "13" || !key || !websocket_accept_key(*key, accept)) {
                respond_error("400 Bad Request");
                return;
            }
            // Same origin only: the page must have been loaded from this device.
            if (!same_origin()) {
                respond_error("403 Forbidden");
                return;
            }
            // Logged in (the application's rule, e.g. a session cookie)
            if (owner_->api_.authorize_upgrade != nullptr &&
                !owner_->api_.authorize_upgrade(owner_->api_.context, api_request(owner_->ws_path_))) {
                respond_error("401 Unauthorized");
                return;
            }
            header_size_ = header_sent_ = 0;
            record("101");
            append("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n");
            add_header("Sec-WebSocket-Accept", std::string_view(accept.data(), 28));
            append("\r\n");
            body_ = {};
            body_sent_ = 0;
            phase_ = Phase::Response;
            keep_alive_ = true;
            upgrade_ = true;
        }

        /// No Origin header (not a browser's cross-site request), or Origin == https://<Host>.
        [[nodiscard]] bool same_origin() const noexcept {
            const auto& r = request();
            const auto host = r.header("Host");
            const auto origin = r.header("Origin");
            constexpr std::string_view scheme = "https://";
            return !origin || (host && origin->size() == scheme.size() + host->size() && origin->starts_with(scheme) &&
                               iequals(origin->substr(scheme.size()), *host));
        }

        ApiRequest api_request(std::string_view path) const noexcept {
            const auto& r = request();
            std::string_view query;
            if (const std::size_t q = r.target().find('?'); q != std::string_view::npos) {
                query = r.target().substr(q + 1);
            }
            return ApiRequest{.id = id_, .method = r.method(), .path = path, .query = query, .body = r.body(),
                              .http = &r, .peer = conn_->remote_address(), .interface = conn_->arrival_interface()};
        }

        /// The handler's answer as the response (api_response_ stays until it is sent).
        void respond_api() noexcept {
            const ApiResponse& a = api_response_;
            begin_header(a.status.empty() ? std::string_view("500 Internal Server Error") : a.status);
            add_header("Content-Type", a.content_type);
            add_header("Cache-Control", "no-store");
            if (a.cookie_size != 0) {
                add_header("Set-Cookie", std::string_view(a.cookie.data(), a.cookie_size));
            }
            if (a.retry_after_s != 0) {
                append("Retry-After: ");
                add_number(a.retry_after_s);
                append("\r\n");
            }
            add_length(a.body_size);
            end_header();
            set_body(std::as_bytes(std::span<const char>(a.body.data(), a.body_size)));
            bulk_ = false;
            conn_->set_bulk(false);
        }

        void respond_error(std::string_view status) noexcept {
            begin_header(status);
            add_header("Content-Type", "text/plain");
            add_length(status.size());
            close_after_ = true;
            add_header("Connection", "close");
            end_header();
            // Body: the status text (copied behind the header, one record).
            set_body(std::as_bytes(std::span<const char>(status.data(), status.size())));
        }

        /// Send header and up to `max_body` body bytes. True if body bytes are left
        /// and the transport took everything so far (another step can go on).
        bool send_response(std::size_t max_body = static_cast<std::size_t>(-1)) noexcept {
            if (!tls_.flush()) {
                return false;
            }
            while (header_sent_ < header_size_) {
                if (conn_->writable() == 0) {
                    return false;  // no record that TCP cannot take: it would hold TLS memory
                }
                const std::size_t n =
                    tls_.write(std::as_bytes(std::span(header_.data() + header_sent_, header_size_ - header_sent_)));
                if (n == 0) {
                    return false;
                }
                header_sent_ += n;
            }
            std::size_t budget = max_body;
            while (body_sent_ < body_.size() && budget != 0) {
                if (conn_->writable() == 0) {
                    return false;  // window full or no bulk turn: wait for an ACK / the turn
                }
                const std::size_t n = tls_.write(body_.subspan(body_sent_, std::min(body_.size() - body_sent_, budget)));
                if (n == 0) {
                    return false;
                }
                body_sent_ += n;
                budget -= std::min(n, budget);
            }
            if (body_sent_ < body_.size()) {
                return !tls_.output_pending();
            }
            if (!tls_.flush()) {
                return false;  // last record still queued: header/body must stay until it is out
            }
            bulk_ = false;
            conn_->set_bulk(false);
            if (upgrade_) {
                upgrade_ = false;
                // the request ends here, the WebSocket buffers begin (in its place); bytes after
                // the upgrade request are dropped: a client sends no frame before the 101
                // (RFC 6455 4.1), and the parser kept none for the WebSocket either way
                io_.template emplace<WebSocketIo>();
                phase_ = Phase::WebSocket;
                last_rx_ms_ = owner_->stack_.now_ms();
                ping_outstanding_ = false;
                if (owner_->ws_.opened != nullptr) {
                    owner_->ws_.opened(owner_->ws_.context, id_);
                }
                return false;
            }
            if (close_after_ || !keep_alive_) {
                finish();
                return false;
            }
            request().next();
            phase_ = Phase::Request;
            return false;
        }

        /// Write queued frames in order, one record each. True if the queue is empty.
        bool flush_queue() noexcept {
            while (tls_.flush() && tx_count_ != 0) {
                Frame& f = tx_[tx_head_];
                while (tx_sent_ < f.size) {
                    const std::size_t n = tls_.write({f.bytes.data() + tx_sent_, f.size - tx_sent_});
                    if (n == 0) {
                        return false;
                    }
                    tx_sent_ += n;
                }
                if (!tls_.flush()) {
                    return false;  // frame bytes must stay until the record is out
                }
                tx_head_ = (tx_head_ + 1) % TxQueue;
                --tx_count_;
                tx_sent_ = 0;
            }
            return tx_count_ == 0 && !tls_.output_pending();
        }

        void websocket(std::uint32_t now) noexcept {
            if (!flush_queue()) {
                return;  // output first: back-pressure on the input
            }
            if (closing_) {
                finish();
                return;
            }
            auto& [decoder, rx, pos, n] = std::get<WebSocketIo>(io_);
            for (;;) {
                if (pos == n) {
                    pos = 0;
                    n = tls_.read(rx);
                    if (n == 0) {
                        if (tls_.status() != TlsStatus::Open) {
                            finish();
                        }
                        return;
                    }
                    last_rx_ms_ = now;  // any frame, pongs included, proves the peer is there
                    ping_outstanding_ = false;
                }
                while (pos < n) {
                    // Back-pressure: every event may queue one frame (a pong, the application's
                    // reply); with the queue full, the rest of rx waits for the next pump.
                    if (tx_count_ == TxQueue) {
                        (void)flush_queue();
                        if (tx_count_ == TxQueue) {
                            return;
                        }
                    }
                    typename WebSocketDecoder<MaxMessage>::Event event;
                    pos += decoder.feed({rx.data() + pos, n - pos}, event);
                    using E = typename WebSocketDecoder<MaxMessage>::Event;
                    switch (event) {
                        case E::Message:
                            activity().message(conn_->remote_address(), now);
                            if (owner_->ws_.message != nullptr) {
                                owner_->ws_.message(owner_->ws_.context, id_, decoder.message(),
                                                    decoder.message_opcode() == ws_opcode::binary);
                            }
                            break;
                        case E::Ping: queue_control(ws_opcode::pong, decoder.control_payload()); break;
                        case E::Close: close_websocket(decoder.control_payload()); return;
                        case E::Error: {
                            const std::uint16_t code = decoder.close_code();
                            const std::array<std::byte, 2> payload{static_cast<std::byte>(code >> 8),
                                                                   static_cast<std::byte>(code)};
                            close_websocket(payload);
                            return;
                        }
                        case E::None: break;
                    }
                }
            }
        }

        void queue_frame(std::uint8_t opcode, std::span<const std::byte> payload) noexcept {
            Frame& f = tx_[(tx_head_ + tx_count_) % TxQueue];
            const std::size_t h = websocket_frame_header(f.bytes.data(), opcode, payload.size());
            std::copy(payload.begin(), payload.end(), f.bytes.begin() + static_cast<std::ptrdiff_t>(h));
            f.size = h + payload.size();
            ++tx_count_;
        }

        void queue_control(std::uint8_t opcode, std::span<const std::byte> payload) noexcept {
            if (tx_count_ < TxQueue) {
                queue_frame(opcode, payload.first(std::min<std::size_t>(payload.size(), 125)));
                flush_queue();
            }
        }

        void close_websocket(std::span<const std::byte> payload) noexcept {
            queue_control(ws_opcode::close, payload.first(std::min<std::size_t>(payload.size(), 2)));
            closing_ = true;
            if (flush_queue()) {
                finish();
            }
        }

        /// Graceful end: once all output is out, close_notify and TCP FIN.
        void finish() noexcept {
            if (conn_ == nullptr || finishing_) {
                return;
            }
            finishing_ = true;
            close_when_flushed();
        }

        void close_when_flushed() noexcept {
            if (conn_ != nullptr && !finished_ && tls_.flush()) {
                tls_.shutdown();  // close_notify (best effort)
                conn_->close();
                finished_ = true;  // TcpServer frees the session; TCP completes the close
            }
        }

        // ---- header formatting -----------------------------------------------------
        void append(std::string_view text) noexcept {
            const std::size_t n = std::min(text.size(), header_.size() - header_size_);
            std::copy_n(text.begin(), n, header_.begin() + static_cast<std::ptrdiff_t>(header_size_));
            header_size_ += n;
        }
        /// The request just answered with `status` ("404 Not Found").
        void record(std::string_view status) noexcept {
            if (!owner_->trace_ || status.size() < 3) {
                return;
            }
            std::uint32_t code = 0;
            for (const char c : status.substr(0, 3)) {
                code = code * 10 + static_cast<std::uint32_t>(c - '0');
            }
            const bool parsed = request().state() == HttpRequestParser<1536>::State::Complete || request().streamable();
            const std::string_view target = parsed ? request().target() : std::string_view{};
            owner_->trace_({.error = code >= 400,
                            .interface = conn_->arrival_interface(),
                            .peer = conn_->remote_address(),
                            .status = code,
                            .text = target.substr(0, target.find('?')),
                            .detail = parsed ? request().method() : std::string_view{}});
        }

        void begin_header(std::string_view status) noexcept {
            record(status);
            header_size_ = header_sent_ = 0;
            body_ = {};
            body_sent_ = 0;
            bulk_ = false;
            close_after_ = false;
            phase_ = Phase::Response;
            append("HTTP/1.1 ");
            append(status);
            append("\r\nX-Content-Type-Options: nosniff\r\n");
        }
        void add_header(std::string_view name, std::string_view value) noexcept {
            append(name);
            append(": ");
            append(value);
            append("\r\n");
        }
        void add_number(std::size_t value) noexcept {
            std::array<char, 12> digits{};
            std::size_t n = 0;
            do {
                digits[n++] = static_cast<char>('0' + value % 10);
                value /= 10;
            } while (value != 0);
            while (n != 0) {
                append(std::string_view(&digits[--n], 1));
            }
        }
        void add_length(std::size_t length) noexcept {
            append("Content-Length: ");
            add_number(length);
            append("\r\n");
        }
        /// The response body after end_header(). A body that fits behind the header is
        /// copied there: header and body leave in one TLS record (one AEAD pass, one
        /// segment, 22 bytes of record overhead less). A larger one is sent from where
        /// it lies (zero-copy) and must stay valid until it is out.
        void set_body(std::span<const std::byte> body) noexcept {
            if (body.size() <= header_.size() - header_size_) {
                std::memcpy(header_.data() + header_size_, body.data(), body.size());
                header_size_ += body.size();
                body_ = {};
            } else {
                body_ = body;
            }
        }
        void end_header() noexcept {
            if (!close_after_) {
                append(keep_alive_ ? "Connection: keep-alive\r\n" : "Connection: close\r\n");
            }
            append("\r\n");
        }

        HttpsServer* owner_ = nullptr;
        SessionId id_ = 0;
        Connection* conn_ = nullptr;
        Phase phase_ = Phase::Free;
        TlsSession tls_;
        // The buffers of the two phases never live at the same time: the request parser until
        // the 101 response is out, the WebSocket decoder and its receive buffer from then on.
        using Http = HttpRequestParser<1536>;
        struct WebSocketIo {
            WebSocketDecoder<MaxMessage> decoder;
            std::array<std::byte, 16 + MaxMessage> rx{};  ///< a whole frame per TLS read
            std::size_t pos = 0;  ///< rx[pos, n) not decoded yet (back-pressure)
            std::size_t n = 0;
        };
        std::variant<Http, WebSocketIo> io_;
        Http& request() noexcept { return std::get<Http>(io_); }
        const Http& request() const noexcept { return std::get<Http>(io_); }
        std::uint32_t last_event_ms_ = 0;
        std::uint32_t handshake_start_ms_ = 0;  ///< open(): the handshake's age decides evictable()
        // response
        std::array<char, 512> header_{};  // room for an API response's Set-Cookie
        ApiResponse api_response_{};       // the API answer: body and cookie until sent
        std::uint64_t upload_left_ = 0;    // body bytes of an upload still to come
        bool upload_buffered_ = false;     // the body bytes that came with the head are delivered
        std::size_t header_size_ = 0;
        std::size_t header_sent_ = 0;
        std::span<const std::byte> body_{};
        std::size_t body_sent_ = 0;
        bool keep_alive_ = false;
        bool close_after_ = false;
        bool bulk_ = false;       ///< large body: background steps on a bulk connection
        bool handshake_turn_ = false;  ///< counted in max_handshakes
        bool upgrade_ = false;    ///< 101 response in flight: switch to WebSocket afterwards
        bool finishing_ = false;  ///< closing: close_notify + FIN once the output is out
        bool finished_ = false;   ///< FIN sent: the slot may be reused
        // WebSocket: frames (header + payload contiguous: one write = one record)
        std::array<Frame, TxQueue> tx_{};
        std::size_t tx_head_ = 0;
        std::size_t tx_count_ = 0;
        std::size_t tx_sent_ = 0;
        bool closing_ = false;
        std::uint32_t last_rx_ms_ = 0;
        std::uint32_t ping_sent_ms_ = 0;
        bool ping_outstanding_ = false;
    };

    TcpServer<Stack, Session, MaxSessions> tcp_;
    Stack& stack_;
    TlsServerContext& tls_;
    std::span<const HttpResource> resources_;
    std::string_view ws_path_;
    WebSocketHandler ws_;
    HttpsServerConfig config_;
    HttpRedirectServer<Stack, 1> redirect_;
    ApiHandler api_{};
    UploadHandler upload_{};
    InterfaceActivity<Stack::max_interfaces> activity_;
    trace::Sink trace_{};
    std::uint32_t requests_ = 0;
    std::uint32_t handshake_failures_ = 0;
    std::uint32_t timeouts_ = 0;
    std::uint32_t dead_websockets_ = 0;
    std::uint32_t tls_failures_ = 0;
    int last_tls_error_ = 0;
    int last_handshake_error_ = 0;
    std::uint8_t handshakes_ = 0;  ///< handshakes running (max_handshakes)
    std::uint32_t stale_handshakes_ = 0;  ///< handshakes dropped for holding a turn too long

public:
    using NetParts = NetPartList<decltype(tcp_), decltype(redirect_)>;
};

}  // namespace rtos::net
