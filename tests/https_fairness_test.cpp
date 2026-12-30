// SPDX-License-Identifier: MIT
//
// HttpsServer + NetRuntime end to end on the host: real wolfSSL clients over simulated
// TCP peers (a minimal client-side TCP in this file) download a 100 KB resource while
// a Modbus TCP server (the interactive service, as OPC UA later) answers
// requests. Checks the fairness rules of service.hpp:
//   * downloads and handshakes are background steps: a request that arrives in the
//     same receive batch as download ACKs or ClientHellos is answered BEFORE the next
//     download record / handshake flight goes out (transmit order on the wire);
//   * at most Cfg::tcp_bulk_connections downloads send at a time, so the packet pool
//     always has buffers for interactive replies;
//   * every download completes byte-exact, round robin, nothing starves.
#include <gtest/gtest.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/memory.h>
#include <wolfssl/wolfio.h>

#include <array>
#include <cstring>
#include <deque>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "net_fixture.hpp"
#include "rtos/modbus/register_bank.hpp"
#include "rtos/net/https_server.hpp"
#include "rtos/net/modbus_tcp_server.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/tcp_server.hpp"
#include "trace_fixture.hpp"

namespace {

using namespace test;

constexpr unsigned char server_cert[] = {
#embed "server.der"
};
constexpr unsigned char server_key[] = {
#embed "server.key.der"
};
constexpr unsigned char ca_cert[] = {
#embed "ca.der"
};

struct FairCfg : DefaultStackConfig {
    static constexpr std::size_t tcp_connections = 8;
    static constexpr std::size_t tcp_listeners = 3;  // HTTPS, its redirect from HTTP, echo
    static constexpr std::size_t tcp_bulk_connections = 2;
};

/// Pool that checks on destruction that every buffer came back (as TestPool).
struct FairPool : PacketPool<48> {
    ~FairPool() { EXPECT_EQ(available(), capacity()) << "packet buffers leaked"; }
};

using FStack = Stack<FairPool, FairCfg>;
using Server = HttpsServer<FStack, 6>;
constexpr std::uint16_t https_port = 443;
constexpr std::uint16_t echo_port = 502;  ///< the interactive service: Modbus TCP

using ModbusServer = ModbusTcpServer<FStack, 2>;

/// Client side of one TCP connection, loss-free, every segment acknowledged at once.
struct TcpPeer {
    std::uint16_t port = 0;
    std::uint16_t server_port = 0;
    std::uint32_t snd_nxt = 1000;
    std::uint32_t snd_una = 1000;   ///< the device acknowledged up to here
    std::uint16_t window = 65535;   ///< the device's receive window (from its last segment)
    std::uint32_t rcv_nxt = 0;
    bool established = false;
    bool fin = false;
    bool reset = false;
    std::deque<std::byte> rx;
};

/// wolfSSL client doing GET <path> (default /blob) over a TcpPeer.
struct Client {
    TcpPeer peer;
    std::string path = "/blob";
    std::string request;  ///< the whole request instead of GET <path> (API tests)
    std::size_t written = 0;  ///< bytes of the request wolfSSL took (in records of up to 4 KB)
    WOLFSSL* ssl = nullptr;
    std::deque<std::byte> out;  ///< TLS bytes waiting to be sent
    enum class State { Connecting, Request, Reading, Done, Failed } state = State::Connecting;
    std::string response;
    std::vector<std::size_t> reads;  ///< bytes per wolfSSL_read: one TLS record each
    std::size_t expected = std::string::npos;  ///< header + body, once the header is in
};

int client_receive(WOLFSSL*, char* buf, int sz, void* ctx) {
    auto& rx = static_cast<Client*>(ctx)->peer.rx;
    if (rx.empty()) {
        return WOLFSSL_CBIO_ERR_WANT_READ;
    }
    const int n = std::min<int>(sz, static_cast<int>(rx.size()));
    for (int i = 0; i < n; ++i) {
        buf[i] = static_cast<char>(rx.front());
        rx.pop_front();
    }
    return n;
}

int client_send(WOLFSSL*, char* buf, int sz, void* ctx) {
    auto& out = static_cast<Client*>(ctx)->out;
    for (int i = 0; i < sz; ++i) {
        out.push_back(static_cast<std::byte>(buf[i]));
    }
    return sz;
}

bool host_entropy(std::span<std::byte> out) noexcept {
    static std::mt19937 rng(42);
    for (auto& b : out) {
        b = static_cast<std::byte>(rng());
    }
    return true;
}

std::span<const std::byte> bytes(const unsigned char* p, std::size_t n) {
    return {reinterpret_cast<const std::byte*>(p), n};
}

/// A transmitted frame, classified for the order checks.
struct Sent {
    std::uint16_t src_port = 0;
    std::size_t payload = 0;
};

class HttpsFairness : public ::testing::Test {
protected:
    static constexpr std::size_t blob_size = 100 * 1024;

    static void SetUpTestSuite() {
        ASSERT_TRUE(TlsServerContext::initialize_library(&host_entropy, []() noexcept -> std::uint32_t { return 0; }));
    }

    void SetUp() override {
        for (std::size_t i = 0; i < blob.size(); ++i) {
            blob[i] = static_cast<std::byte>(i * 7 + (i >> 8));
        }
        ASSERT_EQ(tls.init(tls_memory, {bytes(server_cert, sizeof server_cert), bytes(server_key, sizeof server_key)}, 6),
                  TlsInitResult::Ok);
        ASSERT_EQ(wolfSSL_CTX_load_static_memory(&client_ctx, wolfTLSv1_3_client_method_ex, client_memory.data(),
                                                 client_memory.size(), WOLFMEM_GENERAL, 6),
                  WOLFSSL_SUCCESS);
        ASSERT_EQ(wolfSSL_CTX_load_verify_buffer(client_ctx, ca_cert, sizeof ca_cert, WOLFSSL_FILETYPE_ASN1), WOLFSSL_SUCCESS);
        wolfSSL_CTX_set_verify(client_ctx, WOLFSSL_VERIFY_PEER, nullptr);
        wolfSSL_CTX_SetIORecv(client_ctx, &client_receive);
        wolfSSL_CTX_SetIOSend(client_ctx, &client_send);
        stack.set_random([](void*) noexcept -> std::uint32_t { return 100000; }, nullptr);
        ASSERT_TRUE(runtime.start<"https">(https_port));
        ASSERT_TRUE(runtime.start<"modbus">(echo_port));
        // The device learns the peer's MAC the only way it accepts: the peer pings, the
        // device asks for the peer's MAC to answer, network() replies.
        std::vector<std::byte> ip(20 + 12);
        ip[0] = std::byte{0x45};
        store_be16(ip.data() + 2, static_cast<std::uint16_t>(ip.size()));
        ip[8] = std::byte{64};
        ip[9] = std::byte{ip_proto_icmp};
        peer_ip.store(ip.data() + 12);
        device_ip.store(ip.data() + 16);
        store_be16(ip.data() + 10, checksum({ip.data(), 20}));
        ip[20] = std::byte{8};
        store_be16(ip.data() + 22, checksum({ip.data() + 20, 12}));
        driver.rx.push_back(frame(ethertype_ipv4, ip));
        pass();
        pass();
    }

    /// ARP reply of the peer to a request of the device.
    void answer_arp(Ipv4Address asked) {
        std::array<std::byte, 28> a{};
        store_be16(a.data(), 1);
        store_be16(a.data() + 2, ethertype_ipv4);
        a[4] = std::byte{6};
        a[5] = std::byte{4};
        store_be16(a.data() + 6, 2);
        peer_mac.store(a.data() + 8);
        asked.store(a.data() + 14);
        device_mac.store(a.data() + 18);
        device_ip.store(a.data() + 24);
        driver.rx.push_back(frame(ethertype_arp, a));
    }

    void TearDown() override {
        for (auto& c : clients) {
            if (c->ssl != nullptr) {
                wolfSSL_free(c->ssl);
            }
        }
        clients.clear();
        wolfSSL_CTX_free(client_ctx);
    }

    // ---- network simulation ---------------------------------------------------------

    PacketRef frame(std::uint16_t ethertype, std::span<const std::byte> payload) {
        PacketRef p = pool.allocate(0);
        std::byte* h = p->append(14);
        device_mac.store(h);
        peer_mac.store(h + 6);
        store_be16(h + 12, ethertype);
        p->append(payload);
        return p;
    }

    PacketRef segment(const TcpPeer& peer, std::uint32_t seq, std::uint8_t flags, std::span<const std::byte> data) {
        const std::size_t hlen = (flags & tcp_flag::syn) ? 24 : 20;  // SYN: MSS 1460 like any real client
        std::vector<std::byte> ip(20 + hlen + data.size());
        std::byte* t = ip.data() + 20;
        store_be16(t, peer.port);
        store_be16(t + 2, peer.server_port);
        store_be32(t + 4, seq);
        store_be32(t + 8, (flags & tcp_flag::ack) ? peer.rcv_nxt : 0);
        t[12] = static_cast<std::byte>((hlen / 4) << 4);
        t[13] = static_cast<std::byte>(flags);
        store_be16(t + 14, 65535);
        if (hlen == 24) {
            t[20] = std::byte{2};
            t[21] = std::byte{4};
            store_be16(t + 22, 1460);
        }
        if (!data.empty()) std::memcpy(t + hlen, data.data(), data.size());
        const std::size_t tlen = hlen + data.size();
        store_be16(t + 16, checksum_finish(checksum_add({t, tlen}, FStack::pseudo_sum(peer_ip, device_ip, ip_proto_tcp, tlen))));
        ip[0] = std::byte{0x45};
        store_be16(ip.data() + 2, static_cast<std::uint16_t>(ip.size()));
        ip[8] = std::byte{64};
        ip[9] = std::byte{ip_proto_tcp};
        peer_ip.store(ip.data() + 12);
        device_ip.store(ip.data() + 16);
        store_be16(ip.data() + 10, checksum({ip.data(), 20}));
        return frame(ethertype_ipv4, ip);
    }

    void connect(TcpPeer& peer, std::uint16_t server_port) {
        peer.port = next_port++;
        peer.server_port = server_port;
        driver.rx.push_back(segment(peer, peer.snd_nxt, tcp_flag::syn, {}));
        ++peer.snd_nxt;
    }

    void send(TcpPeer& peer, std::span<const std::byte> data) {
        for (std::size_t done = 0; done < data.size();) {
            const std::size_t n = std::min<std::size_t>(data.size() - done, 1460);
            driver.rx.push_back(segment(peer, peer.snd_nxt, tcp_flag::ack | tcp_flag::psh, data.subspan(done, n)));
            peer.snd_nxt += static_cast<std::uint32_t>(n);
            done += n;
        }
    }

    TcpPeer* find(std::uint16_t port) {
        for (auto& c : clients) {
            if (c->peer.port == port) {
                return &c->peer;
            }
        }
        return echo_peer.port == port ? &echo_peer : nullptr;
    }

    /// Hand the frames the device sent to the peers; they acknowledge at once.
    void network() {
        for (auto& p : driver.tx) {
            const Frame f{std::vector<std::byte>(p->data(), p->data() + p->size())};
            if (f.ethertype() == ethertype_arp && load_be16(f.bytes.data() + 14 + 6) == 1) {
                const Ipv4Address target = Ipv4Address::load(f.bytes.data() + 14 + 24);
                if (target != Ipv4Address::load(f.bytes.data() + 14 + 14)) {  // not its gratuitous ARP
                    answer_arp(target);  // the device asks for a peer
                }
                continue;
            }
            if (f.ethertype() != ethertype_ipv4 || f.ip_protocol() != ip_proto_tcp) {
                continue;
            }
            const std::uint16_t src = load_be16(f.l4());
            wire.push_back({src, f.tcp_payload().size()});
            TcpPeer* peer = find(load_be16(f.l4() + 2));
            if (peer == nullptr) {
                continue;
            }
            if (f.flags() & tcp_flag::rst) {
                peer->reset = true;
                continue;
            }
            if (f.flags() & tcp_flag::ack) {
                peer->snd_una = f.ack();
                peer->window = f.window();
            }
            bool ack = false;
            if ((f.flags() & tcp_flag::syn) && !peer->established) {
                peer->established = true;
                peer->rcv_nxt = f.seq() + 1;
                ack = true;
            }
            const auto payload = f.tcp_payload();
            if (!payload.empty()) {
                if (f.seq() == peer->rcv_nxt) {
                    for (char ch : payload) {
                        peer->rx.push_back(static_cast<std::byte>(ch));
                    }
                    peer->rcv_nxt += static_cast<std::uint32_t>(payload.size());
                }
                ack = true;
            }
            if ((f.flags() & tcp_flag::fin) && f.seq() + payload.size() == peer->rcv_nxt && !peer->fin) {
                peer->fin = true;
                ++peer->rcv_nxt;
                ack = true;
            }
            if (ack) {
                driver.rx.push_back(segment(*peer, peer->snd_nxt, tcp_flag::ack, {}));
            }
        }
        driver.complete_tx();
    }

    void drive_clients() {
        for (auto& cp : clients) {
            Client& c = *cp;
            const std::string request = !c.request.empty() ? c.request :
                "GET " + c.path + " HTTP/1.1\r\nHost: fcu.local\r\nConnection: close\r\n\r\n";
            if (!c.peer.established || c.peer.reset) {
                continue;
            }
            switch (c.state) {
                case Client::State::Connecting:
                    if (wolfSSL_connect(c.ssl) == WOLFSSL_SUCCESS) {
                        c.state = Client::State::Request;
                    } else if (const int e = wolfSSL_get_error(c.ssl, 0);
                               e != WOLFSSL_ERROR_WANT_READ && e != WOLFSSL_ERROR_WANT_WRITE) {
                        c.state = Client::State::Failed;
                    }
                    break;
                case Client::State::Request:
                    while (c.written < request.size()) {
                        const int n = wolfSSL_write(c.ssl, request.data() + c.written,
                                                    static_cast<int>(std::min<std::size_t>(request.size() - c.written, 4096)));
                        if (n <= 0) {
                            break;
                        }
                        c.written += static_cast<std::size_t>(n);
                    }
                    if (c.written == request.size()) {
                        c.state = Client::State::Reading;
                    }
                    break;
                case Client::State::Reading: {
                    std::array<char, 4096> buf{};
                    int n = 0;
                    while ((n = wolfSSL_read(c.ssl, buf.data(), static_cast<int>(buf.size()))) > 0) {
                        c.response.append(buf.data(), static_cast<std::size_t>(n));
                        c.reads.push_back(static_cast<std::size_t>(n));
                    }
                    if (c.expected == std::string::npos) {
                        if (const auto end = c.response.find("\r\n\r\n"); end != std::string::npos) {
                            const auto at = c.response.find("Content-Length: ");  // none: 101
                            c.expected = end + 4 + (at == std::string::npos ? 0 : std::stoul(c.response.substr(at + 16)));
                        }
                    }
                    if (c.response.size() >= c.expected) {
                        c.state = Client::State::Done;
                    }
                    break;
                }
                case Client::State::Done:
                case Client::State::Failed: break;
            }
            // only what the device's window takes, in full segments (an upload is larger than the
            // window; the device keeps a few segments per connection, and the peer never retransmits)
            const std::uint32_t in_flight = c.peer.snd_nxt - c.peer.snd_una;
            const std::size_t room = c.peer.window > in_flight ? c.peer.window - in_flight : 0;
            std::size_t n = std::min(c.out.size(), room);
            if (n < c.out.size()) {
                n -= n % 1460;
            }
            if (n != 0) {
                const std::vector<std::byte> data(c.out.begin(), c.out.begin() + static_cast<std::ptrdiff_t>(n));
                c.out.erase(c.out.begin(), c.out.begin() + static_cast<std::ptrdiff_t>(n));
                send(c.peer, data);
            }
        }
    }

    /// One pass of the network thread, then the peers react.
    void pass() {
        now += 1;
        runtime.run_once(now);
        max_bulk_active = std::max(max_bulk_active, stack.tcp().bulk_active());
        min_pool_available = std::min(min_pool_available, pool.available());
        network();
        drive_clients();
    }

    Client& add_client() {
        clients.push_back(std::make_unique<Client>());
        Client& c = *clients.back();
        c.ssl = wolfSSL_new(client_ctx);
        EXPECT_NE(c.ssl, nullptr);
        wolfSSL_SetIOReadCtx(c.ssl, &c);
        wolfSSL_SetIOWriteCtx(c.ssl, &c);
        connect(c.peer, https_port);
        return c;
    }

    /// A client that connects and never sends a byte (no TLS object: the client pool is small).
    Client& add_silent_client() {
        clients.push_back(std::make_unique<Client>());
        Client& c = *clients.back();
        c.state = Client::State::Failed;  // drive_clients() leaves it alone
        connect(c.peer, https_port);
        return c;
    }

    bool all_done() const {
        for (const auto& c : clients) {
            if (c->state != Client::State::Done) {
                return false;
            }
        }
        return true;
    }

    void expect_downloads_complete() {
        EXPECT_EQ(server.tls_failures(), 0u) << "wolfSSL error " << server.last_tls_error();
        EXPECT_EQ(server.handshake_failures(), 0u);
        for (const auto& c : clients) {
            ASSERT_EQ(c->state, Client::State::Done) << "client on port " << c->peer.port;
            const std::size_t body = c->response.find("\r\n\r\n") + 4;
            ASSERT_EQ(c->response.size() - body, blob_size);
            EXPECT_EQ(std::memcmp(c->response.data() + body, blob.data(), blob_size), 0);
        }
    }

    /// Echo request in the same receive batch as whatever the peers queued (ACKs,
    /// ClientHellos); returns the frames sent in the pass that handles it.
    std::vector<Sent> echo_round_trip() {
        // Modbus TCP: read holding registers 0..9 (transaction 7, unit 1)
        static constexpr std::string_view ping{"\x00\x07\x00\x00\x00\x06\x01\x03\x00\x00\x00\x0A", 12};
        wire.clear();
        send(echo_peer, std::as_bytes(std::span(ping.data(), ping.size())));
        now += 1;
        runtime.run_once(now);
        network();
        std::vector<Sent> out = wire;
        drive_clients();
        return out;
    }

    // ---- the device -----------------------------------------------------------------
    FairPool pool;
    MockDriver driver;
    FStack stack{pool};
    InterfaceId eth = stack.attach(
        driver, Ipv4Config{device_ip, Ipv4Address::from(255, 255, 255, 0), Ipv4Address::from(192, 168, 77, 254)});
    alignas(16) static inline std::array<std::byte, 160 * 1024> tls_memory{};
    TlsServerContext tls;
    std::array<std::byte, blob_size> blob{};
    static constexpr std::string_view app_page{"<!doctype html><title>app</title>"};
    // "*" first: an exact path listed later still wins
    std::array<HttpResource, 2> resources{
        HttpResource{"*", "text/html", "", std::as_bytes(std::span(app_page.data(), app_page.size()))},
        HttpResource{"/blob", "application/octet-stream", "", std::span<const std::byte>(blob)}};
    Server::WebSocketHandler ws{};
    Server server{stack, tls, resources, "/ws", ws};
    rtos::modbus::RegisterBank<32, 0> registers;
    ModbusServer echo{stack, registers};
    NetRuntime<FStack, ListedService<"https", Server>, ListedService<"modbus", ModbusServer>> runtime{
        stack, service<"https">(server), service<"modbus">(echo)};
    std::uint32_t now = 1000;

    // ---- the peers ------------------------------------------------------------------
    alignas(16) static inline std::array<unsigned char, 384 * 1024> client_memory{};
    WOLFSSL_CTX* client_ctx = nullptr;
    std::vector<std::unique_ptr<Client>> clients;
    TcpPeer echo_peer;
    std::uint16_t next_port = 40000;
    std::vector<Sent> wire;  ///< frames sent since the last clear, in order

    std::uint32_t max_bulk_active = 0;
    std::size_t min_pool_available = 1000;
};

// ---- uploads --------------------------------------------------------------------------------------

/// Takes the body of POST /upload/...; /upload/refuse is refused at the head, `stop_after` bytes
/// stop it in the middle.
struct FakeUpload {
    int begins = 0, ends = 0, cancels = 0;
    std::string path, cookie;
    std::uint64_t length = 0;
    std::vector<std::byte> received;
    std::size_t stop_after = static_cast<std::size_t>(-1);

    static bool begin(void* ctx, const Server::ApiRequest& r, std::uint64_t length, Server::ApiResponse& out) noexcept {
        auto& self = *static_cast<FakeUpload*>(ctx);
        ++self.begins;
        self.path = std::string(r.path);
        self.length = length;
        const auto c = r.header("Cookie");
        self.cookie = c ? std::string(*c) : "";
        if (r.path == "/upload/refuse") {
            out.status = "401 Unauthorized";
            out.write(R"({"error":"login"})");
            return false;
        }
        return true;
    }
    static bool data(void* ctx, Server::SessionId, std::span<const std::byte> bytes, Server::ApiResponse& out) noexcept {
        auto& self = *static_cast<FakeUpload*>(ctx);
        self.received.insert(self.received.end(), bytes.begin(), bytes.end());
        if (self.received.size() >= self.stop_after) {
            out.status = "422 Unprocessable Content";
            out.write(R"({"error":"bad file"})");
            return false;
        }
        return true;
    }
    static void end(void* ctx, Server::SessionId, Server::ApiResponse& out) noexcept {
        auto& self = *static_cast<FakeUpload*>(ctx);
        ++self.ends;
        out.write(R"({"ok":true})");
    }
    static void cancel(void* ctx, Server::SessionId) noexcept { ++static_cast<FakeUpload*>(ctx)->cancels; }
};

class HttpsUpload : public HttpsFairness {
protected:
    static constexpr std::size_t upload_size = 64 * 1024 + 123;

    void SetUp() override {
        HttpsFairness::SetUp();
        server.set_upload({.context = &upload, .prefix = "/upload/", .begin = &FakeUpload::begin,
                           .data = &FakeUpload::data, .end = &FakeUpload::end, .cancel = &FakeUpload::cancel});
        for (std::size_t i = 0; i < body.size(); ++i) {
            body[i] = static_cast<char>(i * 13 + (i >> 9));
        }
    }
    Client& start(std::string_view path, std::string_view extra = "") {
        Client& c = add_client();
        c.request = "POST " + std::string(path) + " HTTP/1.1\r\nHost: fcu.local\r\nOrigin: https://fcu.local\r\n" +
                    std::string(extra) + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        return c;
    }
    /// Runs until the client is done; the most body bytes the handler got in one pass.
    std::size_t run(Client& c) {
        std::size_t most = 0, before = upload.received.size();
        for (int i = 0; i < 20'000 && c.state != Client::State::Done && !c.peer.reset && !c.peer.fin; ++i) {
            pass();
            most = std::max(most, upload.received.size() - before);
            before = upload.received.size();
        }
        for (int i = 0; i < 50; ++i) {
            pass();  // the FIN of a closing connection
        }
        return most;
    }
    std::string body = std::string(upload_size, '\0');
    FakeUpload upload;
};

TEST_F(HttpsUpload, BodyStreamsToTheHandlerInBoundedSteps) {
    Client& c = start("/upload/firmware", "Cookie: s=ok\r\n");
    const std::size_t most = run(c);
    ASSERT_EQ(c.state, Client::State::Done) << c.response;
    EXPECT_EQ(c.response.rfind("HTTP/1.1 200 OK", 0), 0u) << c.response;
    EXPECT_EQ(c.response.substr(c.response.find("\r\n\r\n") + 4), R"({"ok":true})");
    EXPECT_EQ(upload.path, "/upload/firmware");
    EXPECT_EQ(upload.cookie, "s=ok");
    EXPECT_EQ(upload.length, upload_size);
    ASSERT_EQ(upload.received.size(), upload_size);
    EXPECT_EQ(std::memcmp(upload.received.data(), body.data(), upload_size), 0);
    EXPECT_EQ(upload.ends, 1);
    EXPECT_EQ(upload.cancels, 0);
    EXPECT_LE(most, HttpsServerConfig{}.upload_quantum_bytes);  // one step per pass, bounded
    EXPECT_EQ(server.tls_failures(), 0u);
}

// The fairness rule for uploads (service.hpp): the body is background work, so a request that
// arrives while an upload streams is answered in the same pass.
TEST_F(HttpsUpload, RequestIsAnsweredWhileAnUploadStreams) {
    connect(echo_peer, echo_port);
    Client& c = start("/upload/firmware");
    for (int i = 0; i < 20'000 && upload.received.size() < 16 * 1024; ++i) {
        pass();
    }
    ASSERT_GE(upload.received.size(), 16u * 1024) << "window " << c.peer.window << " in flight " << (c.peer.snd_nxt - c.peer.snd_una)
        << " out " << c.out.size() << " written " << c.written << " state " << int(c.state);
    ASSERT_LT(upload.received.size(), upload_size);
    for (int round = 0; round < 3; ++round) {
        const std::vector<Sent> sent = echo_round_trip();
        const bool answered = std::ranges::any_of(sent, [](const Sent& s) { return s.src_port == echo_port && s.payload > 0; });
        EXPECT_TRUE(answered) << "round " << round;
    }
    run(c);
    EXPECT_EQ(upload.received.size(), upload_size);
    EXPECT_EQ(upload.ends, 1);
}

TEST_F(HttpsUpload, RefusalAnswersAtOnceAndClosesWithoutReadingTheBody) {
    Client& c = start("/upload/refuse");
    run(c);
    EXPECT_EQ(c.response.rfind("HTTP/1.1 401 Unauthorized", 0), 0u) << c.response;
    EXPECT_NE(c.response.find("Connection: close"), std::string::npos);
    EXPECT_TRUE(upload.received.empty());
    EXPECT_EQ(upload.ends, 0);
    EXPECT_TRUE(c.peer.fin);
}

TEST_F(HttpsUpload, HandlerStopsTheBodyInTheMiddle) {
    upload.stop_after = 10'000;
    Client& c = start("/upload/firmware");
    run(c);
    EXPECT_EQ(c.response.rfind("HTTP/1.1 422", 0), 0u) << c.response;
    EXPECT_LT(upload.received.size(), upload_size);
    EXPECT_EQ(upload.ends, 0);
    EXPECT_TRUE(c.peer.fin);
}

TEST_F(HttpsUpload, LargeBodiesElsewhereAre413AndCrossOriginUploads403) {
    Client& other = add_client();
    other.request = "POST /api/login HTTP/1.1\r\nHost: fcu.local\r\nContent-Length: 5000\r\n\r\n" + std::string(5000, 'x');
    run(other);
    EXPECT_EQ(other.response.rfind("HTTP/1.1 413", 0), 0u) << other.response;
    Client& cross = add_client();
    cross.request = "POST /upload/firmware HTTP/1.1\r\nHost: fcu.local\r\nOrigin: https://evil.example\r\n"
                    "Content-Length: 5000\r\n\r\n" + std::string(5000, 'x');
    run(cross);
    EXPECT_EQ(cross.response.rfind("HTTP/1.1 403", 0), 0u) << cross.response;
    EXPECT_EQ(upload.begins, 0);
}

TEST_F(HttpsUpload, ConnectionLostDuringTheBodyCancels) {
    Client& c = start("/upload/firmware");
    for (int i = 0; i < 20'000 && upload.received.size() < 8 * 1024; ++i) {
        pass();
    }
    ASSERT_GE(upload.received.size(), 8u * 1024);
    c.out.clear();  // the browser tab closed: nothing more comes
    c.state = Client::State::Failed;
    for (int i = 0; i < 100; ++i) {
        pass();
    }
    EXPECT_EQ(upload.cancels, 0);  // a slow client is no lost client yet
    now += HttpsServerConfig{}.keep_alive_timeout_ms;
    for (int i = 0; i < 10; ++i) {
        pass();
    }
    EXPECT_EQ(upload.cancels, 1);
    EXPECT_EQ(upload.ends, 0);
    EXPECT_GE(server.timeouts(), 1u);
}

TEST_F(HttpsFairness, ParallelDownloadsCompleteByteExact) {
    for (int i = 0; i < 5; ++i) {
        add_client();
    }
    for (int i = 0; i < 20'000 && !all_done(); ++i) {
        pass();
    }
    expect_downloads_complete();
}

// A single-page app's client routes (/system, /power, ...) all get the app; /blob stays exact.
TEST_F(HttpsFairness, FallbackResourceServesEveryOtherPath) {
    add_client().path = "/system";
    add_client().path = "/power?tab=2";
    add_client();
    for (int i = 0; i < 20'000 && !all_done(); ++i) {
        pass();
    }
    ASSERT_TRUE(all_done());
    for (std::size_t i = 0; i < 2; ++i) {
        const std::string& r = clients[i]->response;
        EXPECT_EQ(r.rfind("HTTP/1.1 200 OK", 0), 0u) << r;
        EXPECT_NE(r.find("Content-Type: text/html"), std::string::npos);
        EXPECT_EQ(r.substr(r.find("\r\n\r\n") + 4), app_page);
    }
    const std::string& blob_response = clients[2]->response;
    EXPECT_EQ(blob_response.size() - (blob_response.find("\r\n\r\n") + 4), blob_size);
}

TEST_F(HttpsFairness, BulkAdmissionKeepsBuffersForInteractiveReplies) {
    for (int i = 0; i < 5; ++i) {
        add_client();
    }
    for (int i = 0; i < 20'000 && !all_done(); ++i) {
        pass();
    }
    expect_downloads_complete();
    EXPECT_LE(max_bulk_active, FairCfg::tcp_bulk_connections);
    // RX ring of the mock driver: none; the receive reserve and 2 windows (4 + FIN
    // each) may be in use - everything else stays free for interactive replies.
    EXPECT_GE(min_pool_available, FStack::rx_reserve);
}

TEST_F(HttpsFairness, RequestIsAnsweredBeforeTheNextDownloadRecord) {
    connect(echo_peer, echo_port);
    for (int i = 0; i < 5; ++i) {
        add_client();
    }
    // Run until all downloads are well under way.
    for (int i = 0; i < 20'000; ++i) {
        pass();
        bool sending = true;
        for (const auto& c : clients) {
            sending = sending && c->state == Client::State::Reading && c->response.size() > 20'000;
        }
        if (sending) {
            break;
        }
    }
    ASSERT_GT(stack.tcp().bulk_active(), 0u);
    for (int round = 0; round < 20 && !all_done(); ++round) {
        const auto frames = echo_round_trip();
        // The echo reply must leave before any download data of this pass.
        std::size_t echo_at = frames.size(), first_bulk = frames.size();
        for (std::size_t i = 0; i < frames.size(); ++i) {
            if (frames[i].src_port == echo_port && frames[i].payload != 0 && echo_at == frames.size()) {
                echo_at = i;
            }
            if (frames[i].src_port == https_port && frames[i].payload != 0 && first_bulk == frames.size()) {
                first_bulk = i;
            }
        }
        ASSERT_LT(echo_at, frames.size()) << "round " << round << ": no echo reply in the pass";
        EXPECT_LT(echo_at, first_bulk) << "round " << round << ": download data went out before the reply";
        for (int i = 0; i < 7; ++i) {
            pass();
        }
    }
    for (int i = 0; i < 20'000 && !all_done(); ++i) {
        pass();
    }
    expect_downloads_complete();
}

TEST_F(HttpsFairness, RequestIsAnsweredBeforePendingHandshakes) {
    connect(echo_peer, echo_port);
    for (int i = 0; i < 4 && !echo_peer.established; ++i) {
        pass();
    }
    // Three clients: SYN, then their ClientHellos arrive together with the request.
    for (int i = 0; i < 3; ++i) {
        add_client();
    }
    pass();  // SYN -> SYN-ACK; the clients queue ACK + ClientHello
    for (const auto& c : clients) {
        ASSERT_TRUE(c->peer.established);
        ASSERT_FALSE(driver.rx.empty());
    }
    // ACKs + ClientHellos + the request in one receive batch.
    const auto frames = echo_round_trip();
    std::size_t echo_at = frames.size(), first_flight = frames.size();
    for (std::size_t i = 0; i < frames.size(); ++i) {
        if (frames[i].src_port == echo_port && frames[i].payload != 0 && echo_at == frames.size()) {
            echo_at = i;
        }
        if (frames[i].src_port == https_port && frames[i].payload != 0 && first_flight == frames.size()) {
            first_flight = i;
        }
    }
    ASSERT_LT(echo_at, frames.size());
    EXPECT_LT(echo_at, first_flight) << "a handshake flight went out before the reply";
    for (int i = 0; i < 20'000 && !all_done(); ++i) {
        pass();
    }
    expect_downloads_complete();
}

// Slowloris (found by the FCU's black-box pentest): clients that connect and never finish the TLS
// handshake. Each holds a session for the handshake timeout (10 s), the first max_handshakes ones also
// a handshake turn - a client that reconnects every 10 s locked everyone else out of the web UI.
// A handshake older than handshake_evict_ms now gives way: its session to a new connection when all
// are taken (evictable()), its turn to a handshake that waits for one (drop_stale_handshake()).
TEST_F(HttpsFairness, SilentConnectionsGiveWayToANewClientWhenAllSessionsAreTaken) {
    for (int i = 0; i < 6; ++i) {
        add_silent_client();
    }
    for (int i = 0; i < 10; ++i) {
        pass();
    }
    Client& early = add_silent_client();  // all six sessions taken by young handshakes: refused
    for (int i = 0; i < 10; ++i) {
        pass();
    }
    EXPECT_TRUE(early.peer.reset) << "a handshake younger than handshake_evict_ms was evicted";

    now += 2'500;  // the silent ones are now older than handshake_evict_ms (2 s)
    Client& late = add_client();
    for (int i = 0; i < 3'000 && late.state != Client::State::Done; ++i) {
        pass();
    }
    EXPECT_EQ(late.state, Client::State::Done) << "the new client did not get a session";
    EXPECT_GE(server.evictions(), 1u);
}

TEST_F(HttpsFairness, SilentConnectionsGiveUpTheirHandshakeTurn) {
    for (int i = 0; i < 2; ++i) {  // max_handshakes = 2: both turns, sessions are still free
        add_silent_client();
    }
    for (int i = 0; i < 10; ++i) {
        pass();
    }
    now += 2'500;
    Client& c = add_client();
    for (int i = 0; i < 3'000 && c.state != Client::State::Done; ++i) {  // 3 s, the holders' timeout is 10 s
        pass();
    }
    EXPECT_EQ(c.state, Client::State::Done) << "the new handshake waited for the silent ones' timeout";
    EXPECT_GE(server.stale_handshakes(), 1u);
    EXPECT_EQ(server.evictions(), 0u);
}

// A failed handshake must send its fatal alert and end with FIN. The combination: wolfSSL
// queues the alert, the server aborted the connection (RST) in the same step, and Windows'
// TCP drops received but unread data when the RST arrives - tlsfuzzer against the FCU saw
// "Unexpected closure from peer" instead of the alert in 44 of 57 TLS 1.3 scripts.
TEST_F(HttpsFairness, FailedHandshakeSendsItsAlertAndClosesWithFin) {
    Client& c = add_silent_client();  // raw bytes instead of a wolfSSL client
    for (int i = 0; i < 5; ++i) {
        pass();
    }
    ASSERT_TRUE(c.peer.established);
    // a TLS record with a ClientHello of one byte: decode_error (RFC 8446 6.2)
    const std::array<std::byte, 10> hello{std::byte{0x16}, std::byte{0x03}, std::byte{0x01}, std::byte{0x00},
                                          std::byte{0x05}, std::byte{0x01}, std::byte{0x00}, std::byte{0x00},
                                          std::byte{0x01}, std::byte{0x00}};
    send(c.peer, hello);
    for (int i = 0; i < 20 && !c.peer.fin && !c.peer.reset; ++i) {
        pass();
    }
    EXPECT_FALSE(c.peer.reset) << "the connection was reset: the peer's stack may drop the alert";
    EXPECT_TRUE(c.peer.fin);
    ASSERT_GE(c.peer.rx.size(), 7u) << "no alert record";
    EXPECT_EQ(c.peer.rx[0], std::byte{0x15});  // content type alert
    EXPECT_EQ(c.peer.rx[5], std::byte{2});     // level fatal
    EXPECT_EQ(server.handshake_failures(), 1u);
}

TEST_F(HttpsFairness, RuntimeMeasuresStepsAndSleepsOnlyWhenIdle) {
    std::uint32_t fake_cycles = 0;
    static std::uint32_t* counter = nullptr;
    counter = &fake_cycles;
    runtime.set_cycle_counter([]() noexcept { return *counter += 10; });
    add_client();
    bool was_busy = false;
    for (int i = 0; i < 20'000 && !all_done(); ++i) {
        pass();
        was_busy = was_busy || runtime.busy();
        if (runtime.busy()) {
            EXPECT_EQ(runtime.sleep_ms(0, now), 0u);
        }
    }
    expect_downloads_complete();
    EXPECT_TRUE(was_busy);
    EXPECT_GT(runtime.stats(0).steps, 0u);           // https
    EXPECT_GT(runtime.stats(0).max_step_cycles, 0u);
    EXPECT_EQ(runtime.stats(1).steps, 0u);           // Modbus has no background work
    for (int i = 0; i < 100; ++i) {
        pass();
    }
    EXPECT_FALSE(runtime.busy());
    EXPECT_GT(runtime.sleep_ms(0, now), 0u);
}

// ---- API hook (login, sessions) ------------------------------------------------------------------

/// A fake login: POST /api/login takes three background steps; the upgrade needs cookie s=ok.
struct FakeApi {
    int begins = 0, steps = 0, cancels = 0;
    std::string body, method, cookie;
    InterfaceId interface = any_interface;
    IpAddress peer{};

    static Server::ApiResult begin(void* ctx, const Server::ApiRequest& r, Server::ApiResponse& out) noexcept {
        auto& self = *static_cast<FakeApi*>(ctx);
        ++self.begins;
        self.body = std::string(r.body);
        self.method = std::string(r.method);
        self.interface = r.interface;
        self.peer = r.peer;
        if (r.path == "/api/login") {
            return Server::ApiResult::Pending;
        }
        if (r.path == "/api/locked") {
            out.status = "429 Too Many Requests";
            out.retry_after_s = 30;
            return Server::ApiResult::Done;
        }
        out.status = "404 Not Found";
        out.write("{}");
        return Server::ApiResult::Done;
    }
    static Server::ApiResult step(void* ctx, Server::SessionId, Server::ApiResponse& out) noexcept {
        auto& self = *static_cast<FakeApi*>(ctx);
        if (++self.steps < 3) {
            return Server::ApiResult::Pending;
        }
        out.set_cookie("s=ok; HttpOnly; Secure; SameSite=Strict; Path=/");
        out.write(R"({"role":"admin"})");
        return Server::ApiResult::Done;
    }
    static void cancel(void* ctx, Server::SessionId) noexcept { ++static_cast<FakeApi*>(ctx)->cancels; }
    static bool authorize(void* ctx, const Server::ApiRequest& r) noexcept {
        const auto c = r.header("Cookie");
        static_cast<FakeApi*>(ctx)->cookie = c ? std::string(*c) : "";
        return c && *c == "s=ok";
    }
};

class HttpsApi : public HttpsFairness {
protected:
    void SetUp() override {
        HttpsFairness::SetUp();
        server.set_api({.context = &api, .prefix = "/api/", .begin = &FakeApi::begin, .step = &FakeApi::step,
                        .cancel = &FakeApi::cancel, .authorize_upgrade = &FakeApi::authorize});
    }
    std::string run(const std::string& request) { return run_client(request).response; }
    Client& run_client(const std::string& request) {
        Client& c = add_client();
        c.request = request;
        for (int i = 0; i < 5'000 && c.state != Client::State::Done && !c.peer.reset; ++i) {
            pass();
        }
        return c;
    }
    static std::string upgrade(std::string_view extra) {
        return "GET /ws HTTP/1.1\r\nHost: fcu.local\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" +
               std::string(extra) + "\r\n";
    }
    FakeApi api;
};

TEST_F(HttpsApi, PostWithBodyRunsAsBackgroundStepsAndSetsTheCookie) {
    const std::string body = R"({"user":"admin","password":"secret"})";
    const std::string r = run("POST /api/login HTTP/1.1\r\nHost: fcu.local\r\nOrigin: https://fcu.local\r\n"
                              "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
                              "\r\nConnection: close\r\n\r\n" + body);
    EXPECT_EQ(r.rfind("HTTP/1.1 200 OK", 0), 0u) << r;
    EXPECT_NE(r.find("Set-Cookie: s=ok; HttpOnly; Secure; SameSite=Strict; Path=/\r\n"), std::string::npos) << r;
    EXPECT_NE(r.find("Cache-Control: no-store"), std::string::npos);
    EXPECT_EQ(r.substr(r.find("\r\n\r\n") + 4), R"({"role":"admin"})");
    EXPECT_EQ(api.body, body);
    EXPECT_EQ(api.method, "POST");
    EXPECT_EQ(api.steps, 3);
    EXPECT_EQ(api.interface, eth);  // the TCP connection knows where it came in
    EXPECT_EQ(api.peer, peer_ip);
    EXPECT_GT(runtime.stats(0).steps, 0u);
    EXPECT_EQ(server.activity()[eth].received, 1u);
    EXPECT_EQ(server.activity()[eth].sent, 1u);
    EXPECT_EQ(server.activity()[eth].errors, 0u);
    EXPECT_EQ(server.activity()[eth].peer, peer_ip);
}

TEST_F(HttpsApi, TracesRequestsWithoutQueryAndBody) {
    test::TraceLog log;
    server.set_trace(log.sink());
    (void)run("GET /nothing?token=secret HTTP/1.1\r\nHost: fcu.local\r\nConnection: close\r\n\r\n");
    const std::string body = R"({"user":"admin","password":"secret"})";
    (void)run("POST /api/login HTTP/1.1\r\nHost: fcu.local\r\nContent-Length: " + std::to_string(body.size()) +
              "\r\nConnection: close\r\n\r\n" + body);
    const auto e = log.take();
    ASSERT_EQ(e.size(), 2u);
    EXPECT_EQ(e[0].op.interface, eth);
    EXPECT_EQ(e[0].op.peer, rtos::net::IpAddress{peer_ip});
    EXPECT_EQ(e[0].detail, "GET");
    EXPECT_EQ(e[0].text, "/nothing");
    EXPECT_EQ(e[1].detail, "POST");
    EXPECT_EQ(e[1].text, "/api/login");
    EXPECT_EQ(e[1].op.status, 200u);
    EXPECT_FALSE(e[1].op.error);
}

TEST_F(HttpsApi, CrossOriginPostIsRefusedBeforeTheHandler) {
    const std::string r = run("POST /api/login HTTP/1.1\r\nHost: fcu.local\r\nOrigin: https://evil.example\r\n"
                              "Content-Length: 2\r\nConnection: close\r\n\r\n{}");
    EXPECT_EQ(r.rfind("HTTP/1.1 403", 0), 0u) << r;
    EXPECT_EQ(api.begins, 0);
}

TEST_F(HttpsApi, ChunkedOrDoubleLengthBodiesAreRefused) {
    EXPECT_EQ(run("POST /api/login HTTP/1.1\r\nHost: fcu.local\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n")
                  .rfind("HTTP/1.1 400", 0), 0u);
    EXPECT_EQ(run("POST /api/login HTTP/1.1\r\nHost: fcu.local\r\nContent-Length: 2\r\nContent-Length: 3\r\n\r\n{}")
                  .rfind("HTTP/1.1 400", 0), 0u);
    EXPECT_EQ(api.begins, 0);
}

TEST_F(HttpsApi, OtherMethodsOnTheApiAre405AndPostElsewhereToo) {
    EXPECT_EQ(run("DELETE /api/session HTTP/1.1\r\nHost: fcu.local\r\nConnection: close\r\n\r\n").rfind("HTTP/1.1 405", 0), 0u);
    EXPECT_EQ(run("POST /blob HTTP/1.1\r\nHost: fcu.local\r\nContent-Length: 0\r\nConnection: close\r\n\r\n").rfind("HTTP/1.1 405", 0), 0u);
    EXPECT_EQ(run("GET /api/nothing HTTP/1.1\r\nHost: fcu.local\r\nConnection: close\r\n\r\n").rfind("HTTP/1.1 404", 0), 0u);
}

// A small response leaves in one TLS record: header and body together (tlsfuzzer's probes
// expect a single application data record before close_notify, as from openssl s_server -www).
TEST_F(HttpsApi, SmallResponsesLeaveInOneRecord) {
    const Client& error = run_client("POST /blob HTTP/1.0\r\nHost: fcu.local\r\nContent-Length: 0\r\n\r\n");
    EXPECT_EQ(error.response.rfind("HTTP/1.1 405", 0), 0u) << error.response;
    EXPECT_EQ(error.response.substr(error.response.find("\r\n\r\n") + 4), "405 Method Not Allowed");
    EXPECT_EQ(error.reads.size(), 1u);
    const Client& api_reply = run_client("GET /api/nothing HTTP/1.1\r\nHost: fcu.local\r\nConnection: close\r\n\r\n");
    EXPECT_EQ(api_reply.response.substr(api_reply.response.find("\r\n\r\n") + 4), "{}");
    EXPECT_EQ(api_reply.reads.size(), 1u);
}

TEST_F(HttpsApi, WebSocketUpgradeNeedsTheHandlersConsentAfterTheOriginCheck) {
    EXPECT_EQ(run(upgrade("Origin: https://fcu.local\r\n")).rfind("HTTP/1.1 401", 0), 0u);
    EXPECT_EQ(api.cookie, "");
    EXPECT_EQ(run(upgrade("Origin: https://fcu.local\r\nCookie: s=forged\r\n")).rfind("HTTP/1.1 401", 0), 0u);
    // a foreign page with a valid cookie: the Origin check comes first
    EXPECT_EQ(run(upgrade("Origin: https://evil.example\r\nCookie: s=ok\r\n")).rfind("HTTP/1.1 403", 0), 0u);
    EXPECT_EQ(api.cookie, "s=forged");
}


// WebSocket sessions after the upgrade: masked client frames in, server frames out.
class HttpsWebSocket : public HttpsApi {
protected:
    Client& open_websocket() {
        Client& c = run_client(upgrade("Origin: https://fcu.local\r\nCookie: s=ok\r\n"));
        EXPECT_EQ(c.response.rfind("HTTP/1.1 101", 0), 0u) << c.response;
        c.response.clear();
        return c;
    }
    static std::vector<std::byte> frame(std::uint8_t first, std::span<const std::byte> payload) {
        std::vector<std::byte> f{static_cast<std::byte>(first), static_cast<std::byte>(0x80 | payload.size())};
        const std::array<std::byte, 4> mask{std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}};
        f.insert(f.end(), mask.begin(), mask.end());
        for (std::size_t i = 0; i < payload.size(); ++i) f.push_back(payload[i] ^ mask[i & 3]);
        return f;
    }
    void write(Client& c, std::span<const std::byte> data) {
        ASSERT_EQ(wolfSSL_write(c.ssl, data.data(), static_cast<int>(data.size())), static_cast<int>(data.size()));
    }
    /// Run the network, collect what the server sends (frames start with their opcode byte).
    std::string read(Client& c, int passes = 2'000) {
        std::string got;
        for (int i = 0; i < passes; ++i) {
            pass();
            std::array<char, 4096> buf{};
            int n = 0;
            while ((n = wolfSSL_read(c.ssl, buf.data(), static_cast<int>(buf.size()))) > 0) {
                got.append(buf.data(), static_cast<std::size_t>(n));
            }
        }
        return got;
    }
};

// Found with the Autobahn|Testsuite against the FCU (case 2.10, 13.12.2026): ten pings in one TLS
// record overflowed the session's queue of 4 frames, and the pongs that did not fit were
// dropped. The session now stops reading while its queue is full (back-pressure), and the
// application's echo of a message is never lost the same way.
TEST_F(HttpsWebSocket, BurstOfPingsGetsEveryPong) {
    Client& c = open_websocket();
    std::vector<std::byte> pings;
    for (int i = 0; i < 10; ++i) {
        const std::array<std::byte, 1> payload{static_cast<std::byte>('0' + i)};
        const auto f = frame(0x89, payload);
        pings.insert(pings.end(), f.begin(), f.end());
    }
    write(c, pings);
    const std::string got = read(c);
    std::string expected;
    for (int i = 0; i < 10; ++i) expected += std::string{"\x8a\x01"} + static_cast<char>('0' + i);
    EXPECT_EQ(got, expected);
    EXPECT_FALSE(c.peer.reset);
}

// Autobahn 6.x/7.x: a protocol error is answered with a close frame carrying the reason, and
// the connection ends with close_notify and FIN, not a reset.
TEST_F(HttpsWebSocket, InvalidUtf8IsClosedWith1007) {
    Client& c = open_websocket();
    write(c, frame(0x81, std::array{std::byte{0xed}, std::byte{0xa0}, std::byte{0x80}}));
    const std::string got = read(c);
    EXPECT_EQ(got, std::string("\x88\x02\x03\xef", 4));
    EXPECT_TRUE(c.peer.fin);
    EXPECT_FALSE(c.peer.reset);
}

/// The application's side of the WebSocket: echoes every message.
struct FakeWs {
    Server* server = nullptr;
    int opened = 0, closed = 0;
    std::vector<std::string> messages;
    static Server::WebSocketHandler handler(FakeWs& self) {
        return {&self, [](void* c, Server::SessionId) noexcept { ++static_cast<FakeWs*>(c)->opened; },
                [](void* c, Server::SessionId id, std::span<const std::byte> data, bool binary) noexcept {
                    auto& w = *static_cast<FakeWs*>(c);
                    w.messages.emplace_back(reinterpret_cast<const char*>(data.data()), data.size());
                    EXPECT_TRUE(w.server->send(id, data, binary));
                },
                [](void* c, Server::SessionId) noexcept { ++static_cast<FakeWs*>(c)->closed; }};
    }
};

/// The fixture's server has no WebSocket handler: this one has its own.
class HttpsWebSocketApp : public HttpsWebSocket {
protected:
    void SetUp() override {
        app.server = &server;
        ws = FakeWs::handler(app);
        std::destroy_at(&server);  // not started yet
        std::construct_at(&server, stack, tls, std::span<const HttpResource>(resources), "/ws", ws);
        HttpsWebSocket::SetUp();
    }
    FakeWs app;
};

TEST_F(HttpsWebSocketApp, MessagesReachTheApplicationAndTheCloseIsAnswered) {
    Client& c = open_websocket();
    EXPECT_EQ(app.opened, 1);
    EXPECT_EQ(server.websocket_clients(), 1u);
    const std::string hello = "hello";
    write(c, frame(0x81, std::as_bytes(std::span(hello))));
    EXPECT_EQ(read(c, 50), "\x81\x05hello");  // a text frame comes back as text
    write(c, frame(0x82, std::as_bytes(std::span(hello))));
    EXPECT_EQ(read(c, 50), "\x82\x05hello");
    EXPECT_EQ(app.messages, (std::vector<std::string>{"hello", "hello"}));
    write(c, frame(0x88, std::array{std::byte{0x03}, std::byte{0xE8}}));  // close 1000
    EXPECT_EQ(read(c, 50), std::string("\x88\x02\x03\xE8", 4));
    EXPECT_TRUE(c.peer.fin);
    EXPECT_EQ(server.websocket_clients(), 0u);
}

/// A browser that vanished (laptop closed, cable pulled) must not hold its session: a ping after
/// ws_ping_interval_ms of silence, the end after ws_pong_timeout_ms without an answer.
TEST_F(HttpsWebSocketApp, SilentPeerIsPingedAndGivenUpWithoutAPong) {
    Client& c = open_websocket();
    now += 20'000;
    EXPECT_EQ(read(c, 5), std::string("\x89\x00", 2));
    write(c, frame(0x8A, {}));  // the pong
    EXPECT_EQ(read(c, 5), "");
    now += 11'000;  // longer than the pong timeout: the answered ping is over
    EXPECT_EQ(read(c, 5), "");
    EXPECT_EQ(server.websocket_clients(), 1u);
    now += 10'000;
    EXPECT_EQ(read(c, 5), std::string("\x89\x00", 2));
    EXPECT_FALSE(c.peer.reset);
    now += 10'000;  // no pong this time
    for (int i = 0; i < 5; ++i) {
        pass();
    }
    EXPECT_TRUE(c.peer.reset);
    EXPECT_EQ(server.dead_websockets(), 1u);
    EXPECT_EQ(server.websocket_clients(), 0u);
    EXPECT_EQ(app.closed, 1);
}

TEST_F(HttpsFairness, UnfinishedHandshakeAndIdleKeepAliveTimeOut) {
    Client& silent = add_silent_client();
    for (int i = 0; i < 10; ++i) {
        pass();
    }
    ASSERT_TRUE(silent.peer.established);
    now += 10'000;
    for (int i = 0; i < 5; ++i) {
        pass();
    }
    EXPECT_TRUE(silent.peer.reset);
    EXPECT_EQ(server.timeouts(), 1u);

    Client& idle = add_client();
    idle.request = "GET /page HTTP/1.1\r\nHost: fcu.local\r\n\r\n";  // keep-alive
    for (int i = 0; i < 3'000 && idle.state != Client::State::Done; ++i) {
        pass();
    }
    ASSERT_EQ(idle.state, Client::State::Done);
    for (int i = 0; i < 5; ++i) {
        pass();  // the client's last ACK is an event, too
    }
    now += 5'000;
    pass();
    EXPECT_FALSE(idle.peer.fin);
    now += 5'000;
    for (int i = 0; i < 5; ++i) {
        pass();
    }
    EXPECT_TRUE(idle.peer.fin) << "an orderly end, not a reset";
    EXPECT_FALSE(idle.peer.reset);
    EXPECT_EQ(server.timeouts(), 2u);
}

TEST_F(HttpsUpload, StalledUploadTimesOutAndCancels) {
    Client& c = add_client();
    c.request = "POST /upload/x HTTP/1.1\r\nHost: fcu.local\r\nContent-Length: 50000\r\n\r\n" + std::string(3'000, 'x');
    for (int i = 0; i < 3'000 && upload.received.size() < 3'000; ++i) {
        pass();
    }
    ASSERT_EQ(upload.received.size(), 3'000u);
    now += 10'000;
    for (int i = 0; i < 5; ++i) {
        pass();
    }
    EXPECT_TRUE(c.peer.reset);
    EXPECT_EQ(upload.cancels, 1);
    EXPECT_EQ(upload.ends, 0);
    EXPECT_EQ(server.timeouts(), 1u);
}

/// The web app is stored as Brotli only: a client that does not take it hears so.
TEST_F(HttpsApi, CompressedResourcesNeedTheClientsConsent) {
    resources[0] = {"/app", "text/html", "br", std::as_bytes(std::span(app_page.data(), app_page.size()))};
    const auto get = [&](std::string_view path, std::string_view header) {
        return run("GET " + std::string(path) + " HTTP/1.1\r\nHost: fcu.local\r\nConnection: close\r\n" +
                   std::string(header) + "\r\n");
    };
    const std::string r = get("/app", "Accept-Encoding: gzip, br\r\n");
    EXPECT_EQ(r.rfind("HTTP/1.1 200", 0), 0u) << r;
    EXPECT_NE(r.find("Content-Encoding: br\r\n"), std::string::npos);
    EXPECT_EQ(get("/app", "Accept-Encoding: gzip\r\n").rfind("HTTP/1.1 406", 0), 0u);
    EXPECT_EQ(get("/app", "").rfind("HTTP/1.1 406", 0), 0u);
    EXPECT_EQ(get("/nothing", "").rfind("HTTP/1.1 404", 0), 0u);  // no "*" resource now
}

TEST_F(HttpsApi, RetryAfterIsSentWithTheRefusal) {
    const std::string r = run("GET /api/locked HTTP/1.1\r\nHost: fcu.local\r\nConnection: close\r\n\r\n");
    EXPECT_EQ(r.rfind("HTTP/1.1 429", 0), 0u) << r;
    EXPECT_NE(r.find("\r\nRetry-After: 30\r\n"), std::string::npos) << r;
}
}  // namespace
