// SPDX-License-Identifier: EUPL-1.2
//
// BACnet encoding (rtos/bacnet/codec.hpp, npdu.hpp, apdu.hpp, bvll.hpp, types.hpp).
// The byte vectors are the encoding examples of ANSI/ASHRAE 135-2020 Clause 20.2 and the
// NPDU/BVLC layouts of Clause 6 and Annex J; the bacnet-stack tests they mirror are named.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <vector>

#include "rtos/bacnet/apdu.hpp"
#include "rtos/bacnet/bvll.hpp"
#include "rtos/bacnet/codec.hpp"
#include "rtos/bacnet/npdu.hpp"
#include "rtos/bacnet/types.hpp"

namespace {

using namespace rtos::bacnet;

std::vector<std::byte> bytes(std::initializer_list<int> v) {
    std::vector<std::byte> out;
    for (const int b : v) {
        out.push_back(static_cast<std::byte>(b));
    }
    return out;
}

template <class F>
std::vector<std::byte> encode(F&& f) {
    std::array<std::byte, 256> buf{};
    Writer w(buf);
    f(w);
    EXPECT_FALSE(w.overflow());
    return {w.data().begin(), w.data().end()};
}

// bacnet-stack: test/bacnet/bacdcode testBACDCodeUnsigned / Signed / Real / Double / ...
TEST(BacnetCodec, ApplicationTagsMatchClause20Examples) {
    EXPECT_EQ(encode([](Writer& w) { w.null(); }), bytes({0x00}));
    EXPECT_EQ(encode([](Writer& w) { w.boolean(false); }), bytes({0x10}));
    EXPECT_EQ(encode([](Writer& w) { w.boolean(true); }), bytes({0x11}));
    EXPECT_EQ(encode([](Writer& w) { w.unsigned_(72); }), bytes({0x21, 0x48}));
    EXPECT_EQ(encode([](Writer& w) { w.signed_(72); }), bytes({0x31, 0x48}));
    EXPECT_EQ(encode([](Writer& w) { w.real(72.0f); }), bytes({0x44, 0x42, 0x90, 0x00, 0x00}));
    EXPECT_EQ(encode([](Writer& w) { w.double_(72.0); }),
              bytes({0x55, 0x08, 0x40, 0x52, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}));
    const std::array<std::byte, 3> octets{std::byte{0x12}, std::byte{0x34}, std::byte{0xFF}};
    EXPECT_EQ(encode([&](Writer& w) { w.octet_string(octets); }), bytes({0x63, 0x12, 0x34, 0xFF}));
    std::vector<std::byte> text = bytes({0x75, 0x19, 0x00});
    for (const char c : std::string_view("This is a BACnet string!")) {
        text.push_back(static_cast<std::byte>(c));
    }
    EXPECT_EQ(encode([](Writer& w) { w.character_string("This is a BACnet string!"); }), text);
    BitString b;  // B'10101'
    b.set(0);
    b.set(2);
    b.set(4);
    EXPECT_EQ(encode([&](Writer& w) { w.bit_string(b); }), bytes({0x82, 0x03, 0xA8}));
    EXPECT_EQ(encode([](Writer& w) { w.enumerated(0); }), bytes({0x91, 0x00}));
    EXPECT_EQ(encode([](Writer& w) { w.date({91, 1, 17, 4}); }), bytes({0xA4, 0x5B, 0x01, 0x11, 0x04}));
    EXPECT_EQ(encode([](Writer& w) { w.time({17, 35, 45, 17}); }), bytes({0xB4, 0x11, 0x23, 0x2D, 0x11}));
    EXPECT_EQ(encode([](Writer& w) { w.object_id({ObjectType::AnalogInput, 15}); }),
              bytes({0xC4, 0x00, 0x00, 0x00, 0x0F}));
}

TEST(BacnetCodec, ContextTagsAndExtendedForms) {
    EXPECT_EQ(encode([](Writer& w) { w.context_unsigned(0, 256); }), bytes({0x0A, 0x01, 0x00}));
    EXPECT_EQ(encode([](Writer& w) { w.context_real(1, -33.3f); }), bytes({0x1C, 0xC2, 0x05, 0x33, 0x33}));
    EXPECT_EQ(encode([](Writer& w) { w.context_unsigned(33, 72); }), bytes({0xF9, 0x21, 0x48}));  // tag > 14
    EXPECT_EQ(encode([](Writer& w) { w.opening(0); w.closing(0); }), bytes({0x0E, 0x0F}));
    EXPECT_EQ(encode([](Writer& w) { w.opening(19); }), bytes({0xFE, 0x13}));
    EXPECT_EQ(encode([](Writer& w) { w.context_boolean(2, true); }), bytes({0x29, 0x01}));
}

TEST(BacnetCodec, IntegersUseTheShortestForm) {
    EXPECT_EQ(encode([](Writer& w) { w.signed_(-1); }), bytes({0x31, 0xFF}));
    EXPECT_EQ(encode([](Writer& w) { w.signed_(-128); }), bytes({0x31, 0x80}));
    EXPECT_EQ(encode([](Writer& w) { w.signed_(-129); }), bytes({0x32, 0xFF, 0x7F}));
    EXPECT_EQ(encode([](Writer& w) { w.signed_(128); }), bytes({0x32, 0x00, 0x80}));
    EXPECT_EQ(encode([](Writer& w) { w.signed_(INT32_MIN); }), bytes({0x34, 0x80, 0x00, 0x00, 0x00}));
    EXPECT_EQ(encode([](Writer& w) { w.unsigned_(0); }), bytes({0x21, 0x00}));
    EXPECT_EQ(encode([](Writer& w) { w.unsigned_(0x10000); }), bytes({0x23, 0x01, 0x00, 0x00}));
    EXPECT_EQ(encode([](Writer& w) { w.unsigned_(0xFFFF'FFFFu); }), bytes({0x24, 0xFF, 0xFF, 0xFF, 0xFF}));
}

TEST(BacnetCodec, LongStringsUseExtendedLength) {
    const std::string s(300, 'x');
    const auto e = encode([&](Writer& w) { w.character_string(s.substr(0, 252)); });
    EXPECT_EQ(e[0], std::byte{0x75});
    EXPECT_EQ(e[1], std::byte{253});  // 252 + character set
    std::array<std::byte, 400> buf{};
    Writer w(buf);
    w.character_string(s);
    ASSERT_FALSE(w.overflow());
    EXPECT_EQ(buf[1], std::byte{254});
    EXPECT_EQ(buf[2], std::byte{0x01});
    EXPECT_EQ(buf[3], std::byte{0x2D});  // 301
    Reader r(w.data());
    Value v;
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.text(), s);
    EXPECT_TRUE(r.done());
}

TEST(BacnetCodec, RoundTripOfEveryApplicationType) {
    BitString flags;
    flags.set(1);
    flags.count = 4;
    const auto e = encode([&](Writer& w) {
        w.null();
        w.boolean(true);
        w.unsigned_(4194303);
        w.signed_(-780);
        w.real(-1.5f);
        w.double_(3.25);
        w.character_string("Förderband");
        w.bit_string(flags);
        w.enumerated(98);
        w.date({126, 11, 28, 6});
        w.time({12, 0, 1, 99});
        w.object_id({ObjectType::NetworkPort, 1});
    });
    Reader r(e);
    Value v;
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.tag, AppTag::Null);
    ASSERT_TRUE(r.application(v));
    EXPECT_TRUE(v.boolean);
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.unsigned_value, 4194303u);
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.signed_value, -780);
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.real, -1.5f);
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.double_value, 3.25);
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.text(), "Förderband");
    EXPECT_EQ(v.charset, 0);
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.bit_string, flags);
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.unsigned_value, 98u);
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.date, (Date{126, 11, 28, 6}));
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.time, (Time{12, 0, 1, 99}));
    ASSERT_TRUE(r.application(v));
    EXPECT_EQ(v.object_id, (ObjectId{ObjectType::NetworkPort, 1}));
    EXPECT_TRUE(r.done());
}

TEST(BacnetCodec, ReaderRejectsTruncatedAndMalformedInput) {
    for (const auto& bad : {bytes({0x44, 0x42, 0x90}),         // real cut short
                            bytes({0x75, 0x19, 0x00, 0x41}),   // string longer than the data
                            bytes({0x21}),                     // unsigned without content
                            bytes({0x25, 0x06, 1, 2, 3, 4, 5, 6}),  // unsigned of 6 octets (> 32 bit)
                            bytes({0x1E}),                     // application tag 1 with opening LVT
                            bytes({0xD1, 0x00}),               // reserved application tag 13
                            bytes({0x82, 0x08, 0xFF}),         // bit string: 8 unused bits
                            bytes({0x55, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF})}) {  // 4 GB length
        Reader r(bad);
        Value v;
        EXPECT_FALSE(r.application(v));
        EXPECT_TRUE(r.failed());
    }
    // a context read of the wrong tag fails and poisons the reader
    const auto e = bytes({0x09, 0x05, 0x19, 0x55});
    Reader r(e);
    std::uint32_t x = 0;
    EXPECT_FALSE(r.context_unsigned(1, x));
    EXPECT_FALSE(r.context_unsigned(0, x));
}

TEST(BacnetCodec, SkipAndEnclosedHandleNesting) {
    const auto e = bytes({0x3E, 0x0E, 0x21, 0x01, 0x0F, 0x44, 0x42, 0x90, 0x00, 0x00, 0x3F, 0x49, 0x10});
    Reader r(e);
    std::span<const std::byte> inner;
    ASSERT_TRUE(r.enclosed(3, inner));
    EXPECT_EQ(inner.size(), 9u);
    std::uint32_t prio = 0;
    ASSERT_TRUE(r.context_unsigned(4, prio));
    EXPECT_EQ(prio, 16u);
    EXPECT_TRUE(r.done());
    const auto unbalanced = bytes({0x3E, 0x0E, 0x21, 0x01, 0x3F});
    Reader u(unbalanced);
    EXPECT_FALSE(u.enclosed(3, inner));
}

TEST(BacnetCodec, WriterNeverWritesPastItsBuffer) {
    std::array<std::byte, 8> buf{};
    std::array<std::byte, 12> guard{};
    guard.fill(std::byte{0xAA});
    Writer w{std::span(buf).first(4)};
    w.real(1.0f);  // 5 octets into 4: stops at the end, flags the overflow
    EXPECT_TRUE(w.overflow());
    w.u8(1);
    EXPECT_TRUE(w.overflow());
    EXPECT_EQ(w.size(), 4u);
    w.rewind(0);
    EXPECT_FALSE(w.overflow());
    w.unsigned_(1);
    EXPECT_EQ(w.size(), 2u);
    EXPECT_EQ(buf[4], std::byte{0});
}

TEST(BacnetCodec, DateTimeConversions) {
    // 2026-11-28 12:34:56.78 UTC is a Saturday
    const std::int64_t ms = 1'795'869'296'780;
    const DateTime t = to_date_time(ms);
    EXPECT_EQ(t.date, (Date{126, 11, 28, 6}));
    EXPECT_EQ(t.time, (Time{12, 34, 56, 78}));
    EXPECT_EQ(to_unix_ms(t), ms);
    EXPECT_EQ(to_date_time(0).date, (Date{70, 1, 1, 4}));  // 1970-01-01 was a Thursday
    // EU summer time 2026: 29 March 01:00 UTC .. 25 October 01:00 UTC
    EXPECT_FALSE(eu_summer_time(to_unix_ms({{126, 3, 29, 7}, {0, 59, 59, 0}})));
    EXPECT_TRUE(eu_summer_time(to_unix_ms({{126, 3, 29, 7}, {1, 0, 0, 0}})));
    EXPECT_TRUE(eu_summer_time(to_unix_ms({{126, 10, 25, 7}, {0, 59, 0, 0}})));
    EXPECT_FALSE(eu_summer_time(to_unix_ms({{126, 10, 25, 7}, {1, 0, 0, 0}})));
}

// bacnet-stack: test/bacnet/npdu testNPDU2 (DNET/DADR, SNET/SADR, hop count)
TEST(BacnetNpdu, DecodesRoutingInformation) {
    const auto n = bytes({0x01, 0x2C, 0x00, 0x05, 0x01, 0x07, 0x00, 0x06, 0x02, 0x0A, 0x0B, 0xFE, 0x10, 0x08});
    Npdu h;
    ASSERT_TRUE(decode_npdu(n, h));
    EXPECT_TRUE(h.has_destination);
    EXPECT_EQ(h.dnet, 5);
    EXPECT_EQ(h.dlen, 1);
    EXPECT_EQ(h.dadr[0], 7);
    EXPECT_TRUE(h.has_source);
    EXPECT_EQ(h.snet, 6);
    EXPECT_EQ(h.slen, 2);
    EXPECT_EQ(h.hop_count, 0xFE);
    EXPECT_TRUE(h.expecting_reply);
    EXPECT_EQ(h.payload.size(), 2u);
    EXPECT_FALSE(for_this_device(h, 0));
    EXPECT_TRUE(for_this_device(h, 5));
    const Address src = source_address(h, Address::ip(0, 0xC0A8'0001, 47808));
    EXPECT_EQ(src.net, 6);
    EXPECT_EQ(src.adr_len, 2);
    EXPECT_EQ(src.mac_len, 6);  // the router
}

TEST(BacnetNpdu, RejectsBadHeaders) {
    Npdu h;
    EXPECT_FALSE(decode_npdu(bytes({0x02, 0x00}), h));                    // version
    EXPECT_FALSE(decode_npdu(bytes({0x01, 0x40}), h));                    // reserved bit
    EXPECT_FALSE(decode_npdu(bytes({0x01, 0x20, 0x00, 0x05}), h));        // DNET cut short
    EXPECT_FALSE(decode_npdu(bytes({0x01, 0x08, 0xFF, 0xFF, 0x01, 0x01}), h));  // SNET = global
    EXPECT_FALSE(decode_npdu(bytes({0x01, 0x08, 0x00, 0x02, 0x00}), h));  // SLEN 0
}

TEST(BacnetNpdu, EncodesRemoteDestination) {
    Address a;
    a.net = 7;
    a.adr_len = 1;
    a.adr[0] = 0x20;
    EXPECT_EQ(encode([&](Writer& w) { encode_npdu(w, a, false); }), bytes({0x01, 0x20, 0x00, 0x07, 0x01, 0x20, 0xFF}));
    EXPECT_EQ(encode([](Writer& w) { encode_npdu(w, Address::global_broadcast(), false); }),
              bytes({0x01, 0x20, 0xFF, 0xFF, 0x00, 0xFF}));
    EXPECT_EQ(encode([](Writer& w) { encode_npdu(w, Address::local_broadcast(), true); }), bytes({0x01, 0x04}));
}

TEST(BacnetApdu, ConfirmedHeaderAndMaxApdu) {
    ConfirmedHeader h;
    ASSERT_TRUE(decode_confirmed(bytes({0x02, 0x45, 0x7F, 0x0C, 0x0C}), h));
    EXPECT_TRUE(h.segmented_response_accepted);
    EXPECT_EQ(h.max_apdu, 1476u);
    EXPECT_EQ(h.invoke_id, 0x7F);
    EXPECT_EQ(h.service, 12);
    EXPECT_EQ(h.body.size(), 1u);
    ASSERT_TRUE(decode_confirmed(bytes({0x08, 0x05, 0x01, 0x00, 0x04, 0x0C}), h));
    EXPECT_TRUE(h.segmented);
    EXPECT_EQ(h.service, 12);
    EXPECT_EQ(max_apdu_code(1024), 4);
    EXPECT_EQ(max_apdu_from_code(9), 50u);
}

// bacnet-stack: test/bacnet/datalink/bvlc (BBMD tables)
TEST(BacnetBvll, DecodeChecksTypeAndLength) {
    Bvlc b;
    EXPECT_TRUE(decode_bvlc(bytes({0x81, 0x0A, 0x00, 0x06, 0x01, 0x00}), b));
    EXPECT_EQ(b.function, BvlcFunction::OriginalUnicastNpdu);
    EXPECT_EQ(b.payload.size(), 2u);
    EXPECT_FALSE(decode_bvlc(bytes({0x82, 0x0A, 0x00, 0x06, 0x01, 0x00}), b));
    EXPECT_FALSE(decode_bvlc(bytes({0x81, 0x0A, 0x00, 0x07, 0x01, 0x00}), b));
    ASSERT_TRUE(decode_bvlc(bytes({0x81, 0x04, 0x00, 0x0C, 192, 168, 1, 7, 0xBA, 0xC0, 0x01, 0x00}), b));
    EXPECT_EQ(b.origin, (BipAddress{0xC0A8'0107, 47808}));
    EXPECT_EQ(b.payload.size(), 2u);
}

TEST(BacnetBvll, ForeignDeviceTableExpiresAfterTtlPlusGrace) {
    BbmdTables<2, 2> t;
    const BipAddress a{0x0A00'0001, 47808}, b{0x0A00'0002, 47808}, c{0x0A00'0003, 47808};
    EXPECT_TRUE(t.register_foreign(a, 60, 1000));
    EXPECT_TRUE(t.register_foreign(b, 10, 1000));
    EXPECT_FALSE(t.register_foreign(c, 10, 1000));  // full
    EXPECT_TRUE(t.register_foreign(a, 60, 2000));   // refresh, no new entry
    EXPECT_EQ(t.fdt().size(), 2u);
    EXPECT_EQ((BbmdTables<2, 2>::remaining_s(t.fdt()[1], 1000)), 40);
    t.expire(1000 + 39'999);
    EXPECT_TRUE(t.registered(b));
    t.expire(1000 + 40'000);
    EXPECT_FALSE(t.registered(b));
    EXPECT_TRUE(t.delete_foreign(a));
    EXPECT_FALSE(t.delete_foreign(a));
}

TEST(BacnetBvll, WriteBdtParsesEntriesAndMasks) {
    BbmdTables<2, 1> t;
    const auto payload = bytes({192, 168, 1, 1, 0xBA, 0xC0, 255, 255, 255, 255, 10, 0, 0, 1, 0xBA, 0xC1, 255, 255, 255, 0});
    ASSERT_TRUE(t.write_bdt(payload));
    ASSERT_EQ(t.bdt().size(), 2u);
    EXPECT_EQ(t.bdt()[1].address, (BipAddress{0x0A00'0001, 0xBAC1}));
    EXPECT_EQ(t.bdt()[1].forward_address().ip, 0x0A00'00FFu);  // one-hop: directed broadcast
    EXPECT_EQ(t.bdt()[0].forward_address().ip, 0xC0A8'0101u);  // two-hop: the BBMD itself
    EXPECT_FALSE(t.write_bdt(std::span(payload).first(15)));
    std::vector<std::byte> three(payload);
    three.insert(three.end(), payload.begin(), payload.begin() + 10);
    EXPECT_FALSE(t.write_bdt(three));  // more entries than the table holds
    EXPECT_EQ(t.bdt().size(), 2u);    // unchanged
}

}  // namespace
