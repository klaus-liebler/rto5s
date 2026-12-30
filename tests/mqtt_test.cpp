// SPDX-License-Identifier: MIT
//
// MQTT: the packet codec, the client against a scripted broker (the peer of the stack fixture), and
// registers as topics.
#include <algorithm>
#include <array>
#include <map>
#include <string>
#include <vector>

#include "net_grant.hpp"
#include "net_fixture.hpp"
#include "trace_fixture.hpp"
#include "rtos/net/mqtt_client.hpp"
#include "rtos/net/mqtt_registers.hpp"

namespace {

using namespace test;
using namespace std::string_literals;
namespace mqtt = rtos::mqtt;

static_assert(parse_ipv4("192.168.77.1") == peer_ip);
static_assert(parse_ipv4("0.0.0.0") == Ipv4Address::any() && parse_ipv4("255.255.255.255") == Ipv4Address::broadcast());

TEST(Ipv4Text, RefusesEverythingElse) {
    for (const char* text : {"", "1", "1.2.3", "1.2.3.", ".1.2.3", "1..2.3", "1.2.3.4.", "1.2.3.4.5", "256.1.1.1", "01.2.3.4", "1.2.3.4 ",
                             "1.2.3.x", "broker", "99999999999.1.1.1", "-1.2.3.4"}) {
        EXPECT_FALSE(parse_ipv4(text)) << text;
    }
}

// ---- codec --------------------------------------------------------------------------------------

template <class Encode>
std::string encoded(Encode encode) {
    std::array<std::byte, 512> out{};
    const std::size_t n = encode(std::span(out));
    for (std::size_t k = 0; k < n; ++k) {
        EXPECT_EQ(encode(std::span(out).first(k)), 0u);  // all or nothing
    }
    EXPECT_EQ(encode(std::span(out).first(n)), n);
    return {reinterpret_cast<const char*>(out.data()), n};
}

TEST(MqttPacket, Connect) {
    EXPECT_EQ(encoded([](auto out) { return mqtt::encode_connect(out, {.client_id = "fcu"}); }), "\x10\x0F\0\4MQTT\4\2\0\x1E\0\3fcu"s);
    const mqtt::ConnectOptions all{.client_id = "c", .user = "u", .password = "pw", .keep_alive_s = 300,
                                   .will = {.topic = "t", .payload = "off", .retain = true}};
    EXPECT_EQ(encoded([&](auto out) { return mqtt::encode_connect(out, all); }),
              "\x10\x1C\0\4MQTT\4\xE6\1\x2C\0\1c\0\1t\0\3off\0\1u\0\2pw"s);
    // a password without a user name is not allowed (3.1.2.9)
    EXPECT_EQ(encoded([](auto out) { return mqtt::encode_connect(out, {.client_id = "c", .password = "pw"}); }),
              "\x10\x0D\0\4MQTT\4\2\0\x1E\0\1c"s);
}

TEST(MqttPacket, TheOthers) {
    EXPECT_EQ(encoded([](auto out) { return mqtt::encode_publish(out, {.topic = "a/b", .payload = "12", .retain = true}); }), "\x31\7\0\3a/b12"s);
    EXPECT_EQ(encoded([](auto out) { return mqtt::encode_subscribe(out, 0x1234, "a/#"); }), "\x82\x08\x12\x34\0\3a/#\1"s);
    EXPECT_EQ(encoded([](auto out) { return mqtt::encode_puback(out, 7); }), "\x40\2\0\7"s);
    EXPECT_EQ(encoded([](auto out) { return mqtt::encode_empty(out, mqtt::PacketType::Pingreq); }), "\xC0\0"s);
    const std::string long_text(200, 'x');  // two length bytes
    EXPECT_EQ(encoded([&](auto out) { return mqtt::encode_publish(out, {.topic = "t", .payload = long_text}); }), "\x30\xCB\1\0\1t"s + long_text);
}

TEST(MqttPacket, FixedHeader) {
    const auto parse = [](const std::string& s) { return mqtt::parse_header(as_bytes(s)); };
    for (const std::string& part : {""s, "\x30"s, "\x30\x80"s, "\x30\xFF\xFF\xFF"s}) {
        ASSERT_TRUE(parse(part));
        EXPECT_EQ(parse(part)->size, 0);
    }
    EXPECT_EQ(parse("\x32\xCB\1"s)->remaining, 203u);
    EXPECT_EQ(parse("\x32\xCB\1"s)->size, 3);
    EXPECT_EQ(parse("\x32\xCB\1"s)->flags, 2);
    EXPECT_EQ(parse("\x30\xFF\xFF\xFF\x7F"s)->remaining, 268'435'455u);
    EXPECT_FALSE(parse("\x30\xFF\xFF\xFF\xFF"s));
    EXPECT_FALSE(parse("\x30\xFF\xFF\xFF\xFF\1"s));
}

TEST(MqttPacket, ParsesPublish) {
    const auto parse = [](std::uint8_t flags, const std::string& s) { return mqtt::parse_publish(flags, as_bytes(s)); };
    const std::string body = "\0\3a/b\0\7xy"s;
    const auto p = parse(3, body);
    ASSERT_TRUE(p);
    EXPECT_EQ(p->message.topic, "a/b");
    EXPECT_EQ(p->message.payload, "xy");
    EXPECT_EQ(p->packet_id, 7);
    EXPECT_TRUE(p->message.retain);
    EXPECT_EQ(parse(0, "\0\1t"s)->message.payload, "");
    EXPECT_FALSE(parse(4, body));              // QoS 2
    EXPECT_FALSE(parse(6, body));              // reserved
    EXPECT_FALSE(parse(2, "\0\1t\0\0"s));      // packet ID 0
    EXPECT_FALSE(parse(2, "\0\1t\0"s));
    EXPECT_FALSE(parse(0, "\0\0x"s));          // no topic
    EXPECT_FALSE(parse(0, "\0\2t"s));
    EXPECT_FALSE(parse(0, "\0"s));
}

// ---- a broker at the peer -----------------------------------------------------------------------

struct Packet {
    mqtt::PacketType type;
    std::string body;
};

/// Speaks TCP and splits what the client sends into packets.
class BrokerTest : public NetTest {
protected:
    static constexpr std::uint16_t port = 1883;
    BrokerTest() { dns.start(granted(dns)); }
    DnsResolver<TestStack> dns{stack};
    std::uint16_t client_port = 0;
    std::uint32_t expected = 0;  // next byte from the client
    std::string stream;
    std::size_t segments = 0;    // with data
    int syns = 0, fins = 0, resets = 0;
    bool acknowledge = true;

    /// Takes the frames sent so far, answers a SYN, acknowledges data; returns the packets.
    std::vector<Packet> packets() {
        for (bool more = true; more;) {
            more = false;
            for (const Frame& f : sent()) {
                if (f.ethertype() != ethertype_ipv4 || f.ip_protocol() != ip_proto_tcp) {
                    continue;
                }
                if (f.flags() & tcp_flag::syn) {
                    ++syns;
                    client_port = load_be16(f.l4());
                    expected = f.seq() + 1;
                    stream.clear();
                    if (answer_syn) {
                        deliver(tcp(port, client_port, peer_seq++, expected, tcp_flag::syn | tcp_flag::ack, {}, 8192, 1460));
                        more = true;
                    }
                    continue;
                }
                fins += (f.flags() & tcp_flag::fin) != 0;
                resets += (f.flags() & tcp_flag::rst) != 0;
                if (!f.tcp_payload().empty() && f.seq() == expected) {
                    ++segments;
                    stream += f.tcp_payload();
                    expected += static_cast<std::uint32_t>(f.tcp_payload().size());
                    if (acknowledge) {
                        deliver(tcp(port, client_port, peer_seq, expected, tcp_flag::ack));
                        more = true;
                    }
                }
            }
        }
        std::vector<Packet> out;
        for (;;) {
            const auto h = mqtt::parse_header(as_bytes(stream));
            if (!h || h->size == 0 || stream.size() < h->size + h->remaining) {
                return out;
            }
            out.push_back({h->type, stream.substr(h->size, h->remaining)});
            stream.erase(0, h->size + h->remaining);
        }
    }

    void reply(const std::string& bytes) {
        deliver(tcp(port, client_port, peer_seq, expected, tcp_flag::ack | tcp_flag::psh, bytes));
        peer_seq += static_cast<std::uint32_t>(bytes.size());
    }
    void reply_publish(std::string_view topic, std::string_view payload, int id = 0, bool retain = false) {
        std::string body{static_cast<char>(topic.size() >> 8), static_cast<char>(topic.size())};
        body += topic;
        if (id != 0) {
            body += {static_cast<char>(id >> 8), static_cast<char>(id)};
        }
        body += payload;
        std::string header(1, static_cast<char>(0x30 | (id != 0 ? 2 : 0) | retain));
        std::size_t n = body.size();
        for (; n >= 0x80; n >>= 7) {
            header += static_cast<char>(n | 0x80);
        }
        reply(header + static_cast<char>(n) + body);
    }
    static inline const std::string connack = "\x20\2\0\0"s;

    bool answer_syn = true;
};

class MqttClientTest : public BrokerTest {
protected:
    using Client = MqttClient<TestStack, 64>;
    int online = 0;
    std::vector<std::pair<std::string, std::string>> messages;
    Client client{stack, dns,
                  {this, [](void* t) noexcept { ++static_cast<MqttClientTest*>(t)->online; },
                   [](void* t, const mqtt::Message& m) noexcept {
                       static_cast<MqttClientTest*>(t)->messages.emplace_back(m.topic, m.payload);
                   }}};

    std::vector<Packet> pass(std::uint32_t advance_ms = 0) {
        poll(advance_ms);
        dns.service();
        client.service();
        return packets();
    }
    void connect() {
        client.start(granted(client), {.host = "192.168.77.1", .connect = {.client_id = "c"}});
        (void)pass();
        const auto p = pass();
        ASSERT_EQ(p.size(), 1u);
        EXPECT_EQ(p[0].type, mqtt::PacketType::Connect);
        EXPECT_FALSE(client.online());
        reply(connack);
        ASSERT_TRUE(client.online());
        EXPECT_EQ(online, 1);
        segments = 0;
    }
};

TEST_F(MqttClientTest, PublishesInOneSegmentPerPass) {
    EXPECT_FALSE(client.publish({.topic = "a", .payload = "1"}));
    connect();
    EXPECT_TRUE(client.publish({.topic = "a", .payload = "1"}));
    EXPECT_TRUE(client.publish({.topic = "b", .payload = "2"}));
    EXPECT_TRUE(client.subscribe("c/#"));
    const auto p = pass();
    ASSERT_EQ(p.size(), 3u);
    EXPECT_EQ(p[1].body, "\0\1b2"s);
    EXPECT_EQ(p[2].type, mqtt::PacketType::Subscribe);
    EXPECT_EQ(segments, 1u);
}

TEST_F(MqttClientTest, WithoutRoomPublishFailsAsAWhole) {
    connect();
    acknowledge = false;
    const std::string text(1000, 'x');
    int accepted = 0;
    while (client.publish({.topic = "t", .payload = text})) {
        ASSERT_LT(++accepted, 10);
    }
    EXPECT_GE(accepted, 4);
    EXPECT_FALSE(client.publish({.topic = "t", .payload = std::string(1460, 'x')}));  // never fits
    std::size_t got = packets().size();
    acknowledge = true;
    deliver(tcp(port, client_port, peer_seq, expected, tcp_flag::ack));
    got += pass().size();
    got += pass().size();
    EXPECT_EQ(got, static_cast<std::size_t>(accepted));
    EXPECT_TRUE(client.publish({.topic = "t", .payload = text}));
}

TEST_F(MqttClientTest, ReceivesAndAcknowledges) {
    connect();
    reply_publish("a/b", "hello", 9);
    reply_publish("a/c", "");
    ASSERT_EQ(messages.size(), 2u);
    EXPECT_EQ(messages[0], std::pair("a/b"s, "hello"s));
    EXPECT_EQ(messages[1], std::pair("a/c"s, ""s));
    const auto p = pass();
    ASSERT_EQ(p.size(), 1u);
    EXPECT_EQ(p[0].type, mqtt::PacketType::Puback);
    EXPECT_EQ(p[0].body, "\0\x09"s);
}

TEST_F(MqttClientTest, PacketsMayBeSplitAnywhere) {
    connect();
    for (const char c : "\x30\5\0\1txy\x30\4\0\1uz"s) {
        reply(std::string(1, c));
    }
    ASSERT_EQ(messages.size(), 2u);
    EXPECT_EQ(messages[1], std::pair("u"s, "z"s));
}

// A message waits for room for its acknowledgment: without one the broker would stop sending.
TEST_F(MqttClientTest, NoMessageWithoutItsAcknowledgment) {
    connect();
    acknowledge = false;
    while (client.publish({.topic = "t", .payload = std::string(1401, 'x')})) {  // the small ones then leave 3 bytes
    }
    while (client.publish({.topic = "t", .payload = ""})) {
    }
    reply("\x32\5\0\1t\0\5"s);  // acknowledges nothing: packets() has not looked yet
    const auto before = messages.size();
    acknowledge = true;
    std::vector<Packet> p = pass();
    for (const Packet& more : pass()) {
        p.push_back(more);
    }
    EXPECT_EQ(before, 0u);
    EXPECT_EQ(messages.size(), 1u);
    EXPECT_EQ(std::ranges::count(p, mqtt::PacketType::Puback, &Packet::type), 1);
}

TEST_F(MqttClientTest, OversizedPacketsAreAcknowledgedAndSkipped) {
    connect();
    reply_publish("big", std::string(1000, 'x'), 3);
    reply_publish(std::string(300, 't'), "x");
    reply_publish("t", "next");
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_EQ(messages[0].second, "next");
    EXPECT_EQ(client.stats().oversized, 2u);
    const auto p = pass();
    ASSERT_EQ(p.size(), 1u);
    EXPECT_EQ(p[0].body, "\0\3"s);
}

TEST_F(MqttClientTest, PingsAndNoticesASilentBroker) {
    connect();
    EXPECT_TRUE(pass(14'000).empty());
    auto p = pass(1000);
    ASSERT_EQ(p.size(), 1u);
    EXPECT_EQ(p[0].type, mqtt::PacketType::Pingreq);
    reply("\xD0\0"s);
    EXPECT_EQ(pass(15'000).size(), 1u);
    EXPECT_TRUE(client.online());
    (void)pass(15'000);  // no answer
    EXPECT_EQ(client.state(), MqttState::Waiting);
    EXPECT_EQ(client.last_error(), MqttError::Timeout);
    EXPECT_EQ(resets, 1);
    EXPECT_EQ(client.stats().failures, 1u);
    EXPECT_EQ(client.stats().last_rx_ms, now - 30'000) << "the ping response";
    EXPECT_EQ(client.connection(), nullptr);
}

TEST_F(MqttClientTest, TracesTopicsAndTheConnection) {
    test::TraceLog log;
    client.set_trace(log.sink());
    connect();
    EXPECT_TRUE(client.publish({.topic = "a/b", .payload = "12"}));
    reply_publish("set/x", "7");
    (void)pass();
    (void)pass(30'000);  // pings are not traced
    (void)pass(30'000);  // no answer
    const auto e = log.take();
    ASSERT_EQ(e.size(), 4u);
    EXPECT_EQ(e[0].op.code, static_cast<int>(mqtt::PacketType::Connack));
    EXPECT_EQ(e[0].op.peer, rtos::net::IpAddress{peer_ip});
    EXPECT_EQ(e[1].op.code, static_cast<int>(mqtt::PacketType::Publish) | rtos::trace::mqtt_out);
    EXPECT_EQ(e[1].text, "a/b");
    EXPECT_EQ(e[1].detail, "12");
    EXPECT_EQ(e[2].op.code, static_cast<int>(mqtt::PacketType::Publish));
    EXPECT_EQ(e[2].text, "set/x");
    EXPECT_EQ(e[3].op.code, 0);
    EXPECT_TRUE(e[3].op.error);
    EXPECT_EQ(e[3].op.status, static_cast<std::uint32_t>(MqttError::Timeout));
}

TEST_F(MqttClientTest, ReconnectsWithGrowingPauses) {
    answer_syn = false;
    client.start(granted(client), {.host = "192.168.77.1", .connect = {.client_id = "c"}});
    (void)pass();
    for (const std::uint32_t pause : {1000u, 2000u, 4000u, 8000u, 16'000u, 32'000u, 64'000u, 64'000u}) {
        const int before = syns;
        deliver(tcp(port, client_port, 0, expected, tcp_flag::rst | tcp_flag::ack));  // refused
        EXPECT_EQ(client.last_error(), MqttError::Unreachable);
        const std::uint32_t wait = client.next_deadline() - now;
        EXPECT_GE(wait, pause);
        EXPECT_LT(wait, pause + 1000);
        (void)pass(wait - 1);
        EXPECT_EQ(syns, before);
        prime_arp();
        (void)pass(1);
        EXPECT_EQ(syns, before + 1);
    }
}

TEST_F(MqttClientTest, RefusedByTheBroker) {
    client.start(granted(client), {.host = "192.168.77.1", .connect = {.client_id = "c"}});
    (void)pass();
    (void)pass();
    reply("\x20\2\0\5"s);
    EXPECT_EQ(client.last_error(), MqttError::NotAuthorized);
    EXPECT_EQ(client.state(), MqttState::Waiting);
    EXPECT_EQ(online, 0);
}

TEST_F(MqttClientTest, NoAnswerToConnect) {
    client.start(granted(client), {.host = "192.168.77.1", .connect = {.client_id = "c"}});
    (void)pass();
    (void)pass();
    (void)pass(9'000);
    EXPECT_EQ(client.state(), MqttState::Handshake);
    (void)pass(1'000);
    EXPECT_EQ(client.last_error(), MqttError::Timeout);
}

TEST_F(MqttClientTest, MalformedPacketsEndTheConnection) {
    for (const std::string& bad : {"\x34\5\0\1t\0\1"s, "\x30\xFF\xFF\xFF\xFF\1"s, "\x30\1\0"s, "\x10\0"s, "\x20\2\0\0"s}) {
        online = 0;
        connect();
        reply(bad);
        EXPECT_EQ(client.last_error(), MqttError::Protocol);
    }
}

TEST_F(MqttClientTest, StopSaysGoodbye) {
    connect();
    EXPECT_TRUE(client.publish({.topic = "t", .payload = "last"}));
    client.stop();
    const auto p = pass();
    ASSERT_EQ(p.size(), 2u);
    EXPECT_EQ(p[1].type, mqtt::PacketType::Disconnect);
    EXPECT_EQ(fins, 1);
    EXPECT_EQ(resets, 0);
    EXPECT_EQ(client.next_deadline(), 0u);
    (void)pass(100'000);
    EXPECT_EQ(syns, 1);
}

TEST_F(MqttClientTest, BrokerClosesTheConnection) {
    connect();
    deliver(tcp(port, client_port, peer_seq, expected, tcp_flag::fin | tcp_flag::ack));
    (void)pass();
    EXPECT_EQ(client.last_error(), MqttError::ConnectionLost);
    EXPECT_EQ(client.state(), MqttState::Waiting);
}

TEST_F(MqttClientTest, ResolvesAName) {
    dns.set_servers(std::array{peer_ip});
    client.start(granted(client), {.host = "broker", .connect = {.client_id = "c"}});
    poll();
    client.service();
    EXPECT_EQ(client.state(), MqttState::Resolving);
    auto f = sent();
    ASSERT_EQ(f.size(), 1u);
    const std::string_view query = f[0].udp_payload();
    std::string answer(query);
    answer[2] = '\x81';
    answer[3] = '\x80';
    answer[7] = 1;
    answer += "\xC0\x0C\0\1\0\1\0\0\0\x3C\0\4\xC0\xA8\x4D\1"s;
    deliver(udp(53, f[0].udp_src_port(), as_bytes(answer)));
    EXPECT_EQ(client.state(), MqttState::Connecting);
    EXPECT_EQ(pass().size() + pass().size(), 1u);
}

TEST_F(MqttClientTest, UnknownNameAndNoServerAreRetried) {
    client.start(granted(client), {.host = "broker", .connect = {.client_id = "c"}});
    (void)pass();
    EXPECT_EQ(client.last_error(), MqttError::NoNetwork);
    dns.set_servers(std::array{peer_ip});
    (void)pass(2000);
    EXPECT_EQ(client.state(), MqttState::Resolving);
    for (int i = 0; i < 3; ++i) {
        (void)pass(2000);
    }
    EXPECT_EQ(client.last_error(), MqttError::UnknownHost);
}

// ---- registers as topics ------------------------------------------------------------------------

struct Registers final : rtos::modbus::RegisterMap {
    using Table = rtos::modbus::Table;
    using Exception = rtos::modbus::Exception;
    std::array<std::uint16_t, 8> holding{}, input{};
    bool refuse = false;
    int writes = 0;

    std::uint16_t size(Table) const noexcept override { return 8; }
    Exception read(Table t, std::uint16_t start, std::span<std::uint16_t> out) noexcept override {
        std::copy_n((t == Table::Holding ? holding : input).begin() + start, out.size(), out.begin());
        return Exception::None;
    }
    Exception write(std::uint16_t start, std::span<const std::uint16_t> values) noexcept override {
        if (refuse) {
            return Exception::IllegalDataAddress;
        }
        ++writes;
        std::ranges::copy(values, holding.begin() + start);
        return Exception::None;
    }
};

constexpr std::array<MqttVariable, 4> variables{{
    {.name = "Pwm", .table = Registers::Table::Holding, .address = 0, .writable = true},
    {.name = "Target", .table = Registers::Table::Holding, .address = 1, .words = 2, .is_signed = true, .writable = true},
    {.name = "Temperature", .table = Registers::Table::Input, .address = 0, .is_signed = true},
    {.name = "Count", .table = Registers::Table::Input, .address = 1, .words = 2},
}};
static_assert(valid_mqtt_variables(variables));
static_assert(!valid_mqtt_variables(std::array<MqttVariable, 2>{{{.name = "a"}, {.name = "a"}}}));
static_assert(!valid_mqtt_variables(std::array<MqttVariable, 1>{{{.name = "a/b"}}}));
static_assert(!valid_mqtt_variables(std::array<MqttVariable, 1>{{{.name = "a", .table = Registers::Table::Input, .writable = true}}}));

std::uint64_t unix_time = 0;

class MqttRegistersTest : public BrokerTest {
protected:
    using Gateway = MqttRegisters<TestStack, 4>;
    Registers map;
    Gateway gateway{stack, dns, map, variables, []() noexcept { return unix_time; }};

    /// What was published since: "topic payload", without the base.
    std::vector<std::string> pass(std::uint32_t advance_ms = 0) {
        std::vector<std::string> out;
        for (int i = 0; i < 3; ++i) {
            poll(i == 0 ? advance_ms : 0);
            gateway.service();
            for (const Packet& p : packets()) {
                if (p.type == mqtt::PacketType::Publish) {
                    const auto m = mqtt::parse_publish(0, as_bytes(p.body))->message;
                    EXPECT_TRUE(m.topic.starts_with("fab/fcu/"));
                    out.push_back(std::string(m.topic.substr(8)) + " " + std::string(m.payload));
                } else {
                    other.push_back(p);
                }
            }
        }
        return out;
    }
    void connect() {
        gateway.start(granted(gateway), {.client = {.host = "192.168.77.1", .connect = {.client_id = "c"}}, .base = "fab/fcu"});
        (void)pass();
        ASSERT_EQ(other.size(), 1u);
        other.clear();
        reply(connack);
    }
    std::vector<std::string> command(std::string_view topic, std::string_view payload, bool retain = false) {
        reply_publish("fab/fcu/" + std::string(topic), payload, 1, retain);
        return pass();
    }
    std::vector<Packet> other;
    using Lines = std::vector<std::string>;
};

TEST_F(MqttRegistersTest, AnnouncesItselfAndPublishesTheSelection) {
    gateway.select(0b0101);
    map.holding[0] = 7;
    map.input[0] = static_cast<std::uint16_t>(-5);
    connect();
    EXPECT_EQ(pass(), (Lines{"status online", R"(value/Pwm {"value":7})", R"(value/Temperature {"value":-5})"}));
    ASSERT_EQ(other.size(), 2u);
    EXPECT_EQ(other[0].body.substr(4), "fab/fcu/set/#\1");
    EXPECT_EQ(other[1].body.substr(4), "fab/fcu/get/#\1");
}

TEST_F(MqttRegistersTest, PublishesChangesOfSelectedVariablesOnly) {
    gateway.select(0b1000);
    connect();
    (void)pass();
    EXPECT_EQ(pass(1000), Lines{});
    map.input[1] = 0xFFFF;
    map.input[2] = 1;
    map.holding[0] = 1;
    unix_time = 1'700'000'000'123;
    EXPECT_EQ(pass(99), Lines{});
    EXPECT_EQ(pass(1), Lines{R"(value/Count {"value":4294901761,"time":1700000000123})"});
    unix_time = 0;
    EXPECT_EQ(pass(1000), Lines{});
    gateway.select(0b0001);  // a new one is published at once
    EXPECT_EQ(pass(), Lines{R"(value/Pwm {"value":1})"});
}

TEST_F(MqttRegistersTest, GetPublishesOnce) {
    connect();
    (void)pass();
    map.holding[0] = 3;
    EXPECT_EQ(command("get/Pwm", ""), Lines{R"(value/Pwm {"value":3})"});
    map.holding[0] = 4;
    EXPECT_EQ(pass(1000), Lines{});
    EXPECT_EQ(command("get", R"(["Count","Pwm"])").size(), 2u);
    EXPECT_EQ(command("get", "").size(), 4u);
    EXPECT_EQ(command("get/Nothing", ""), Lines{R"(error {"name":"Nothing","error":"unknown variable"})"});
    EXPECT_EQ(command("get", "7"), Lines{R"(error {"name":"","error":"expected an array of names"})"});
}

TEST_F(MqttRegistersTest, SetWrites) {
    connect();
    (void)pass();
    EXPECT_EQ(command("set/Pwm", "65535"), Lines{});
    EXPECT_EQ(map.holding[0], 65535);
    EXPECT_EQ(command("set/Pwm", "true"), Lines{});
    EXPECT_EQ(map.holding[0], 1);
    EXPECT_EQ(command("set/Target", R"({"value":-2})"), Lines{});
    EXPECT_EQ(map.holding[1], 0xFFFF);
    EXPECT_EQ(map.holding[2], 0xFFFE);
    EXPECT_EQ(command("set", R"({"Pwm":5,"Target":65537})"), Lines{});
    EXPECT_EQ(map.holding, (std::array<std::uint16_t, 8>{5, 1, 1}));
}

TEST_F(MqttRegistersTest, SetRefuses) {
    connect();
    (void)pass();
    const auto error = [](std::string_view name, std::string_view text) {
        return Lines{R"(error {"name":")" + std::string(name) + R"(","error":")" + std::string(text) + "\"}"};
    };
    EXPECT_EQ(command("set/Pwm", "65536"), error("Pwm", "value out of range"));
    EXPECT_EQ(command("set/Pwm", "-1"), error("Pwm", "value out of range"));
    EXPECT_EQ(command("set/Pwm", "\"1\""), error("Pwm", "value out of range"));
    EXPECT_EQ(command("set/Target", "2147483648"), error("Target", "value out of range"));
    EXPECT_EQ(command("set/Pwm", "on"), error("Pwm", "expected a number"));
    EXPECT_EQ(command("set/Pwm", "{}"), error("Pwm", "expected a number"));
    EXPECT_EQ(command("set/Temperature", "1"), error("Temperature", "read only"));
    EXPECT_EQ(command("set/X", "1"), error("X", "unknown variable"));
    EXPECT_EQ(command("set/Pwm", "1", true), error("Pwm", "retained command ignored"));
    EXPECT_EQ(command("set", R"({"Pwm":5,"Temperature":1})"), error("Temperature", "read only"));
    EXPECT_EQ(command("set", "5"), error("", "expected an object"));
    EXPECT_EQ(map.writes, 0);
    map.refuse = true;
    EXPECT_EQ(command("set/Pwm", "1"), error("Pwm", "write refused"));
}

TEST_F(MqttRegistersTest, StopAndWill) {
    gateway.start(granted(gateway), {.client = {.host = "192.168.77.1", .connect = {.client_id = "c"}}, .base = "fab/fcu"});
    (void)pass();
    ASSERT_EQ(other.size(), 1u);
    EXPECT_NE(other[0].body.find("\0\x0E" "fab/fcu/status\0\7offline"s), std::string::npos);
    reply(connack);
    (void)pass();
    gateway.stop();
    EXPECT_EQ(pass(), Lines{"status offline"});
    EXPECT_EQ(other.back().type, mqtt::PacketType::Disconnect);
}

// After a reconnect the broker knows nothing: everything selected is published again.
TEST_F(MqttRegistersTest, ReconnectPublishesTheSelectionAgain) {
    gateway.select(0b0001);
    connect();
    (void)pass();
    deliver(tcp(port, client_port, peer_seq, expected, tcp_flag::rst | tcp_flag::ack));
    (void)pass(2000);
    reply(connack);
    EXPECT_EQ(pass(), (Lines{"status online", R"(value/Pwm {"value":0})"}));
}

}  // namespace
