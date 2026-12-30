// SPDX-License-Identifier: MIT
//
// SSH command shell: an SSH server whose sessions are interactive consoles (rtos/terminal/
// console.hpp) running the application's commands - the same commands a serial console offers.
//
//   rtos::net::SshServerContext ssh_context;                  // host key, authorized keys, pool
//   rtos::net::SshShell<Stack, 2> shell{stack, ssh_context, &run_command, nullptr, "esp32s3> "};
//   net::NetRuntime runtime{stack, ..., net::service<"ssh">(shell)};  // network thread
//   runtime.start<"ssh">(22);
//
//   ssh -i <key> admin@192.168.7.1                             # any user name, an authorized key
//
// Commands run in the network thread (keep them short: service.hpp). Ctrl-D or `exit` end the
// session. Fairness: the key exchange is background work (one wolfSSH step per pass), like the log
// terminal's; a pass hands SSH at most what the console has pending, and only while wolfSSH holds no
// unsent data.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/log/log.hpp"
#include "rtos/net/ssh.hpp"
#include "rtos/net/tcp_server.hpp"
#include "rtos/terminal/console.hpp"

namespace rtos::net {

struct SshShellStats {
    std::uint32_t sessions = 0;  ///< opened shells
    std::uint32_t commands = 0;  ///< command lines run
};

template <class Stack, std::size_t MaxSessions = 2, std::size_t MaxLine = 80, std::size_t OutCapacity = 1024>
class SshShell {
public:
    using Connection = typename Stack::TcpConnection;
    using Console = terminal::Console<MaxLine, OutCapacity>;
    using Run = typename Console::Run;
    static constexpr std::uint16_t default_port = 22;

    SshShell(Stack& stack, SshServerContext& context, Run run, void* run_context, std::string_view prompt,
             std::string_view banner = {}) noexcept
        : context_(context), run_(run), run_context_(run_context), prompt_(prompt), banner_(banner), tcp_(stack) {
        for (std::size_t i = 0; i < MaxSessions; ++i) {
            tcp_.session(static_cast<std::uint8_t>(i)).owner = this;
        }
    }
    SshShell(const SshShell&) = delete;
    SshShell& operator=(const SshShell&) = delete;

    [[nodiscard]] bool start(NetGrant<SshShell> grant, std::uint16_t port = default_port,
                             InterfaceSet on = InterfaceSet::all()) noexcept {
        return tcp_.start(grant.part(tcp_), port, on);
    }

    // ---- NetService ------------------------------------------------------------------------
    void service() noexcept { tcp_.service(); }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept { return tcp_.next_deadline(); }
    [[nodiscard]] bool background_pending() const noexcept { return tcp_.background_pending(); }
    void background_step() noexcept { tcp_.background_step(); }

    [[nodiscard]] std::size_t shells() const noexcept { return tcp_.active_count(); }
    [[nodiscard]] const SshShellStats& stats() const noexcept { return stats_; }

private:
    /// Counts the commands of a session for stats_ around the application's Run.
    static void counted(std::string_view line, typename Console::Out& out, void* session) noexcept {
        auto& s = *static_cast<Session*>(session);
        ++s.owner->stats_.commands;
        s.owner->run_(line, out, s.owner->run_context_);
    }

    struct Session {
        SshShell* owner = nullptr;
        SshSession ssh;
        Console console{&counted, this, {}};
        bool greeted = false;
        bool done = false;
        std::array<std::byte, 32> keys{};
        std::size_t keys_size = 0, keys_used = 0;
        bool more = false;
        std::uint32_t due = 0;

        bool open(Connection& c, std::uint32_t) noexcept {
            done = greeted = false;
            keys_size = keys_used = 0;
            return ssh.open(owner->context_, c);
        }

        [[nodiscard]] bool background() const noexcept { return ssh.status() == SshStatus::Handshake; }

        /// One wolfSSH accept step (the key exchange signs and derives keys: milliseconds).
        bool step(Connection& c, std::uint32_t now) noexcept {
            (void)ssh.advance();
            if (!background()) {
                pump(c, now, false);
            }
            return false;  // the next step waits for the client's next message
        }

        void pump(Connection& c, std::uint32_t now, bool) noexcept {
            more = false;
            if (done || ssh.status() == SshStatus::Handshake) {
                return;
            }
            if (ssh.advance() != SshStatus::Open) {
                finish(c);
                return;
            }
            if (!greeted) {
                greeted = true;
                ++owner->stats_.sessions;
                console.set_prompt(owner->prompt_);
                console.start(owner->banner_);
                RTOS_LOG_INFO("ssh shell: %.*s connected", RTOS_SV(ssh.user()));
            }
            for (int round = 0; round < 4; ++round) {
                flush();
                if (!console.pending().empty()) {
                    return;  // window full: the rest when the client opens it
                }
                if (console.closed()) {
                    ssh.shutdown();
                    finish(c);
                    return;
                }
                if (keys_used == keys_size) {
                    keys_used = 0;
                    keys_size = ssh.read(keys);
                    if (keys_size == 0) {
                        if (ssh.input_ended()) {  // piped input is used up: as Ctrl-D
                            ssh.shutdown();
                            finish(c);
                        }
                        return;
                    }
                }
                keys_used += console.input(std::span(keys).subspan(keys_used, keys_size - keys_used));
            }
            more = true;  // pasted text: the rest in the next pass, not only at the next TCP event
            due = now;
        }

        void flush() noexcept {
            const auto p = console.pending();
            if (!p.empty() && ssh.can_write()) {
                console.consumed(ssh.write(std::as_bytes(p)));
            }
        }

        void finish(Connection& c) noexcept {
            c.close();
            done = true;
        }

        void closed() noexcept {
            ssh.reset();
            done = false;
        }
        [[nodiscard]] bool finished() const noexcept { return done; }
        [[nodiscard]] bool evictable() const noexcept { return false; }
        /// Keys left over from a pass: the next pass at once.
        [[nodiscard]] std::uint32_t deadline() const noexcept { return more && !done ? due : 0; }
    };

    SshServerContext& context_;
    Run run_;
    void* run_context_;
    std::string_view prompt_;
    std::string_view banner_;
    SshShellStats stats_{};
    TcpServer<Stack, Session, MaxSessions> tcp_;

public:
    using NetParts = NetPartList<decltype(tcp_)>;
};

}  // namespace rtos::net
