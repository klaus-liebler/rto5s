// SPDX-License-Identifier: EUPL-1.2
//
// The CANopen slave (include/rtos/canopen/slave.hpp) against a scripted client: NMT, heartbeat and the
// SDO server (expedited, segmented, block) over the EtherCAT test dictionary's application objects.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "rtos/canopen/pdo.hpp"
#include "rtos/canopen/slave.hpp"
#include "rtos/ethercat/object_dictionary.hpp"
#include "rtos/modbus/register_bank.hpp"
#include "trace_fixture.hpp"

namespace {

namespace co = rtos::canopen;
namespace ec = rtos::ethercat;
namespace abort_code = rtos::ethercat::sdo_abort;

// ---- the dictionary: the standard objects, 2000h (octet string over 4 holdings, a long string),
// inputs 6000h, outputs 7000h, configuration 8000h -------------------------------------------------
constexpr ec::DeviceInfo device{.name = "Test slave", .hardware_version = "1", .software_version = "0.1.0",
                                .vendor_id = 0, .product_code = 0x464355, .revision = 1, .serial = 0x1234'5678};
constexpr ec::StandardEntries standard = ec::standard_entries(device);
constexpr std::string_view long_text = "A text longer than one sub-block of four segments: 50";
constexpr std::array blob_entries{
    ec::count_entry(2),
    ec::OdEntry{.subindex = 1, .data_type = ec::dtype::octet_string, .bits = 64, .access = ec::access::read_write,
                .source = ec::Source::holding, .address = 3, .name = "Blob"},
    ec::OdEntry{.subindex = 2, .data_type = ec::dtype::visible_string, .bits = 8 * long_text.size(), .access = ec::access::read,
                .source = ec::Source::string, .text = long_text, .name = "Text"}};
constexpr std::array inputs_entries{
    ec::count_entry(2),
    ec::OdEntry{.subindex = 1, .data_type = ec::dtype::uint16, .bits = 16, .access = ec::access::read | ec::access::txpdo,
                .source = ec::Source::input, .address = 0, .name = "Level"},
    ec::OdEntry{.subindex = 2, .data_type = ec::dtype::int32, .bits = 32, .access = ec::access::read | ec::access::txpdo,
                .source = ec::Source::input, .address = 1, .name = "Position", .is_signed = true}};
constexpr std::array outputs_entries{
    ec::count_entry(2),
    ec::OdEntry{.subindex = 1, .data_type = ec::dtype::uint16, .bits = 16, .access = ec::access::read_write | ec::access::rxpdo,
                .source = ec::Source::holding, .address = 0, .name = "Valve"},
    ec::OdEntry{.subindex = 2, .data_type = ec::dtype::uint16, .bits = 16, .access = ec::access::read | ec::access::write_preop,
                .source = ec::Source::holding, .address = 7, .name = "Mode"}};
constexpr std::array config_entries{
    ec::count_entry(1),
    ec::OdEntry{.subindex = 1, .data_type = ec::dtype::uint32, .bits = 32, .access = ec::access::read_write,
                .source = ec::Source::holding, .address = 1, .name = "Speed"}};
constexpr std::array<ec::OdObject, 4> application{
    ec::OdObject{.index = 0x2000, .code = ec::object_record, .name = "Blobs", .entries = blob_entries},
    ec::OdObject{.index = 0x6000, .code = ec::object_record, .name = "Inputs", .entries = inputs_entries},
    ec::OdObject{.index = 0x7000, .code = ec::object_record, .name = "Outputs", .entries = outputs_entries},
    ec::OdObject{.index = 0x8000, .code = ec::object_record, .name = "Configuration", .entries = config_entries}};
constexpr auto od = ec::join_objects(co::standard_objects(standard), application);
static_assert(co::valid_dictionary(od));
static_assert(!co::valid_dictionary(ec::join_objects(ec::standard_objects(standard), application)));  // EtherCAT's 1C00h...

using Bank = rtos::modbus::RegisterBank<8, 8>;
constexpr std::uint8_t node = 0x20;

co::Frame frame(std::uint16_t id, std::vector<int> bytes) {
    co::Frame f{.id = id, .length = static_cast<std::uint8_t>(bytes.size())};
    for (std::size_t i = 0; i < bytes.size(); ++i) f.data[i] = static_cast<std::uint8_t>(bytes[i]);
    return f;
}
/// An SDO request: 8 bytes, the command, index, subindex, 4 data bytes.
co::Frame sdo(int cmd, std::uint16_t index, std::uint8_t sub, std::uint32_t data = 0) {
    return frame(co::cob::sdo_rx + node, {cmd, index & 0xFF, index >> 8, sub, static_cast<int>(data & 0xFF), static_cast<int>((data >> 8) & 0xFF),
                                          static_cast<int>((data >> 16) & 0xFF), static_cast<int>(data >> 24)});
}
/// A segment: the command byte and 7 bytes of `text` from `from` (zero-padded).
co::Frame segment(int cmd, std::string_view text, std::size_t from) {
    co::Frame f{.id = static_cast<std::uint16_t>(co::cob::sdo_rx + node), .length = 8, .data = {static_cast<std::uint8_t>(cmd)}};
    for (std::size_t i = 0; i < 7 && from + i < text.size(); ++i) f.data[1 + i] = static_cast<std::uint8_t>(text[from + i]);
    return f;
}
std::uint32_t u32(const co::Frame& f, std::size_t i) {
    return f.data[i] | (f.data[i + 1] << 8) | (f.data[i + 2] << 16) | (std::uint32_t{f.data[i + 3]} << 24);
}
std::uint16_t crc_of(std::string_view s) {
    return co::crc16({reinterpret_cast<const std::byte*>(s.data()), s.size()});
}

struct CanopenSlave : ::testing::Test {
    Bank bank;
    co::Slave<> slave{od, bank, {.node_id = node, .heartbeat_ms = 1000, .sdo_timeout_ms = 1000}};
    std::uint32_t now = 0;

    void SetUp() override {
        slave.boot(now);
        (void)sent();
    }
    std::vector<co::Frame> sent() {
        std::vector<co::Frame> v;
        co::Frame f;
        while (slave.pop(f)) v.push_back(f);
        return v;
    }
    /// One request, its one response.
    co::Frame call(const co::Frame& f) {
        slave.receive(f, now);
        auto v = sent();
        EXPECT_EQ(v.size(), 1u);
        return v.empty() ? co::Frame{} : v[0];
    }
    std::uint32_t abort_of(const co::Frame& r) { return r.data[0] == 0x80 ? u32(r, 4) : 0; }
    void start() { slave.receive(frame(0, {co::nmt::start, node}), now), (void)sent(); }
};

// ---- NMT and heartbeat ------------------------------------------------------------------------------
TEST_F(CanopenSlave, BootUpThenPreOperational) {
    Bank b;
    co::Slave<> s{od, b, {.node_id = node}};
    EXPECT_EQ(s.state(), co::NmtState::initializing);
    s.boot(0);
    co::Frame f;
    ASSERT_TRUE(s.pop(f));
    EXPECT_EQ(f.id, 0x720);
    EXPECT_EQ(f.length, 1);
    EXPECT_EQ(f.data[0], 0x00);
    EXPECT_FALSE(s.pop(f));
    EXPECT_EQ(s.state(), co::NmtState::pre_operational);
}

TEST_F(CanopenSlave, HeartbeatEvery1017hAndAtOnceOnAStateChange) {
    now = 999, slave.tick(now);
    EXPECT_TRUE(sent().empty());
    now = 1000, slave.tick(now);
    auto v = sent();
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].id, 0x720);
    EXPECT_EQ(v[0].data[0], 0x7F);
    now = 1200;
    EXPECT_EQ(slave.receive(frame(0, {co::nmt::start, node}), now), co::Event::state_changed);
    v = sent();
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].data[0], 0x05);
    now = 2199, slave.tick(now);
    EXPECT_TRUE(sent().empty());  // counted from the state change
    now = 2200, slave.tick(now);
    EXPECT_EQ(sent().size(), 1u);
}

TEST_F(CanopenSlave, NmtToThisNodeOrAll) {
    EXPECT_EQ(slave.receive(frame(0, {co::nmt::start, node + 1}), now), co::Event::none);
    EXPECT_EQ(slave.state(), co::NmtState::pre_operational);
    EXPECT_EQ(slave.receive(frame(0, {co::nmt::start, 0}), now), co::Event::state_changed);
    EXPECT_EQ(slave.state(), co::NmtState::operational);
    EXPECT_EQ(slave.receive(frame(0, {co::nmt::stop, node}), now), co::Event::state_changed);
    EXPECT_EQ(slave.state(), co::NmtState::stopped);
    EXPECT_EQ(slave.receive(frame(0, {co::nmt::enter_pre_operational, 0}), now), co::Event::state_changed);
    EXPECT_EQ(slave.state(), co::NmtState::pre_operational);
    EXPECT_EQ(slave.receive(frame(0, {co::nmt::enter_pre_operational, 0}), now), co::Event::none);  // no change
    EXPECT_EQ(slave.receive(frame(0, {0x55, 0}), now), co::Event::none);                           // unknown command
    EXPECT_EQ(slave.receive(frame(0, {co::nmt::start}), now), co::Event::none);                    // too short
    EXPECT_EQ(slave.state(), co::NmtState::pre_operational);
}

TEST_F(CanopenSlave, StoppedServesNoSdo) {
    slave.receive(frame(0, {co::nmt::stop, node}), now);
    (void)sent();
    slave.receive(sdo(0x40, 0x1018, 1), now);
    EXPECT_TRUE(sent().empty());
    EXPECT_EQ(slave.counters().ignored, 1u);
    now = 1000, slave.tick(now);
    auto v = sent();
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].data[0], 0x04);  // the heartbeat goes on
}

TEST_F(CanopenSlave, ResetsBootAgainWithTheConfiguredHeartbeat) {
    EXPECT_EQ(call(sdo(0x2B, 0x1017, 0, 500)).data[0], 0x60);
    EXPECT_EQ(slave.heartbeat_ms(), 500);
    slave.set_error_register(0x11);
    EXPECT_EQ(slave.receive(frame(0, {co::nmt::reset_communication, node}), now), co::Event::reset_communication);
    auto v = sent();
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].id, 0x720);
    EXPECT_EQ(v[0].data[0], 0x00);
    EXPECT_EQ(slave.heartbeat_ms(), 1000);
    EXPECT_EQ(slave.error_register(), 0x11);  // application data: kept
    start();
    EXPECT_EQ(slave.receive(frame(0, {co::nmt::reset_node, 0}), now), co::Event::reset_node);
    EXPECT_EQ(sent().size(), 1u);
    EXPECT_EQ(slave.state(), co::NmtState::pre_operational);
    EXPECT_EQ(slave.error_register(), 0);
}

// ---- SDO expedited ----------------------------------------------------------------------------------
TEST_F(CanopenSlave, UploadExpedited) {
    bank.set_input(0, 0x1234);
    bank.set_input(1, 0xFFFF), bank.set_input(2, 0xFFFE);  // -2, high word first in the map
    co::Frame r = call(sdo(0x40, 0x6000, 1));
    EXPECT_EQ(r.id, 0x5A0);
    EXPECT_EQ(r.length, 8);
    EXPECT_EQ(r.data[0], 0x4B);  // expedited, size indicated, 2 bytes
    EXPECT_EQ(r.data[1], 0x00);
    EXPECT_EQ(r.data[2], 0x60);
    EXPECT_EQ(r.data[3], 1);
    EXPECT_EQ(u32(r, 4), 0x1234u);
    r = call(sdo(0x40, 0x6000, 2));
    EXPECT_EQ(r.data[0], 0x43);
    EXPECT_EQ(static_cast<std::int32_t>(u32(r, 4)), -2);
    r = call(sdo(0x40, 0x1018, 2));
    EXPECT_EQ(u32(r, 4), 0x464355u);
    r = call(sdo(0x40, 0x1000, 0));
    EXPECT_EQ(r.data[0], 0x43);
    EXPECT_EQ(u32(r, 4), 0u);
    slave.set_error_register(0x01);
    r = call(sdo(0x40, 0x1001, 0));
    EXPECT_EQ(r.data[0], 0x4F);
    EXPECT_EQ(r.data[4], 0x01);
    r = call(sdo(0x40, 0x1017, 0));
    EXPECT_EQ(r.data[0], 0x4B);
    EXPECT_EQ(u32(r, 4), 1000u);
    EXPECT_EQ(u32(call(sdo(0x40, 0x1200, 1)), 4), 0x620u);
    EXPECT_EQ(u32(call(sdo(0x40, 0x1200, 2)), 4), 0x5A0u);
    EXPECT_EQ(call(sdo(0x40, 0x1200, 0)).data[4], 2);
}

TEST_F(CanopenSlave, DownloadExpeditedThroughTheMap) {
    co::Frame r = call(sdo(0x2B, 0x7000, 1, 0x0001));
    EXPECT_EQ(r.data[0], 0x60);
    EXPECT_EQ(r.data[2], 0x70);
    EXPECT_EQ(r.data[3], 1);
    EXPECT_EQ(bank.holding(0), 1);
    EXPECT_EQ(call(sdo(0x23, 0x8000, 1, 0x0001'0002)).data[0], 0x60);  // high word first in the map
    EXPECT_EQ(bank.holding(1), 0x0001);
    EXPECT_EQ(bank.holding(2), 0x0002);
    EXPECT_EQ(call(sdo(0x22, 0x7000, 1, 0x0007)).data[0], 0x60);  // no size: the entry's length
    EXPECT_EQ(bank.holding(0), 7);
    EXPECT_EQ(slave.counters().downloads, 3u);
}

TEST_F(CanopenSlave, HeartbeatTimeIsWritable) {
    EXPECT_EQ(call(sdo(0x2B, 0x1017, 0, 0)).data[0], 0x60);  // off
    now = 5000, slave.tick(now);
    EXPECT_TRUE(sent().empty());
    EXPECT_EQ(call(sdo(0x2B, 0x1017, 0, 100)).data[0], 0x60);  // counts from the write
    now = 5099, slave.tick(now);
    EXPECT_TRUE(sent().empty());
    now = 5100, slave.tick(now);
    EXPECT_EQ(sent().size(), 1u);
}

TEST_F(CanopenSlave, Aborts) {
    EXPECT_EQ(abort_of(call(sdo(0x40, 0x5555, 0))), abort_code::no_object);
    EXPECT_EQ(abort_of(call(sdo(0x40, 0x6000, 9))), abort_code::no_subindex);
    EXPECT_EQ(abort_of(call(sdo(0x40, 0x1017, 1))), abort_code::no_subindex);
    EXPECT_EQ(abort_of(call(sdo(0x40, 0x1C12, 0))), abort_code::no_object);  // EtherCAT's, not CANopen's
    EXPECT_EQ(abort_of(call(sdo(0x2B, 0x6000, 1, 5))), abort_code::read_only);
    EXPECT_EQ(abort_of(call(sdo(0x2F, 0x1001, 0, 5))), abort_code::read_only);
    EXPECT_EQ(abort_of(call(sdo(0x23, 0x1200, 1, 5))), abort_code::read_only);
    EXPECT_EQ(abort_of(call(sdo(0x23, 0x1018, 1, 5))), abort_code::read_only);
    EXPECT_EQ(abort_of(call(sdo(0x23, 0x7000, 1, 5))), abort_code::too_long);   // 4 bytes into a UINT16
    EXPECT_EQ(abort_of(call(sdo(0x2B, 0x8000, 1, 5))), abort_code::too_short);  // 2 bytes into a UDINT
    EXPECT_EQ(abort_of(call(sdo(0x22, 0x2000, 1, 5))), abort_code::too_short);  // 8 bytes do not fit expedited
    EXPECT_EQ(abort_of(call(sdo(0x60, 0x6000, 0))), abort_code::command);       // upload segment, nothing initiated
    EXPECT_EQ(abort_of(call(sdo(0xE0, 0x6000, 0))), abort_code::command);       // ccs 7
    const co::Frame r = call(sdo(0x40, 0x5555, 3));
    EXPECT_EQ(r.data[0], 0x80);
    EXPECT_EQ(r.data[1], 0x55);
    EXPECT_EQ(r.data[2], 0x55);
    EXPECT_EQ(r.data[3], 3);
    EXPECT_EQ(slave.counters().last_abort, abort_code::no_object);
    EXPECT_EQ(slave.counters().last_abort_index, 0x5555);
    EXPECT_EQ(bank.holding(0), 0);
}

TEST_F(CanopenSlave, AccessFollowsTheNmtState) {
    EXPECT_EQ(call(sdo(0x2B, 0x7000, 2, 3)).data[0], 0x60);  // PRE-OP only
    start();
    EXPECT_EQ(abort_of(call(sdo(0x2B, 0x7000, 2, 4))), abort_code::device_state);
    EXPECT_EQ(bank.holding(7), 3);
    EXPECT_EQ(call(sdo(0x2B, 0x7000, 1, 9)).data[0], 0x60);  // read-write in OP too
}

TEST_F(CanopenSlave, TheWriteFilterRefusesWithLocalControl) {
    bank.set_write_filter({nullptr, [](void*, std::uint16_t, std::uint16_t) noexcept { return false; }});
    EXPECT_EQ(abort_of(call(sdo(0x2B, 0x7000, 1, 1))), abort_code::local_control);
    EXPECT_EQ(bank.holding(0), 0);
}

TEST_F(CanopenSlave, ShortFramesAndOtherNodesAreIgnored) {
    co::Frame f = sdo(0x40, 0x1018, 1);
    f.length = 4;
    slave.receive(f, now);
    f = sdo(0x40, 0x1018, 1);
    f.id = 0x621;
    slave.receive(f, now);
    EXPECT_TRUE(sent().empty());
}

// ---- SDO segmented ----------------------------------------------------------------------------------
TEST_F(CanopenSlave, UploadSegmentedWithToggle) {
    co::Frame r = call(sdo(0x40, 0x1008, 0));
    EXPECT_EQ(r.data[0], 0x41);  // segmented, size indicated
    EXPECT_EQ(u32(r, 4), 10u);
    r = call(segment(0x60, "", 0));  // toggle 0
    EXPECT_EQ(r.data[0], 0x00);      // toggle 0, 7 bytes, more
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(&r.data[1]), 7), "Test sl");
    r = call(segment(0x70, "", 0));                  // toggle 1
    EXPECT_EQ(r.data[0], 0x10 | ((7 - 3) << 1) | 1);  // toggle 1, 3 bytes, last
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(&r.data[1]), 3), "ave");
    EXPECT_FALSE(slave.sdo_busy());
    EXPECT_EQ(slave.counters().uploads, 1u);
}

TEST_F(CanopenSlave, AWrongToggleAborts) {
    (void)call(sdo(0x40, 0x1008, 0));
    EXPECT_EQ(abort_of(call(segment(0x70, "", 0))), abort_code::toggle);
    EXPECT_FALSE(slave.sdo_busy());
}

TEST_F(CanopenSlave, DownloadSegmentedIntoAnOctetString) {
    const std::string_view value("\x01\x02\x03\x04\x05\x06\x07\x08", 8);
    EXPECT_EQ(call(sdo(0x21, 0x2000, 1, 8)).data[0], 0x60);
    EXPECT_EQ(call(segment(0x00, value, 0)).data[0], 0x20);  // 7 bytes, more; response toggle 0
    EXPECT_EQ(call(segment(0x10 | (6 << 1) | 1, value, 7)).data[0], 0x30);  // 1 byte, last; toggle 1
    EXPECT_EQ(bank.holding(3), 0x0201);  // each word little endian
    EXPECT_EQ(bank.holding(6), 0x0807);
    EXPECT_FALSE(slave.sdo_busy());
}

TEST_F(CanopenSlave, DownloadSegmentedLengthIsChecked) {
    EXPECT_EQ(abort_of(call(sdo(0x21, 0x2000, 1, 9))), abort_code::too_long);
    EXPECT_EQ(call(sdo(0x20, 0x2000, 1)).data[0], 0x60);  // size not indicated
    EXPECT_EQ(abort_of(call(segment(0x01, "1234567", 0))), abort_code::too_short);  // 7 of 8 bytes, last
    EXPECT_EQ(bank.holding(3), 0);
}

TEST_F(CanopenSlave, AStalledTransferTimesOut) {
    (void)call(sdo(0x40, 0x1008, 0));
    now = 999, slave.tick(now);
    EXPECT_TRUE(sent().empty());
    now = 1000, slave.tick(now);
    auto v = sent();
    ASSERT_GE(v.size(), 1u);
    EXPECT_EQ(abort_of(v.back()), abort_code::timeout);
    EXPECT_EQ(v.back().data[2], 0x10);  // 1008h
    EXPECT_FALSE(slave.sdo_busy());
}

// ---- SDO block --------------------------------------------------------------------------------------
TEST_F(CanopenSlave, BlockUploadWithCrc) {
    const std::size_t n = long_text.size();  // 53 bytes: 8 segments, two sub-blocks of 4
    co::Frame r = call(sdo(0xA4, 0x2000, 2, 4));  // cc, blksize 4, no protocol switch
    EXPECT_EQ(r.data[0], 0xC6);                   // sc, s
    EXPECT_EQ(u32(r, 4), n);
    slave.receive(sdo(0xA3, 0, 0), now);  // start
    std::string got;
    auto v = sent();
    ASSERT_EQ(v.size(), 4u);
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(v[i].data[0], i + 1);
        got.append(reinterpret_cast<const char*>(&v[i].data[1]), 7);
    }
    EXPECT_TRUE(sent().empty());  // waits for the acknowledge
    slave.receive(frame(0x620, {0xA2, 4, 4, 0, 0, 0, 0, 0}), now);
    v = sent();
    ASSERT_EQ(v.size(), 4u);
    EXPECT_EQ(v[3].data[0], 0x84);  // last, sequence 4
    for (const auto& f : v) got.append(reinterpret_cast<const char*>(&f.data[1]), 7);
    EXPECT_EQ(got.substr(0, n), long_text);
    r = call(frame(0x620, {0xA2, 4, 4, 0, 0, 0, 0, 0}));
    const std::size_t unused = 56 - n;
    EXPECT_EQ(r.data[0], 0xC1 | (unused << 2));
    EXPECT_EQ(r.data[1] | (r.data[2] << 8), crc_of(long_text));
    slave.receive(frame(0x620, {0xA1, 0, 0, 0, 0, 0, 0, 0}), now);
    EXPECT_TRUE(sent().empty());
    EXPECT_FALSE(slave.sdo_busy());
    EXPECT_EQ(slave.counters().uploads, 1u);
}

TEST_F(CanopenSlave, BlockUploadRepeatsAfterALostSegment) {
    (void)call(sdo(0xA4, 0x2000, 2, 4));
    slave.receive(sdo(0xA3, 0, 0), now);
    EXPECT_EQ(sent().size(), 4u);
    slave.receive(frame(0x620, {0xA2, 2, 3, 0, 0, 0, 0, 0}), now);  // segments 3 and 4 lost, next blksize 3
    const auto v = sent();
    ASSERT_EQ(v.size(), 3u);
    EXPECT_EQ(v[0].data[0], 1);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(&v[0].data[1]), 7), std::string(long_text.substr(14, 7)));
    EXPECT_EQ(abort_of(call(frame(0x620, {0xA2, 5, 3, 0, 0, 0, 0, 0}))), abort_code::sequence);  // more than sent
}

TEST_F(CanopenSlave, BlockUploadSwitchesToExpeditedBelowTheThreshold) {
    bank.set_input(0, 0x4321);
    const co::Frame r = call(frame(0x620, {0xA4, 0x00, 0x60, 1, 16, 8, 0, 0}));  // blksize 16, pst 8
    EXPECT_EQ(r.data[0], 0x4B);
    EXPECT_EQ(u32(r, 4), 0x4321u);
    EXPECT_EQ(abort_of(call(frame(0x620, {0xA4, 0x00, 0x60, 1, 0, 0, 0, 0}))), abort_code::block_size);
}

TEST_F(CanopenSlave, BlockDownloadWithCrc) {
    const std::string_view value("\x11\x22\x33\x44\x55\x66\x77\x88", 8);
    co::Frame r = call(sdo(0xC6, 0x2000, 1, 8));  // cc, s, 8 bytes
    EXPECT_EQ(r.data[0], 0xA4);
    const std::uint8_t blksize = r.data[4];
    EXPECT_GE(blksize, 2);
    slave.receive(segment(0x01, value, 0), now);
    EXPECT_TRUE(sent().empty());
    r = call(segment(0x82, value, 7));  // last, sequence 2
    EXPECT_EQ(r.data[0], 0xA2);
    EXPECT_EQ(r.data[1], 2);
    EXPECT_EQ(r.data[2], blksize);
    const std::uint16_t crc = crc_of(value);
    r = call(frame(0x620, {0xC1 | (6 << 2), crc & 0xFF, crc >> 8, 0, 0, 0, 0, 0}));  // 6 bytes unused
    EXPECT_EQ(r.data[0], 0xA1);
    EXPECT_EQ(bank.holding(3), 0x2211);
    EXPECT_EQ(bank.holding(6), 0x8877);
    EXPECT_FALSE(slave.sdo_busy());
}

TEST_F(CanopenSlave, BlockDownloadAcknowledgesTheLastGoodSegmentAndChecksTheCrc) {
    const std::string_view value("\x11\x22\x33\x44\x55\x66\x77\x88", 8);
    (void)call(sdo(0xC6, 0x2000, 1, 8));
    co::Frame r = call(segment(0x82, value, 7));  // sequence 1 lost
    EXPECT_EQ(r.data[0], 0xA2);
    EXPECT_EQ(r.data[1], 0);  // nothing received in order
    slave.receive(segment(0x01, value, 0), now);
    r = call(segment(0x82, value, 7));
    EXPECT_EQ(r.data[1], 2);
    r = call(frame(0x620, {0xC1 | (6 << 2), 0x12, 0x34, 0, 0, 0, 0, 0}));  // a wrong CRC
    EXPECT_EQ(abort_of(r), abort_code::crc);
    EXPECT_EQ(bank.holding(3), 0);
}

TEST_F(CanopenSlave, BlockDownloadClientAbortEndsIt) {
    (void)call(sdo(0xC6, 0x2000, 1, 8));
    slave.receive(sdo(0x80, 0x2000, 1, abort_code::general), now);
    EXPECT_TRUE(sent().empty());
    EXPECT_FALSE(slave.sdo_busy());
    EXPECT_EQ(slave.counters().client_aborts, 1u);
}

TEST(CanopenCrc, Ccitt) {
    EXPECT_EQ(crc_of("123456789"), 0x31C3);  // CRC-16/XMODEM check value
}

}  // namespace

namespace {

TEST(CanopenPdo, DefaultsAndTheirInvariants) {
    static constexpr std::array<std::uint32_t, 3> map{0x60000110, 0x60000220, 0x60320120};
    static constexpr std::array<co::PdoDefault, 2> pdos{{
        {.function_code = 0x180, .count = 2, .event_ms = 100, .first = 0},
        {.count = 1, .first = 2},
    }};
    constexpr co::PdoTables tables{.tpdo = pdos, .map = map};
    static_assert(co::valid_pdos(tables));
    static_assert(sizeof(co::PdoDefault) == 10);
    EXPECT_EQ(pdos[0].cob_id(0x20), 0x1A0u);
    EXPECT_EQ(pdos[1].cob_id(0x20), co::cob_invalid);
    EXPECT_EQ(tables.bits(pdos[0]), 48u);
    EXPECT_EQ(tables.entry(pdos[1], 0), 0x60320120u);
    EXPECT_EQ(tables.entry(pdos[1], 1), 0u);  // beyond its entries
    static constexpr std::array<std::uint32_t, 3> long_map{0x60000120, 0x60000220, 0x60000310};
    static constexpr std::array<co::PdoDefault, 1> too_long{{{.count = 3}}};
    static_assert(!co::valid_pdos({.rpdo = too_long, .map = long_map}));  // 80 bits
    static constexpr std::array<co::PdoDefault, 1> outside{{{.count = 2, .first = 2}}};
    static_assert(!co::valid_pdos({.rpdo = outside, .map = map}));
    static constexpr std::array<co::PdoDefault, 1> odd_code{{{.function_code = 0x190, .count = 1}}};
    static_assert(!co::valid_pdos({.rpdo = odd_code, .map = map}));
}

// ---- PDO, SYNC, EMCY, heartbeat consumer, store/restore -------------------------------------------
constexpr std::array<std::uint32_t, 4> pdo_map{0x70000110, 0x60000110, 0x60000220, 0x10010008};
constexpr std::array<co::PdoDefault, 1> rpdo_defaults{{{.function_code = 0x200, .count = 1, .first = 0}}};
constexpr std::array<co::PdoDefault, 2> tpdo_defaults{{
    {.function_code = 0x180, .count = 2, .inhibit_100us = 500, .event_ms = 100, .first = 1},
    {.count = 1, .first = 3},
}};
constexpr co::PdoTables pdo_tables{.rpdo = rpdo_defaults, .tpdo = tpdo_defaults, .map = pdo_map};
static_assert(co::valid_pdos(pdo_tables));

struct CanopenPdoSlave : CanopenSlave {
    co::Slave<8, 256, 1, 2, 1> pslave{od, bank, {.node_id = node, .heartbeat_ms = 0}, pdo_tables};  // one mapping slot
    void SetUp() override {
        pslave.boot(now);
        (void)psent();
    }
    std::vector<co::Frame> psent() {
        std::vector<co::Frame> v;
        co::Frame f;
        while (pslave.pop(f)) v.push_back(f);
        return v;
    }
    co::Frame pcall(const co::Frame& f) {
        pslave.receive(f, now);
        auto v = psent();
        EXPECT_EQ(v.size(), 1u);
        return v.empty() ? co::Frame{} : v[0];
    }
    void nmt(int cmd) { pslave.receive(frame(0, {cmd, node}), now); }
    std::uint32_t write(std::uint16_t index, std::uint8_t sub, std::uint32_t v, int bytes = 4) {
        return abort_of(pcall(sdo(0x23 | ((4 - bytes) << 2), index, sub, v)));
    }
    std::uint32_t read(std::uint16_t index, std::uint8_t sub) {
        const co::Frame r = pcall(sdo(0x40, index, sub));
        return r.data[0] == 0x80 ? 0xDEAD'BEEF : u32(r, 4);
    }
};

TEST_F(CanopenPdoSlave, CommunicationObjectsFromTheDefaults) {
    EXPECT_EQ(read(0x1400, 0), 2u);
    EXPECT_EQ(read(0x1400, 1), 0x220u);
    EXPECT_EQ(read(0x1400, 2), 254u);
    EXPECT_EQ(read(0x1600, 0), 1u);
    EXPECT_EQ(read(0x1600, 1), 0x70000110u);
    EXPECT_EQ(read(0x1800, 0), 5u);
    EXPECT_EQ(read(0x1800, 1), 0x1A0u);
    EXPECT_EQ(read(0x1800, 3), 500u);
    EXPECT_EQ(read(0x1800, 5), 100u);
    EXPECT_EQ(read(0x1801, 1), co::cob_invalid);  // as in MatPerfekt's EDS
    EXPECT_EQ(read(0x1A01, 1), 0x10010008u);
    EXPECT_EQ(read(0x1014, 0), 0xA0u);
    EXPECT_EQ(read(0x1005, 0), 0x80u);
    EXPECT_EQ(read(0x1016, 0), 4u);
    EXPECT_EQ(read(0x1029, 1), 0u);
    EXPECT_EQ(abort_of(pcall(sdo(0x40, 0x1402, 1))), abort_code::no_object);  // only one RPDO
    EXPECT_EQ(abort_of(pcall(sdo(0x40, 0x1802, 1))), abort_code::no_object);
    EXPECT_EQ(abort_of(pcall(sdo(0x40, 0x1400, 3))), abort_code::no_subindex);
}

TEST_F(CanopenPdoSlave, TpdoOnEnteringOperationalOnChangeAfterTheInhibitTimeAndByTheEventTimer) {
    bank.set_input(0, 0x1234);
    nmt(co::nmt::start);
    auto v = psent();
    ASSERT_EQ(v.size(), 1u);  // the heartbeat is off: only TPDO 1 (TPDO 2 is not valid)
    EXPECT_EQ(v[0].id, 0x1A0);
    EXPECT_EQ(v[0].length, 6);
    EXPECT_EQ(v[0].data[0], 0x34);
    EXPECT_EQ(v[0].data[1], 0x12);
    bank.set_input(0, 0x1235);
    now = 49, pslave.tick(now);
    EXPECT_TRUE(psent().empty());  // inhibit time 50 ms
    now = 50, pslave.tick(now);
    v = psent();
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].data[0], 0x35);
    now = 149, pslave.tick(now);
    EXPECT_TRUE(psent().empty());
    now = 150, pslave.tick(now);  // event timer 100 ms, unchanged
    EXPECT_EQ(psent().size(), 1u);
    EXPECT_EQ(pslave.counters().tpdos, 3u);
}

TEST_F(CanopenPdoSlave, NoPdoOutsideOperational) {
    bank.set_input(0, 1);
    now = 500, pslave.tick(now);
    EXPECT_TRUE(psent().empty());
    pslave.receive(frame(0x220, {7, 0}), now);
    EXPECT_EQ(bank.holding(0), 0);
}

TEST_F(CanopenPdoSlave, RpdoWritesTheOutputsOnlyInOperationalAndLeavingItZeroesThem) {
    nmt(co::nmt::start), (void)psent();
    pslave.receive(frame(0x220, {0x34, 0x12}), now);
    EXPECT_EQ(bank.holding(0), 0x1234);
    nmt(co::nmt::enter_pre_operational);
    EXPECT_EQ(bank.holding(0), 0);
    pslave.receive(frame(0x220, {0x34, 0x12}), now);
    EXPECT_EQ(bank.holding(0), 0);
    nmt(co::nmt::start), (void)psent();
    pslave.receive(frame(0x220, {0x34, 0x12}), now);
    EXPECT_EQ(bank.holding(0), 0x1234);  // fresh after OPERATIONAL again: written although the bytes are the same
    nmt(co::nmt::stop);
    EXPECT_EQ(bank.holding(0), 0);
}

TEST_F(CanopenPdoSlave, AShortRpdoIsEmergency8210h) {
    nmt(co::nmt::start), (void)psent();
    pslave.receive(frame(0x220, {0x34}), now);
    auto v = psent();
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].id, 0xA0);
    EXPECT_EQ(v[0].length, 8);
    EXPECT_EQ(v[0].data[0], 0x10);
    EXPECT_EQ(v[0].data[1], 0x82);
    EXPECT_EQ(v[0].data[2], 0x01);  // 1001h: generic error
    EXPECT_EQ(bank.holding(0), 0);
    EXPECT_EQ(read(0x1003, 0), 1u);
    EXPECT_EQ(read(0x1003, 1), 0x8210u);
    EXPECT_EQ(read(0x1001, 0), 1u);
    EXPECT_EQ(write(0x1003, 0, 0, 1), 0u);
    EXPECT_EQ(read(0x1003, 0), 0u);
    EXPECT_EQ(write(0x1003, 0, 1, 1), abort_code::value_range);
}

TEST_F(CanopenPdoSlave, TheMappingChangesOnlyWhileThePdoIsNotValid) {
    EXPECT_EQ(write(0x1A00, 1, 0x60000110), abort_code::unsupported_access);
    EXPECT_EQ(write(0x1800, 1, 0x1B0), abort_code::value_range);  // another ID while valid
    EXPECT_EQ(write(0x1800, 1, 0x8000'01A0), 0u);
    EXPECT_EQ(write(0x1A00, 0, 0, 1), 0u);
    EXPECT_EQ(write(0x1A00, 1, 0x70000210), co::pdo_abort::not_mappable);  // no txpdo access
    EXPECT_EQ(write(0x1A00, 1, 0x60000120), co::pdo_abort::not_mappable);  // wrong length
    EXPECT_EQ(write(0x1A00, 1, 0x60000220), 0u);
    EXPECT_EQ(write(0x1A00, 2, 0x10010008), 0u);
    EXPECT_EQ(write(0x1A00, 0, 2, 1), 0u);
    EXPECT_EQ(write(0x1800, 3, 0, 2), 0u);
    EXPECT_EQ(write(0x1800, 1, 0x701), abort_code::value_range);  // restricted (NMT error control)
    EXPECT_EQ(write(0x1800, 1, 0x1B0), 0u);
    EXPECT_EQ(write(0x1800, 3, 10, 2), abort_code::unsupported_access);  // inhibit time only while not valid
    EXPECT_EQ(write(0x1800, 2, 250, 1), abort_code::value_range);
    bank.set_input(1, 0), bank.set_input(2, 9);
    nmt(co::nmt::start);
    auto v = psent();
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].id, 0x1B0);
    EXPECT_EQ(v[0].length, 5);
    EXPECT_EQ(v[0].data[0], 9);
    EXPECT_EQ(v[0].data[4], 0);  // 1001h
}

TEST_F(CanopenPdoSlave, SynchronousTpdos) {
    EXPECT_EQ(write(0x1800, 2, 2, 1), 0u);  // every 2nd SYNC
    EXPECT_EQ(write(0x1A01, 0, 1, 1), 0u);
    EXPECT_EQ(write(0x1801, 2, 0, 1), 0u);  // on SYNC when changed
    EXPECT_EQ(write(0x1801, 1, 0x2A0), 0u);
    nmt(co::nmt::start);
    EXPECT_TRUE(psent().empty());  // synchronous: not on entering OPERATIONAL
    const co::Frame sync = frame(0x80, {});
    pslave.receive(sync, now);
    auto v = psent();
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].id, 0x2A0);
    pslave.receive(sync, now);
    v = psent();
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].id, 0x1A0);
    pslave.receive(sync, now);
    EXPECT_TRUE(psent().empty());
    EXPECT_EQ(pslave.counters().syncs, 3u);
}

TEST_F(CanopenPdoSlave, HeartbeatConsumerTimeoutIsEmergency8130hZeroOutputsAndPreOperational) {
    EXPECT_EQ(write(0x1800, 1, 0x8000'01A0), 0u);  // no TPDO in between
    EXPECT_EQ(write(0x1017, 0, 1000, 2), 0u);
    EXPECT_EQ(write(0x1016, 1, 0x0001'0064), 0u);  // node 1, 100 ms
    EXPECT_EQ(write(0x1016, 2, 0x0001'00C8), co::pdo_abort::incompatible);
    nmt(co::nmt::start), (void)psent();
    pslave.receive(frame(0x220, {5, 0}), now);
    now = 1000, pslave.tick(now);
    EXPECT_EQ(pslave.state(), co::NmtState::operational);  // monitoring starts at the first heartbeat
    (void)psent();
    pslave.receive(frame(0x701, {0x05}), now);
    now = 1099, pslave.tick(now);
    EXPECT_TRUE(psent().empty());
    now = 1100, pslave.tick(now);
    auto v = psent();
    ASSERT_GE(v.size(), 2u);
    EXPECT_EQ(v[0].id, 0xA0);
    EXPECT_EQ(v[0].data[0], 0x30);
    EXPECT_EQ(v[0].data[1], 0x81);
    EXPECT_EQ(v[0].data[2], 0x11);
    EXPECT_EQ(v[0].data[3], 0x01);
    EXPECT_EQ(v[1].id, 0x720);
    EXPECT_EQ(v[1].data[0], 0x7F);
    EXPECT_EQ(pslave.state(), co::NmtState::pre_operational);
    EXPECT_EQ(bank.holding(0), 0);
    pslave.receive(frame(0x701, {0x05}), now);  // back: error reset
    v = psent();
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].data[0], 0x00);
    EXPECT_EQ(v[0].data[1], 0x00);
    EXPECT_EQ(v[0].data[2], 0x00);
}

TEST_F(CanopenPdoSlave, ErrorBehaviorStoppedOrStay) {
    EXPECT_EQ(write(0x1029, 1, 3, 1), abort_code::value_range);
    EXPECT_EQ(write(0x1029, 1, 2, 1), 0u);
    EXPECT_EQ(write(0x1016, 1, 0x0001'0064), 0u);
    pslave.receive(frame(0x701, {0x05}), now);
    now = 100, pslave.tick(now);
    EXPECT_EQ(pslave.state(), co::NmtState::stopped);
}

TEST_F(CanopenPdoSlave, StoreKeepsTheParametersOverAResetRestoreDropsThem) {
    EXPECT_EQ(write(0x1017, 0, 500, 2), 0u);
    EXPECT_EQ(write(0x1010, 1, 0x1234), abort_code::not_stored);
    pslave.receive(sdo(0x23, 0x1010, 1, 0x6576'6173), now);
    EXPECT_EQ(abort_of(psent().at(0)), 0u);
    nmt(co::nmt::reset_communication), (void)psent();
    EXPECT_EQ(read(0x1017, 0), 500u);
    EXPECT_EQ(pslave.receive(sdo(0x23, 0x1011, 1, 0x6461'6F6C), now), co::Event::restore_defaults);
    (void)psent();
    nmt(co::nmt::reset_communication), (void)psent();
    EXPECT_EQ(read(0x1017, 0), 0u);
    EXPECT_EQ(pslave.receive(sdo(0x23, 0x1010, 1, 0x6576'6173), now), co::Event::store_parameters);
}

TEST_F(CanopenPdoSlave, ARemappedPdoTakesASlotUntilTheNextReset) {
    EXPECT_LT(sizeof(pslave), 1200u);  // the defaults stay in flash
    EXPECT_EQ(write(0x1801, 1, 0x8000'02A0), 0u);
    EXPECT_EQ(write(0x1A01, 1, 0x10010008), 0u);   // unchanged: no slot
    EXPECT_EQ(write(0x1800, 1, 0x8000'01A0), 0u);
    EXPECT_EQ(write(0x1A00, 2, 0x10010008), 0u);   // TPDO 1 takes the only slot
    EXPECT_EQ(read(0x1A00, 1), 0x60000110u);       // copied from flash
    EXPECT_EQ(read(0x1A00, 2), 0x10010008u);
    EXPECT_EQ(write(0x1A01, 1, 0x60000110), co::pdo_abort::too_long);  // no slot left for TPDO 2
    EXPECT_EQ(read(0x1A01, 1), 0x10010008u);
    nmt(co::nmt::reset_communication), (void)psent();
    EXPECT_EQ(read(0x1A00, 2), 0x60000220u);       // the default again, the slot free
    EXPECT_EQ(write(0x1801, 1, 0x8000'02A0), 0u);
    EXPECT_EQ(write(0x1A01, 1, 0x60000110), 0u);
}

TEST_F(CanopenSlave, TracesSdoNmtAndEmergenciesButNoCyclicTraffic) {
    test::TraceLog log;
    slave.set_trace(log.sink());
    (void)call(sdo(0x40, 0x1017, 0));
    (void)call(sdo(0x2B, 0x1017, 0, 500));
    (void)call(sdo(0x40, 0x5555, 3));
    (void)call(sdo(0x40, 0x1008, 0));  // segmented: one entry, at its end
    (void)call(segment(0x60, "", 0));
    (void)call(segment(0x70, "", 0));
    slave.receive(sdo(0x80, 0x1008, 0, abort_code::timeout), now);
    start();
    const auto e = log.take();
    ASSERT_EQ(e.size(), 6u);
    namespace tr = rtos::trace;
    EXPECT_EQ(e[0].op.code, tr::upload);
    EXPECT_EQ(e[0].op.object, 0x1017u);
    EXPECT_EQ(e[0].op.value, 1000u);
    EXPECT_EQ(e[0].op.count, 2);
    EXPECT_EQ(e[1].op.code, tr::download);
    EXPECT_EQ(e[1].op.value, 500u);
    EXPECT_EQ(e[1].op.count, 2);
    EXPECT_EQ(e[2].op.code, tr::abort);
    EXPECT_TRUE(e[2].op.error);
    EXPECT_EQ(e[2].op.item, 3u);
    EXPECT_EQ(e[2].op.status, abort_code::no_object);
    EXPECT_EQ(e[3].op.code, tr::upload);
    EXPECT_EQ(e[3].op.count, 10);
    EXPECT_EQ(e[3].op.kind, tr::ValueKind::None);
    EXPECT_EQ(e[4].detail, "client");
    EXPECT_EQ(e[4].op.status, abort_code::timeout);
    EXPECT_EQ(e[5].op.code, tr::nmt);
    EXPECT_EQ(e[5].op.status, static_cast<std::uint32_t>(co::NmtState::operational));
    for (int i = 0; i < 2000; ++i) slave.tick(++now);  // heartbeats, TPDOs
    slave.receive(frame(0x80, {}), now);               // SYNC
    EXPECT_TRUE(log.take().empty());
}

}  // namespace
