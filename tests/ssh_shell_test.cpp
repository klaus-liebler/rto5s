// SPDX-License-Identifier: MIT
//
// SSH command shell (rtos::net::SshShell) over the IP stack: a wolfSSH client talks to the shell
// through TCP segments that the test carries between the client and the stack (net_fixture.hpp's
// mock driver): banner and prompt, a command and its output, several commands in one segment,
// exit closing the connection. The log terminal (rtos::net::LogTerminal) runs on the same fixture.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <deque>
#include <random>
#include <string>
#include <string_view>

// wolfSSH's headers need winsock2.h on Windows (RTOS_WOLFSSH_HOST_FLAGS forces it in); it brings
// objbase.h's `#define interface struct`, which would break the stack's identifiers of that name
#undef interface
#include "net_grant.hpp"
#include "net_fixture.hpp"
#include "rtos/net/log_terminal.hpp"
#include "rtos/net/ssh_shell.hpp"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>
#include <wolfssh/error.h>
#include <wolfssh/ssh.h>

namespace {

using namespace test;
using namespace rtos::net;

constexpr unsigned char host_key[] = {
#embed "ssh_host.key.der"
};
constexpr unsigned char client_key[] = {
#embed "ssh_client.key.der"
};
constexpr char client_pub[] = {
#embed "ssh_client.pub"
    , '\0'};

std::span<const std::byte> bytes(const unsigned char* p, std::size_t n) { return {reinterpret_cast<const std::byte*>(p), n}; }

bool host_entropy(std::span<std::byte> out) noexcept {
    static std::random_device rd;
    for (auto& b : out) {
        b = static_cast<std::byte>(rd());
    }
    return true;
}

using Shell = SshShell<TestStack, 2, 40, 256>;

void echo_command(std::string_view line, Shell::Console::Out& out, void*) noexcept {
    out.line("ran [%.*s]", RTOS_SV(line));
}

// ---- the client's side of the TCP connection -------------------------------------------------

struct ClientIo {
    std::deque<std::byte> to_server, to_client;
};

int client_receive(WOLFSSH*, void* buf, word32 sz, void* ctx) {
    auto& q = static_cast<ClientIo*>(ctx)->to_client;
    if (q.empty()) {
        return WS_CBIO_ERR_WANT_READ;
    }
    const word32 n = std::min<word32>(sz, static_cast<word32>(q.size()));
    std::copy_n(q.begin(), n, static_cast<std::byte*>(buf));
    q.erase(q.begin(), q.begin() + n);
    return static_cast<int>(n);
}
int client_send(WOLFSSH*, void* buf, word32 sz, void* ctx) {
    auto& q = static_cast<ClientIo*>(ctx)->to_server;
    q.insert(q.end(), static_cast<std::byte*>(buf), static_cast<std::byte*>(buf) + sz);
    return static_cast<int>(sz);
}
int accept_any_host_key(const byte*, word32, void*) { return 0; }

struct UserKey {
    std::array<byte, 256> priv{};
    word32 priv_size = 0;
    std::array<byte, 256> pub{};
    word32 pub_size = 0;
    const byte* type = nullptr;
    word32 type_size = 0;
};
UserKey g_key;

int client_user_auth(byte type, WS_UserAuthData* data, void*) {
    if (type != WOLFSSH_USERAUTH_PUBLICKEY) {
        return WOLFSSH_USERAUTH_FAILURE;
    }
    auto& pk = data->sf.publicKey;
    pk.publicKeyType = g_key.type;
    pk.publicKeyTypeSz = g_key.type_size;
    pk.publicKey = g_key.pub.data();
    pk.publicKeySz = g_key.pub_size;
    pk.privateKey = g_key.priv.data();
    pk.privateKeySz = g_key.priv_size;
    return WOLFSSH_USERAUTH_SUCCESS;
}

class SshShellTest : public NetTest {
protected:
    static constexpr std::uint16_t client_port = 40000;
    static constexpr std::array<std::uint32_t, 9> pool_sizes{64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384};
    static constexpr std::array<std::uint32_t, 9> pool_counts{128, 64, 64, 32, 16, 16, 8, 8, 4};

    static void SetUpTestSuite() {
        ASSERT_TRUE(TlsServerContext::initialize_library(&host_entropy, []() noexcept -> std::uint32_t { return 0; }));
    }

    void SetUp() override {
        NetTest::SetUp();
        const std::string_view pub(client_pub);
        authorized[0] = pub.substr(0, pub.find('\n'));
        ASSERT_EQ(context.init(server_memory, {bytes(host_key, sizeof host_key), authorized}, 2, {pool_sizes, pool_counts}),
                  SshInitResult::Ok);
        ASSERT_TRUE(shell.start(granted(shell), 22));
        ASSERT_TRUE(terminal.start(granted(terminal), 2222));

        WOLFSSL_HEAP_HINT* hint = nullptr;
        std::array<word32, 9> sizes{}, counts{};
        std::copy(pool_sizes.begin(), pool_sizes.end(), sizes.begin());
        std::copy(pool_counts.begin(), pool_counts.end(), counts.begin());
        ASSERT_EQ(wc_LoadStaticMemory_ex(&hint, 9, sizes.data(), counts.data(), client_memory.data(),
                                         static_cast<unsigned>(client_memory.size()), WOLFMEM_GENERAL, 1),
                  0);
        if (wolfSSL_GetGlobalHeapHint() == nullptr) {
            wolfSSL_SetGlobalHeapHint(hint);
        }
        client_ctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_CLIENT, hint);
        ASSERT_NE(client_ctx, nullptr);
        wolfSSH_SetIORecv(client_ctx, &client_receive);
        wolfSSH_SetIOSend(client_ctx, &client_send);
        wolfSSH_SetUserAuth(client_ctx, &client_user_auth);
        wolfSSH_CTX_SetPublicKeyCheck(client_ctx, &accept_any_host_key);
        byte* out = g_key.priv.data();
        g_key.priv_size = static_cast<word32>(g_key.priv.size());
        const byte* type = nullptr;
        word32 type_size = 0;
        ASSERT_EQ(wolfSSH_ReadKey_buffer(client_key, sizeof client_key, WOLFSSH_FORMAT_ASN1, &out, &g_key.priv_size,
                                         &type, &type_size, hint),
                  WS_SUCCESS);
        out = g_key.pub.data();
        g_key.pub_size = static_cast<word32>(g_key.pub.size());
        ASSERT_EQ(wolfSSH_ReadKey_buffer(reinterpret_cast<const byte*>(authorized[0].data()),
                                         static_cast<word32>(authorized[0].size()), WOLFSSH_FORMAT_SSH, &out,
                                         &g_key.pub_size, &g_key.type, &g_key.type_size, hint),
                  WS_SUCCESS);
        client = wolfSSH_new(client_ctx);
        ASSERT_NE(client, nullptr);
        wolfSSH_SetIOReadCtx(client, &io);
        wolfSSH_SetIOWriteCtx(client, &io);
        ASSERT_EQ(wolfSSH_SetUsername(client, "shell"), WS_SUCCESS);
        connect_tcp();
    }

    void TearDown() override {
        wolfSSH_free(client);
        wolfSSH_CTX_free(client_ctx);
    }

    void connect_tcp() {
        deliver(tcp(client_port, port, seq, 0, tcp_flag::syn, {}, 65535, 1460));
        const auto f = sent();
        ASSERT_EQ(f.size(), 1u);
        ack = f[0].seq() + 1;
        ++seq;
        deliver(tcp(client_port, port, seq, ack, tcp_flag::ack, {}, 65535));
    }

    /// One round: the client's bytes to the stack, the shell's passes, its segments back.
    void carry() {
        while (!io.to_server.empty()) {
            const std::size_t n = std::min<std::size_t>(io.to_server.size(), 1000);
            std::string chunk(n, '\0');
            std::transform(io.to_server.begin(), io.to_server.begin() + static_cast<std::ptrdiff_t>(n), chunk.begin(),
                           [](std::byte b) { return static_cast<char>(b); });
            io.to_server.erase(io.to_server.begin(), io.to_server.begin() + static_cast<std::ptrdiff_t>(n));
            deliver(tcp(client_port, port, seq, ack, tcp_flag::ack | tcp_flag::psh, chunk, 65535));
            seq += static_cast<std::uint32_t>(n);
        }
        for (int i = 0; i < 4; ++i) {
            shell.service();
            while (shell.background_pending()) {
                shell.background_step();
            }
            terminal.service();
            while (terminal.background_pending()) {
                terminal.background_step();
            }
            poll(1);
        }
        bool got = false;
        for (const Frame& f : sent()) {
            if (f.ip_protocol() != ip_proto_tcp) {
                continue;
            }
            const std::string_view p = f.tcp_payload();
            if (!p.empty() && f.seq() == ack) {
                for (const char c : p) {
                    io.to_client.push_back(static_cast<std::byte>(c));
                }
                ack += static_cast<std::uint32_t>(p.size());
                got = true;
            }
            if ((f.flags() & tcp_flag::fin) != 0) {
                fin = true;
                ack = f.seq() + static_cast<std::uint32_t>(p.size()) + 1;
                got = true;
            }
        }
        if (got) {
            deliver(tcp(client_port, port, seq, ack, tcp_flag::ack, {}, 65535));
        }
    }

    bool ssh_connect() {
        for (int round = 0; round < 200; ++round) {
            const int c = wolfSSH_connect(client);
            carry();
            if (c == WS_SUCCESS) {
                return true;
            }
        }
        return false;
    }

    /// The terminal's text until `until` appears (or rounds run out).
    std::string read_until(std::string_view until) {
        std::array<byte, 512> buf{};
        for (int round = 0; round < 50 && screen.find(until) == std::string::npos; ++round) {
            const int n = wolfSSH_stream_read(client, buf.data(), static_cast<word32>(buf.size()));
            if (n > 0) {
                screen.append(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
            }
            carry();
        }
        return screen;
    }

    void type(std::string_view keys) {
        ASSERT_EQ(wolfSSH_stream_send(client, reinterpret_cast<byte*>(const_cast<char*>(keys.data())),
                                      static_cast<word32>(keys.size())),
                  static_cast<int>(keys.size()));
        carry();
    }

    alignas(16) static inline std::array<std::byte, 320 * 1024> server_memory{};
    alignas(16) static inline std::array<unsigned char, 320 * 1024> client_memory{};
    std::array<std::string_view, 1> authorized{};
    SshServerContext context;
    Shell shell{stack, context, &echo_command, nullptr, "t> ", "rto5s test shell"};
    using Journal = rtos::log::Journal<8, 64>;
    Journal journal;
    LogTerminal<TestStack, Journal, 1> terminal{stack, context, journal};
    std::uint16_t port = 22;  ///< the service the client connects to
    ClientIo io;
    WOLFSSH_CTX* client_ctx = nullptr;
    WOLFSSH* client = nullptr;
    std::uint32_t seq = 9000, ack = 0;
    bool fin = false;
    std::string screen;
};

TEST_F(SshShellTest, RunsCommandsAndExits) {
    ASSERT_TRUE(ssh_connect()) << "client error " << wolfSSH_get_error(client);
    EXPECT_EQ(read_until("t> "), "rto5s test shell\r\nt> ");
    EXPECT_EQ(shell.stats().sessions, 1u);

    type("help\r");
    EXPECT_EQ(read_until("]\r\nt> ").substr(screen.find("help")), "help\r\nran [help]\r\nt> ");

    // pasted text: two lines in one segment, both run, each output before the next echo
    screen.clear();
    type("a 1\rb 2\r");
    EXPECT_EQ(read_until("[b 2]\r\nt> "), "a 1\r\nran [a 1]\r\nt> b 2\r\nran [b 2]\r\nt> ");
    EXPECT_EQ(shell.stats().commands, 3u);

    type("exit\r");
    for (int round = 0; round < 20 && !fin; ++round) {
        std::array<byte, 64> buf{};
        (void)wolfSSH_stream_read(client, buf.data(), static_cast<word32>(buf.size()));
        carry();
    }
    EXPECT_TRUE(fin) << "exit closes the connection";
    EXPECT_EQ(shell.stats().commands, 3u) << "exit is the console's, not a command";
}

// Regression: input piped into ssh (`echo temp | ssh shell@...`) arrives with the channel's EOF
// right behind it. wolfSSH reports the EOF from its worker while the keys still wait in the
// channel, and SshSession took that EOF for a closed session: the shell closed before it read
// the keys, and the PC saw the banner and nothing else. Now the EOF ends the input only once it is
// drained: every line runs, its output goes out, then the shell closes as on Ctrl-D.
TEST_F(SshShellTest, PipedInputRunsBeforeTheEof) {
    ASSERT_TRUE(ssh_connect()) << "client error " << wolfSSH_get_error(client);
    (void)read_until("t> ");
    const std::string_view keys = "a 1\rb 2\r";
    ASSERT_EQ(wolfSSH_stream_send(client, reinterpret_cast<byte*>(const_cast<char*>(keys.data())),
                                  static_cast<word32>(keys.size())),
              static_cast<int>(keys.size()));
    ASSERT_EQ(wolfSSH_stream_send_eof(client), WS_SUCCESS);
    carry();
    screen.clear();
    std::array<byte, 256> buf{};
    for (int round = 0; round < 40 && !fin; ++round) {
        const int n = wolfSSH_stream_read(client, buf.data(), static_cast<word32>(buf.size()));
        if (n > 0) {
            screen.append(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
        }
        carry();
    }
    for (int round = 0; round < 5; ++round) {  // what came with the FIN
        const int n = wolfSSH_stream_read(client, buf.data(), static_cast<word32>(buf.size()));
        if (n > 0) {
            screen.append(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
        }
    }
    EXPECT_EQ(screen, "a 1\r\nran [a 1]\r\nt> b 2\r\nran [b 2]\r\nt> ");
    EXPECT_EQ(shell.stats().commands, 2u);
    EXPECT_TRUE(fin) << "the end of the input closes the shell";
}

class LogTerminalTest : public SshShellTest {
protected:
    LogTerminalTest() { port = 2222; }
    void log(std::string_view text) { journal.append(rtos::log::Level::Info, "test.cpp", 1, now, text); }
    /// Rounds without looking for a text: the terminal polls the journal every poll_ms.
    void wait_closed() {
        std::array<byte, 64> buf{};
        for (int round = 0; round < 40 && !fin; ++round) {
            (void)wolfSSH_stream_read(client, buf.data(), static_cast<word32>(buf.size()));
            carry();
        }
    }
};

// First what the journal still holds (the boot log), then each new record; a terminal that the
// journal overtook says how many lines it missed. q ends the session.
TEST_F(LogTerminalTest, ShowsTheBootLogThenNewLinesAndWhatWasLost) {
    log("boot one");
    log("boot two");
    ASSERT_TRUE(ssh_connect()) << "client error " << wolfSSH_get_error(client);
    read_until("boot two");
    const auto one = screen.find("boot one");
    ASSERT_NE(one, std::string::npos) << screen;
    EXPECT_LT(one, screen.find("boot two"));
    EXPECT_EQ(terminal.stats().sessions, 1u);
    EXPECT_EQ(terminal.terminals(), 1u);

    screen.clear();
    log("later");
    EXPECT_NE(read_until("later").find("later"), std::string::npos);
    EXPECT_EQ(screen.find("boot"), std::string::npos) << "a line is shown once";
    EXPECT_EQ(terminal.stats().lost, 0u);

    screen.clear();
    for (int i = 0; i < 11; ++i) {  // the journal holds 8
        log("burst " + std::to_string(i));
    }
    read_until("burst 10");
    EXPECT_NE(screen.find("... 3 lines lost"), std::string::npos) << screen;
    EXPECT_EQ(screen.find("burst 2"), std::string::npos);
    EXPECT_NE(screen.find("burst 3"), std::string::npos);
    EXPECT_EQ(terminal.stats().lost, 3u);

    type("xq");
    wait_closed();
    EXPECT_TRUE(fin);
}

TEST_F(LogTerminalTest, TheClientsEofEndsTheSession) {
    ASSERT_TRUE(ssh_connect()) << "client error " << wolfSSH_get_error(client);
    ASSERT_EQ(wolfSSH_stream_send_eof(client), WS_SUCCESS);
    wait_closed();
    EXPECT_TRUE(fin);
}

}  // namespace
