// SPDX-License-Identifier: MIT
//
// HttpRedirectServer (http_redirect.hpp): plain HTTP on port 80 sent on to HTTPS.
#include <gtest/gtest.h>

#include <string>

#include "net_grant.hpp"
#include "net_fixture.hpp"
#include "rtos/net/http_redirect.hpp"
#include "rtos/net/https_server.hpp"
#include "rtos/net/service.hpp"

namespace {

using namespace test;
namespace hr = rtos::net::http_redirect;

using Redirect = HttpRedirectServer<TestStack, 2>;
static_assert(NetService<Redirect>);

class HttpRedirectTest : public NetTest {
protected:
    static constexpr std::uint16_t port = 80;
    Redirect server{stack};

    void SetUp() override {
        NetTest::SetUp();
        ASSERT_TRUE(server.start(granted(server)));
    }

    struct Peer {
        std::uint16_t port;
        std::uint32_t seq;
        std::uint32_t ack;
    };

    Peer connect(std::uint16_t from) {
        Peer p{from, 9000u + from, 0};
        deliver(tcp(from, port, p.seq, 0, tcp_flag::syn, {}, 8192, 1460));
        const auto f = sent();
        EXPECT_EQ(f.size(), 1u);
        p.ack = f.at(0).seq() + 1;
        ++p.seq;
        deliver(tcp(from, port, p.seq, p.ack, tcp_flag::ack));
        return p;
    }

    /// Sends `text`, returns what the server answered (payload of all its frames).
    std::string say(Peer& p, std::string_view text) {
        deliver(tcp(p.port, port, p.seq, p.ack, tcp_flag::ack | tcp_flag::psh, text));
        p.seq += static_cast<std::uint32_t>(text.size());
        server.service();
        std::string reply;
        for (const Frame& f : sent()) {
            reply += f.tcp_payload();
            last_fin = (f.flags() & tcp_flag::fin) != 0;
        }
        return reply;
    }
    bool last_fin = false;
};

TEST_F(HttpRedirectTest, RedirectsToHttpsWithHostAndPath) {
    Peer a = connect(5000);
    const std::string r = say(a, "GET /wifi?x=1 HTTP/1.1\r\nUser-Agent: t\r\nHost: esp32s3-d25d64.local\r\n\r\n");
    EXPECT_EQ(r,
              "HTTP/1.1 301 Moved Permanently\r\nLocation: https://esp32s3-d25d64.local/wifi?x=1\r\n"
              "Content-Length: 0\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(last_fin);
    EXPECT_EQ(server.stats().redirects, 1u);
}

TEST_F(HttpRedirectTest, WithoutHostTheArrivalAddress) {
    Peer a = connect(5000);
    const std::string r = say(a, "GET / HTTP/1.0\r\n\r\n");
    EXPECT_NE(r.find("Location: https://192.168.77.2/\r\n"), std::string::npos) << r;
    EXPECT_EQ(server.stats().without_host, 1u);
}

TEST_F(HttpRedirectTest, RequestInPieces) {
    Peer a = connect(5000);
    EXPECT_EQ(say(a, "GET /a HTTP/1.1\r\nHo"), "");
    const std::string r = say(a, "st: 192.168.4.1:80\r\n\r\n");
    EXPECT_NE(r.find("Location: https://192.168.4.1/a\r\n"), std::string::npos) << r;
}

TEST_F(HttpRedirectTest, IdleConnectionIsClosed) {
    Peer a = connect(5000);
    EXPECT_EQ(say(a, "GET / HT"), "");
    poll(5000);
    server.service();
    poll();
    EXPECT_EQ(server.connection_stats().accepted, 1u);
    bool fin = false;
    for (const Frame& f : sent()) {
        fin = fin || (f.flags() & tcp_flag::fin) != 0;
    }
    EXPECT_TRUE(fin);
    EXPECT_EQ(server.stats().redirects, 0u);
}

// The HTTPS server always runs the redirect next to itself, to its own port.
class HttpsServerRedirect : public NetTest {
protected:
    using Https = HttpsServer<TestStack, 1>;
    TlsServerContext tls;  // no HTTPS connection in this test: never initialized
    Https https{stack, tls, {}, "/ws", {}};
};

TEST_F(HttpsServerRedirect, Port80RedirectsToTheServersPort) {
    static_assert(NetService<Https>);
    ASSERT_TRUE(https.start(granted(https), 8443));
    deliver(tcp(5000, 80, 100, 0, tcp_flag::syn, {}, 8192, 1460));
    auto f = sent();
    ASSERT_EQ(f.size(), 1u);
    ASSERT_TRUE(f[0].flags() & tcp_flag::syn);  // accepted
    const std::uint32_t ack = f[0].seq() + 1;
    deliver(tcp(5000, 80, 101, ack, tcp_flag::ack));
    const std::string_view request = "GET /led HTTP/1.1\r\nHost: device.local\r\n\r\n";
    deliver(tcp(5000, 80, 101, ack, tcp_flag::ack | tcp_flag::psh, request));
    https.service();
    std::string reply;
    for (const Frame& g : sent()) {
        reply += g.tcp_payload();
    }
    EXPECT_NE(reply.find("Location: https://device.local:8443/led\r\n"), std::string::npos) << reply;
    EXPECT_EQ(https.http_redirect().stats().redirects, 1u);
}

TEST(HttpRedirect, HostHeaderOnlyNamesAndAddresses) {
    EXPECT_EQ(hr::host_of(" device.local "), "device.local");
    EXPECT_EQ(hr::host_of("device.local:8080"), "device.local");
    EXPECT_EQ(hr::host_of("[fd00::1]:80"), "[fd00::1]");
    EXPECT_EQ(hr::host_of("evil.com@device.local"), "");  // userinfo: would send elsewhere
    EXPECT_EQ(hr::host_of("a.local\r\nSet-Cookie: x"), "");
    EXPECT_EQ(hr::host_of("a.local/x"), "");
    EXPECT_EQ(hr::host_of("a.local:80x"), "");
    EXPECT_EQ(hr::host_of("[fd00::1"), "");
}

TEST(HttpRedirect, TargetOnlyPlainPaths) {
    EXPECT_EQ(hr::target_of("/system?a=b#c"), "/system?a=b#c");
    EXPECT_EQ(hr::target_of("http://evil.com/"), "/");     // absolute form
    EXPECT_EQ(hr::target_of("//evil.com/"), "/");          // scheme-relative
    EXPECT_EQ(hr::target_of("/\\evil.com"), "/");
    EXPECT_EQ(hr::target_of("/a b"), "/");
    EXPECT_EQ(hr::target_of(""), "/");
    EXPECT_EQ(hr::target_of(std::string(600, '/')), "/");
}

}  // namespace
