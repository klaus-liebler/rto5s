// SPDX-License-Identifier: MIT
//
// rtos::bacnet::Device against a register bank and a recording link: the services, the
// priority array, COV, intrinsic reporting, trend logs, DCC and ReinitializeDevice.
// Byte vectors from ANSI/ASHRAE 135-2020 Annex F where it has an example (F.3.5 ReadProperty).
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "rtos/bacnet/device.hpp"
#include "rtos/modbus/register_bank.hpp"

namespace {

using namespace rtos::bacnet;
using rtos::modbus::Table;

std::vector<std::byte> bytes(std::initializer_list<int> v) {
    std::vector<std::byte> out;
    for (const int b : v) {
        out.push_back(static_cast<std::byte>(b));
    }
    return out;
}

constexpr std::array<std::string_view, 3> led_states{"aus", "an", "einzeln"};
constexpr std::array<std::uint16_t, 3> led_values{0, 1, 0xFFFF};

// indices into `points`
constexpr std::size_t ai_temp = 0, ao_conveyor = 1, bi_barrier = 2, bo_valve = 3, mso_led = 4, ai_pressure = 5,
                      bi_fault = 6;
constexpr std::array<PointDef, 7> points{{
    {.type = ObjectType::AnalogInput, .instance = 5, .name = "Temperatur", .description = "CPU",
     .value = {Table::Input, 0, 1, true}, .units = Units::DegreesCelsius, .cov_increment = 1},
    {.type = ObjectType::AnalogOutput, .instance = 1, .name = "Foerderband", .value = {Table::Holding, 0},
     .units = Units::Percent, .scale = 0.1f, .min_value = 0, .max_value = 100},
    {.type = ObjectType::BinaryInput, .instance = 1, .name = "Lichtschranke", .value = {Table::Input, 1}},
    {.type = ObjectType::BinaryOutput, .instance = 1, .name = "Ventil", .value = {Table::Holding, 1}},
    {.type = ObjectType::MultiStateOutput, .instance = 1, .name = "LED", .value = {Table::Holding, 2},
     .states = led_states, .state_values = led_values, .relinquish_default = 1},
    {.type = ObjectType::AnalogInput, .instance = 2, .name = "Druck", .value = {Table::Input, 2, 1, true},
     .alarm = {.enabled = true, .notification_class = 1, .time_delay_s = 1, .high_limit = 50, .low_limit = 10,
               .deadband = 2, .limit_enable = limit_enable::low | limit_enable::high}},
    {.type = ObjectType::BinaryInput, .instance = 2, .name = "Stoerung", .value = {Table::Input, 4}, .has_fault = true,
     .fault = {Table::Input, 3}, .alarm = {.enabled = true, .notification_class = 1, .alarm_values = 1}},
}};
static_assert(points_valid(points));
constexpr std::array<NotificationClassDef, 1> classes{{
    {.instance = 1, .name = "Stoerungen", .priority = {100, 50, 200},
     .ack_required = transition::to_offnormal | transition::to_fault},
}};
constexpr std::array<TrendLogDef, 1> trends{{
    {.instance = 1, .name = "TL Temperatur", .monitored = {ObjectType::AnalogInput, 5}, .interval_s = 1, .records = 4},
}};

struct Sent {
    Address to;
    std::vector<std::byte> apdu;
};

class FakeLink final : public Link {
public:
    std::vector<Sent> sent;
    IpMode mode = IpMode::Normal;
    bool send(const Address& to, bool, std::span<const std::byte> apdu) noexcept override {
        sent.push_back({to, {apdu.begin(), apdu.end()}});
        return true;
    }
    std::size_t port_count() const noexcept override { return 1; }
    PortInfo port(std::size_t) const noexcept override {
        return {.name = "eth", .up = true, .ip = 0xC0A8'4D02, .mask = 0xFFFF'FF00, .gateway = 0xC0A8'4DFE, .link_speed = 100e6f,
                .mode = mode, .network_number = 5, .accept_fd_registrations = true, .fd_bbmd = {0x0A01'0001, 47808},
                .fd_ttl_s = 60};
    }
    void encode_bdt(std::size_t, Writer& w) const noexcept override {
        encode_bdt_entry(w, {{0x0A01'0001, 47808}, 0xFFFF'FFFF});
    }
    void encode_fdt(std::size_t, Writer& w) const noexcept override {
        encode_fdt_entry(w, {{0x0A01'0009, 47808}, 60, 0}, 42);
    }
};

constexpr Address client = Address::ip(0, 0xC0A8'4D01, 47808);
constexpr std::uint8_t invoke = 0x01;

/// The value inside [3] of a ReadProperty-ACK (or [4]/[2] of other services).
std::vector<std::byte> ack_value(const std::vector<std::byte>& apdu) {
    if (apdu.size() < 3 || apdu[0] != std::byte{0x30}) {
        ADD_FAILURE() << "not a ComplexACK";
        return {};
    }
    Reader r{std::span(apdu).subspan(3)};
    ObjectId oid;
    std::uint32_t prop = 0, index = 0;
    std::span<const std::byte> inner;
    EXPECT_TRUE(r.context_object_id(0, oid));
    EXPECT_TRUE(r.context_enumerated(1, prop));
    if (r.next_is_context(2)) {
        EXPECT_TRUE(r.context_unsigned(2, index));
    }
    EXPECT_TRUE(r.enclosed(3, inner));
    return {inner.begin(), inner.end()};
}

class BacnetDeviceTest : public ::testing::Test {
protected:
    rtos::modbus::RegisterBank<16, 16> bank;
    DeviceStorage<points.size(), classes.size(), trends.size(), 4, 4, 2> storage;
    FakeLink link;
    std::uint64_t clock_ms = 0;
    std::vector<ReinitializeState> reinits;
    static std::uint64_t read_clock(void* c) noexcept { return static_cast<BacnetDeviceTest*>(c)->clock_ms; }
    static void set_clock(void* c, std::uint64_t v) noexcept { static_cast<BacnetDeviceTest*>(c)->clock_ms = v; }
    static void reinit(void* c, ReinitializeState s) noexcept { static_cast<BacnetDeviceTest*>(c)->reinits.push_back(s); }
    DeviceConfig config{.instance = 123, .name = "FCU", .description = "Factory", .location = "Labor",
                        .vendor_name = "rto5s", .vendor_id = 0, .model_name = "Test", .firmware_revision = "1.2.3",
                        .application_software_version = "app", .utc_offset_min = -60, .password = "geheim"};
    Device dev{config, {points, classes, trends}, storage.view(), bank, {this, &read_clock, &set_clock}, {this, &reinit}};
    std::uint32_t now = 1000;

    void SetUp() override {
        dev.attach(link);
        dev.start(now);
        link.sent.clear();
    }

    /// Send a confirmed request (max APDU 1476 accepted by the client); returns the response.
    std::vector<std::byte> confirmed(ConfirmedService service, const std::function<void(Writer&)>& body,
                                     std::uint8_t max_apdu_code = 5) {
        std::array<std::byte, 600> buf{};
        Writer w(buf);
        w.u8(0x00);
        w.u8(max_apdu_code);
        w.u8(invoke);
        w.u8(static_cast<std::uint8_t>(service));
        body(w);
        link.sent.clear();
        dev.receive(client, w.data(), now);
        if (link.sent.size() != 1) {
            ADD_FAILURE() << "expected one response, got " << link.sent.size();
            return {};
        }
        EXPECT_TRUE(link.sent[0].to.same_station(client));
        return link.sent[0].apdu;
    }
    void unconfirmed(UnconfirmedService service, const std::function<void(Writer&)>& body) {
        std::array<std::byte, 128> buf{};
        Writer w(buf);
        w.u8(0x10);
        w.u8(static_cast<std::uint8_t>(service));
        body(w);
        link.sent.clear();
        dev.receive(client, w.data(), now);
    }
    std::vector<std::byte> read(ObjectId oid, PropertyId p, std::uint32_t index = array_all) {
        return confirmed(ConfirmedService::ReadProperty, [&](Writer& w) {
            w.context_object_id(0, oid);
            w.context_enumerated(1, static_cast<std::uint32_t>(p));
            if (index != array_all) {
                w.context_unsigned(2, index);
            }
        });
    }
    /// Strings and octet strings of the result point into last_value_ (valid until the next read).
    std::vector<std::byte> last_value_;
    Value read_value(ObjectId oid, PropertyId p, std::uint32_t index = array_all) {
        last_value_ = ack_value(read(oid, p, index));
        Reader r(last_value_);
        Value out;
        EXPECT_TRUE(r.application(out));
        return out;
    }
    std::vector<std::byte> write(ObjectId oid, PropertyId p, const std::function<void(Writer&)>& value,
                                 std::optional<std::uint32_t> priority = std::nullopt) {
        return confirmed(ConfirmedService::WriteProperty, [&](Writer& w) {
            w.context_object_id(0, oid);
            w.context_enumerated(1, static_cast<std::uint32_t>(p));
            w.opening(3);
            value(w);
            w.closing(3);
            if (priority) {
                w.context_unsigned(4, *priority);
            }
        });
    }
    static std::vector<std::byte> simple_ack(ConfirmedService s) {
        return bytes({0x20, invoke, static_cast<int>(s)});
    }
    static std::vector<std::byte> error(ConfirmedService s, ErrorClass c, ErrorCode e) {
        return bytes({0x50, invoke, static_cast<int>(s), 0x91, static_cast<int>(c), 0x91, static_cast<int>(e)});
    }
    void run(std::uint32_t ms) {
        for (std::uint32_t t = 0; t < ms; t += 50) {
            now += 50;
            clock_ms += clock_ms != 0 ? 50 : 0;
            dev.service(now);
        }
    }
};

constexpr ObjectId ai5{ObjectType::AnalogInput, 5}, ao1{ObjectType::AnalogOutput, 1}, bo1{ObjectType::BinaryOutput, 1},
    bi1{ObjectType::BinaryInput, 1}, mso1{ObjectType::MultiStateOutput, 1}, ai2{ObjectType::AnalogInput, 2},
    bi2{ObjectType::BinaryInput, 2}, nc1{ObjectType::NotificationClass, 1}, tl1{ObjectType::TrendLog, 1},
    device{ObjectType::Device, 123};

// ---- ReadProperty ---------------------------------------------------------------------------------

TEST_F(BacnetDeviceTest, ReadPropertyMatchesAnnexF35) {
    bank.set_input(0, 72);
    // F.3.5: Read Present_Value of Analog Input 5 -> 72.0
    std::vector<std::byte> request = bytes({0x00, 0x05, 0x01, 0x0C, 0x0C, 0x00, 0x00, 0x00, 0x05, 0x19, 0x55});
    dev.receive(client, request, now);
    ASSERT_EQ(link.sent.size(), 1u);
    EXPECT_EQ(link.sent[0].apdu, bytes({0x30, 0x01, 0x0C, 0x0C, 0x00, 0x00, 0x00, 0x05, 0x19, 0x55, 0x3E, 0x44, 0x42,
                                        0x90, 0x00, 0x00, 0x3F}));
}

TEST_F(BacnetDeviceTest, ReadPropertyErrors) {
    EXPECT_EQ(read({ObjectType::AnalogInput, 99}, PropertyId::PresentValue),
              error(ConfirmedService::ReadProperty, ErrorClass::Object, ErrorCode::UnknownObject));
    EXPECT_EQ(read(ai5, PropertyId::PriorityArray),
              error(ConfirmedService::ReadProperty, ErrorClass::Property, ErrorCode::UnknownProperty));
    EXPECT_EQ(read(ai5, PropertyId::PresentValue, 1),
              error(ConfirmedService::ReadProperty, ErrorClass::Property, ErrorCode::PropertyIsNotAnArray));
    EXPECT_EQ(read(mso1, PropertyId::StateText, 4),
              error(ConfirmedService::ReadProperty, ErrorClass::Property, ErrorCode::InvalidArrayIndex));
    EXPECT_EQ(read(tl1, PropertyId::LogBuffer),
              error(ConfirmedService::ReadProperty, ErrorClass::Property, ErrorCode::ReadAccessDenied));
}

TEST_F(BacnetDeviceTest, MalformedRequestsAreRejected) {
    // ReadProperty without the property identifier
    EXPECT_EQ(confirmed(ConfirmedService::ReadProperty, [](Writer& w) { w.context_object_id(0, ai5); }),
              bytes({0x60, invoke, static_cast<int>(RejectReason::InvalidTag)}));
    // one argument too many
    EXPECT_EQ(confirmed(ConfirmedService::ReadProperty,
                        [](Writer& w) {
                            w.context_object_id(0, ai5);
                            w.context_enumerated(1, 85);
                            w.context_unsigned(2, 1);
                            w.context_unsigned(3, 1);
                        }),
              bytes({0x60, invoke, static_cast<int>(RejectReason::TooManyArguments)}));
    // an unknown service
    EXPECT_EQ(confirmed(static_cast<ConfirmedService>(6), [](Writer&) {}),
              bytes({0x60, invoke, static_cast<int>(RejectReason::UnrecognizedService)}));
}

TEST_F(BacnetDeviceTest, SegmentedRequestIsAborted) {
    const auto request = bytes({0x0C, 0x05, 0x07, 0x00, 0x04, 0x0C, 0x0C, 0x00, 0x00, 0x00, 0x05});
    dev.receive(client, request, now);
    ASSERT_EQ(link.sent.size(), 1u);
    EXPECT_EQ(link.sent[0].apdu, bytes({0x71, 0x07, static_cast<int>(AbortReason::SegmentationNotSupported)}));
}

TEST_F(BacnetDeviceTest, TooLongResponseIsAborted) {
    // RPM ALL of the device does not fit into a 50-octet APDU (max APDU code 0)
    const auto r = confirmed(
        ConfirmedService::ReadPropertyMultiple,
        [](Writer& w) {
            w.context_object_id(0, device);
            w.opening(1);
            w.context_enumerated(0, static_cast<std::uint32_t>(PropertyId::All));
            w.closing(1);
        },
        0);
    EXPECT_EQ(r, bytes({0x71, invoke, static_cast<int>(AbortReason::SegmentationNotSupported)}));
}

TEST_F(BacnetDeviceTest, DeviceObject) {
    EXPECT_EQ(read_value(device, PropertyId::ObjectName).text(), "FCU");
    EXPECT_EQ(read_value({ObjectType::Device, max_instance}, PropertyId::ObjectIdentifier).object_id, device);
    EXPECT_EQ(read_value(device, PropertyId::ProtocolRevision).unsigned_value, 22u);
    EXPECT_EQ(read_value(device, PropertyId::MaxApduLengthAccepted).unsigned_value, 1024u);
    EXPECT_EQ(read_value(device, PropertyId::SegmentationSupported).unsigned_value, 3u);
    // Object_List: device, 7 points, 1 class, 1 trend log, 1 network port
    EXPECT_EQ(read_value(device, PropertyId::ObjectList, 0).unsigned_value, 11u);
    EXPECT_EQ(read_value(device, PropertyId::ObjectList, 1).object_id, device);
    EXPECT_EQ(read_value(device, PropertyId::ObjectList, 11).object_id, (ObjectId{ObjectType::NetworkPort, 1}));
    const Value services = read_value(device, PropertyId::ProtocolServicesSupported);
    EXPECT_TRUE(services.bit_string.test(services_supported::read_property_multiple));
    EXPECT_TRUE(services.bit_string.test(services_supported::read_range));
    EXPECT_FALSE(services.bit_string.test(1));  // ConfirmedCOVNotification (client)
    const Value types = read_value(device, PropertyId::ProtocolObjectTypesSupported);
    EXPECT_TRUE(types.bit_string.test(static_cast<unsigned>(ObjectType::TrendLog)));
    EXPECT_FALSE(types.bit_string.test(static_cast<unsigned>(ObjectType::Device) + 1));
    EXPECT_EQ(read_value(device, PropertyId::UtcOffset).signed_value, -60);
    // no clock yet: Local_Date unspecified
    EXPECT_EQ(read_value(device, PropertyId::LocalDate).date.year, unspecified);
    clock_ms = 1'795'869'296'780;  // 2026-11-28 12:34:56.78 UTC = 13:34 CET
    EXPECT_EQ(read_value(device, PropertyId::LocalTime).time, (Time{13, 34, 56, 78}));
}

TEST_F(BacnetDeviceTest, PropertyListLeavesOutTheCoreProperties) {
    const auto v = ack_value(read(bi1, PropertyId::PropertyList));
    Reader r(v);
    std::vector<std::uint32_t> ids;
    Value x;
    while (!r.done() && r.application(x)) {
        ids.push_back(x.unsigned_value);
    }
    EXPECT_EQ(ids, (std::vector<std::uint32_t>{85, 28, 111, 36, 103, 81, 84, 46, 4}));
}

TEST_F(BacnetDeviceTest, NetworkPortObject) {
    const ObjectId np{ObjectType::NetworkPort, 1};
    EXPECT_EQ(read_value(np, PropertyId::ObjectName).text(), "eth");
    EXPECT_EQ(read_value(np, PropertyId::NetworkType).unsigned_value, 5u);
    EXPECT_EQ(read_value(np, PropertyId::BacnetIpMode).unsigned_value, 0u);
    const Value mac = read_value(np, PropertyId::MacAddress);
    EXPECT_EQ(std::vector<std::byte>(mac.octets.begin(), mac.octets.end()), bytes({192, 168, 77, 2, 0xBA, 0xC0}));
    EXPECT_EQ(read(np, PropertyId::FdBbmdAddress),
              error(ConfirmedService::ReadProperty, ErrorClass::Property, ErrorCode::UnknownProperty));
}

// ---- ReadPropertyMultiple ----------------------------------------------------------------------------

TEST_F(BacnetDeviceTest, ReadPropertyMultipleWithAllAndErrors) {
    bank.set_input(1, 1);
    const auto r = confirmed(ConfirmedService::ReadPropertyMultiple, [](Writer& w) {
        w.context_object_id(0, bi1);
        w.opening(1);
        w.context_enumerated(0, static_cast<std::uint32_t>(PropertyId::Required));
        w.closing(1);
        w.context_object_id(0, {ObjectType::BinaryInput, 77});
        w.opening(1);
        w.context_enumerated(0, static_cast<std::uint32_t>(PropertyId::PresentValue));
        w.closing(1);
    });
    ASSERT_GE(r.size(), 3u);
    EXPECT_EQ(r[0], std::byte{0x30});
    Reader rd{std::span(r).subspan(3)};
    ObjectId oid;
    ASSERT_TRUE(rd.context_object_id(0, oid));
    EXPECT_EQ(oid, bi1);
    ASSERT_TRUE(rd.opening(1));
    std::vector<std::uint32_t> props;
    while (!rd.next_is_closing(1)) {
        std::uint32_t p = 0;
        std::span<const std::byte> v;
        ASSERT_TRUE(rd.context_enumerated(2, p));
        ASSERT_TRUE(rd.enclosed(4, v));
        props.push_back(p);
        if (p == static_cast<std::uint32_t>(PropertyId::PresentValue)) {
            EXPECT_EQ(std::vector<std::byte>(v.begin(), v.end()), bytes({0x91, 0x01}));
        }
    }
    // object identifier, name, type, then the required properties (no Property_List)
    EXPECT_EQ(props, (std::vector<std::uint32_t>{75, 77, 79, 85, 111, 36, 81, 84}));
    ASSERT_TRUE(rd.closing(1));
    ASSERT_TRUE(rd.context_object_id(0, oid));
    ASSERT_TRUE(rd.opening(1));
    std::uint32_t p = 0;
    std::span<const std::byte> err;
    ASSERT_TRUE(rd.context_enumerated(2, p));
    ASSERT_TRUE(rd.enclosed(5, err));
    EXPECT_EQ(std::vector<std::byte>(err.begin(), err.end()), bytes({0x91, 0x01, 0x91, 0x1F}));
    ASSERT_TRUE(rd.closing(1));
    EXPECT_TRUE(rd.done());
}

// ---- WriteProperty, priority array -------------------------------------------------------------------

TEST_F(BacnetDeviceTest, CommandPriorityArrayDrivesTheRegister) {
    EXPECT_EQ(write(ao1, PropertyId::PresentValue, [](Writer& w) { w.real(42.5f); }, 8),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(bank.holding(0), 425);
    EXPECT_EQ(read_value(ao1, PropertyId::CurrentCommandPriority).unsigned_value, 8u);
    EXPECT_EQ(write(ao1, PropertyId::PresentValue, [](Writer& w) { w.real(10.0f); }, 12),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(bank.holding(0), 425);  // priority 8 still wins
    EXPECT_EQ(read_value(ao1, PropertyId::PriorityArray, 12).real, 10.0f);
    EXPECT_EQ(read_value(ao1, PropertyId::PriorityArray, 1).tag, AppTag::Null);
    EXPECT_EQ(write(ao1, PropertyId::PresentValue, [](Writer& w) { w.null(); }, 8),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(bank.holding(0), 100);
    EXPECT_EQ(write(ao1, PropertyId::PresentValue, [](Writer& w) { w.null(); }, 12),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(bank.holding(0), 0);  // Relinquish_Default
    EXPECT_EQ(read_value(ao1, PropertyId::CurrentCommandPriority).tag, AppTag::Null);
    // another protocol wrote the register: Present_Value shows the output as it is
    bank.set_holding(0, 333);
    EXPECT_FLOAT_EQ(read_value(ao1, PropertyId::PresentValue).real, 33.3f);
}

TEST_F(BacnetDeviceTest, WritePropertyChecks) {
    const auto denied = error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::WriteAccessDenied);
    EXPECT_EQ(write(ao1, PropertyId::PresentValue, [](Writer& w) { w.real(1.0f); }, 6), denied);  // min on/off
    EXPECT_EQ(write(ao1, PropertyId::PresentValue, [](Writer& w) { w.real(101.0f); }),
              error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::ValueOutOfRange));
    EXPECT_EQ(write(ao1, PropertyId::PresentValue, [](Writer& w) { w.unsigned_(1); }),
              error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::InvalidDataType));
    EXPECT_EQ(write(ao1, PropertyId::PresentValue, [](Writer& w) { w.real(1.0f); }, 17),
              error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::ValueOutOfRange));
    EXPECT_EQ(write(ai5, PropertyId::PresentValue, [](Writer& w) { w.real(1.0f); }), denied);  // in service
    EXPECT_EQ(write(ai5, PropertyId::ObjectName, [](Writer& w) { w.character_string("x"); }), denied);
    EXPECT_EQ(write(bo1, PropertyId::PresentValue, [](Writer& w) { w.enumerated(2); }),
              error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::ValueOutOfRange));
}

// Found by the VTS script WritePropertyMultiple-IP (test #1r): an analog value on a decimal grid
// (scale 0.1) read back 0.90000004 after 0.9 was written - the register held 9 and 9 * 0.1f
// rounds twice (0.1f is not 0.1). The value must read back as the float of the decimal written.
TEST_F(BacnetDeviceTest, ScaledAnalogReadsBackTheDecimalWritten) {
    for (const float v : {0.9f, 37.3f, 0.3f, 99.9f, 12.7f}) {
        EXPECT_EQ(write(ao1, PropertyId::PresentValue, [&](Writer& w) { w.real(v); }),
                  simple_ack(ConfirmedService::WriteProperty));
        EXPECT_EQ(read_value(ao1, PropertyId::PresentValue).real, v) << v;
    }
    bank.set_input(0, 0xFFF9);  // the signed temperature input (scale 1): -7
    EXPECT_EQ(read_value(ai5, PropertyId::PresentValue).real, -7.0f);
}

TEST_F(BacnetDeviceTest, RegisterWriteFilterRefusesTheCommand) {
    bank.set_write_filter({nullptr, [](void*, std::uint16_t start, std::uint16_t) noexcept { return start != 1; }});
    EXPECT_EQ(write(bo1, PropertyId::PresentValue, [](Writer& w) { w.enumerated(1); }),
              error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::WriteAccessDenied));
    EXPECT_EQ(bank.holding(1), 0);
    EXPECT_EQ(read_value(bo1, PropertyId::PriorityArray, 16).tag, AppTag::Null);  // the command was not taken
}

TEST_F(BacnetDeviceTest, MultiStateMapsStatesToRegisterValues) {
    EXPECT_EQ(write(mso1, PropertyId::PresentValue, [](Writer& w) { w.unsigned_(3); }),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(bank.holding(2), 0xFFFF);
    bank.set_holding(2, 1);
    EXPECT_EQ(read_value(mso1, PropertyId::PresentValue).unsigned_value, 2u);
    EXPECT_EQ(read_value(mso1, PropertyId::NumberOfStates).unsigned_value, 3u);
    EXPECT_EQ(read_value(mso1, PropertyId::StateText, 3).text(), "einzeln");
    bank.set_holding(2, 7);
    EXPECT_EQ(read_value(mso1, PropertyId::Reliability).unsigned_value,
              static_cast<std::uint32_t>(Reliability::MultiStateFault));
    EXPECT_EQ(write(mso1, PropertyId::PresentValue, [](Writer& w) { w.unsigned_(4); }),
              error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::ValueOutOfRange));
}

TEST_F(BacnetDeviceTest, OutOfServiceDecouplesInputsAndOutputs) {
    bank.set_input(0, 20);
    EXPECT_EQ(write(ai5, PropertyId::OutOfService, [](Writer& w) { w.boolean(true); }),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(write(ai5, PropertyId::PresentValue, [](Writer& w) { w.real(99.0f); }),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(read_value(ai5, PropertyId::PresentValue).real, 99.0f);
    EXPECT_TRUE(read_value(ai5, PropertyId::StatusFlags).bit_string.test(3));
    EXPECT_EQ(write(ai5, PropertyId::OutOfService, [](Writer& w) { w.boolean(false); }),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(read_value(ai5, PropertyId::PresentValue).real, 20.0f);
    // an output out of service keeps its register; back in service it follows the commands
    EXPECT_EQ(write(bo1, PropertyId::OutOfService, [](Writer& w) { w.boolean(true); }),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(write(bo1, PropertyId::PresentValue, [](Writer& w) { w.enumerated(1); }),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(bank.holding(1), 0);
    EXPECT_EQ(write(bo1, PropertyId::OutOfService, [](Writer& w) { w.boolean(false); }),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(bank.holding(1), 1);
}

TEST_F(BacnetDeviceTest, WritePropertyMultipleStopsAtTheFirstError) {
    const auto r = confirmed(ConfirmedService::WritePropertyMultiple, [](Writer& w) {
        w.context_object_id(0, bo1);
        w.opening(1);
        w.context_enumerated(0, 85);
        w.opening(2);
        w.enumerated(1);
        w.closing(2);
        w.closing(1);
        w.context_object_id(0, ao1);
        w.opening(1);
        w.context_enumerated(0, 85);
        w.opening(2);
        w.real(500.0f);
        w.closing(2);
        w.closing(1);
    });
    EXPECT_EQ(bank.holding(1), 1);  // the first write happened
    // WritePropertyMultiple-Error: error [0], firstFailedWriteAttempt [1]
    EXPECT_EQ(r, bytes({0x50, invoke, 16, 0x0E, 0x91, 0x02, 0x91, 0x25, 0x0F, 0x1E, 0x0C, 0x00, 0x40, 0x00, 0x01,
                        0x19, 0x55, 0x1F}));
}

// ---- Who-Is, Who-Has, time ---------------------------------------------------------------------------

TEST_F(BacnetDeviceTest, WhoIsAnsweredWithIAm) {
    unconfirmed(UnconfirmedService::WhoIs, [](Writer&) {});
    ASSERT_EQ(link.sent.size(), 1u);
    EXPECT_TRUE(link.sent[0].to.broadcast());
    EXPECT_EQ(link.sent[0].apdu,
              bytes({0x10, 0x00, 0xC4, 0x02, 0x00, 0x00, 0x7B, 0x22, 0x04, 0x00, 0x91, 0x03, 0x21, 0x00}));
    unconfirmed(UnconfirmedService::WhoIs, [](Writer& w) {
        w.context_unsigned(0, 100);
        w.context_unsigned(1, 122);
    });
    EXPECT_TRUE(link.sent.empty());
    unconfirmed(UnconfirmedService::WhoIs, [](Writer& w) {
        w.context_unsigned(0, 123);
        w.context_unsigned(1, 123);
    });
    EXPECT_EQ(link.sent.size(), 1u);
}

TEST_F(BacnetDeviceTest, WhoHasByNameAndId) {
    unconfirmed(UnconfirmedService::WhoHas, [](Writer& w) { w.context_character_string(3, "Ventil"); });
    ASSERT_EQ(link.sent.size(), 1u);
    Reader r{std::span(link.sent[0].apdu).subspan(2)};
    Value dev_id, obj, name;
    ASSERT_TRUE(r.application(dev_id) && r.application(obj) && r.application(name));
    EXPECT_EQ(dev_id.object_id, device);
    EXPECT_EQ(obj.object_id, bo1);
    EXPECT_EQ(name.text(), "Ventil");
    unconfirmed(UnconfirmedService::WhoHas, [](Writer& w) { w.context_object_id(2, {ObjectType::AnalogValue, 1}); });
    EXPECT_TRUE(link.sent.empty());
}

TEST_F(BacnetDeviceTest, TimeSynchronizationSetsTheClock) {
    unconfirmed(UnconfirmedService::UtcTimeSynchronization, [](Writer& w) {
        w.date({126, 11, 28, 6});
        w.time({12, 0, 0, 0});
    });
    EXPECT_EQ(clock_ms, 1'795'867'200'000u);
    unconfirmed(UnconfirmedService::TimeSynchronization, [](Writer& w) {
        w.date({126, 11, 28, 6});
        w.time({14, 0, 0, 0});  // local CET = 13:00 UTC
    });
    EXPECT_EQ(clock_ms, 1'795'870'800'000u);
}

// ---- DCC, ReinitializeDevice -------------------------------------------------------------------------

TEST_F(BacnetDeviceTest, DeviceCommunicationControl) {
    const auto dcc = [&](std::uint32_t enable, std::string_view password, std::optional<std::uint32_t> minutes) {
        return confirmed(ConfirmedService::DeviceCommunicationControl, [&](Writer& w) {
            if (minutes) {
                w.context_unsigned(0, *minutes);
            }
            w.context_enumerated(1, enable);
            w.context_character_string(2, password);
        });
    };
    EXPECT_EQ(dcc(1, "falsch", std::nullopt),
              error(ConfirmedService::DeviceCommunicationControl, ErrorClass::Security, ErrorCode::PasswordFailure));
    EXPECT_EQ(dcc(1, "geheim", 1), simple_ack(ConfirmedService::DeviceCommunicationControl));
    // disabled: ReadProperty and Who-Is are ignored
    link.sent.clear();
    std::vector<std::byte> rp = bytes({0x00, 0x05, 0x01, 0x0C, 0x0C, 0x00, 0x00, 0x00, 0x05, 0x19, 0x55});
    dev.receive(client, rp, now);
    unconfirmed(UnconfirmedService::WhoIs, [](Writer&) {});
    EXPECT_TRUE(link.sent.empty());
    run(60'000);  // the duration ends
    EXPECT_EQ(dev.communication(), CommunicationEnable::Enable);
    // disable-initiation: Who-Is still gets its I-Am, Who-Has no I-Have
    EXPECT_EQ(dcc(2, "geheim", std::nullopt), simple_ack(ConfirmedService::DeviceCommunicationControl));
    unconfirmed(UnconfirmedService::WhoIs, [](Writer&) {});
    EXPECT_EQ(link.sent.size(), 1u);
    unconfirmed(UnconfirmedService::WhoHas, [](Writer& w) { w.context_character_string(3, "Ventil"); });
    EXPECT_TRUE(link.sent.empty());
    EXPECT_EQ(dcc(0, "geheim", std::nullopt), simple_ack(ConfirmedService::DeviceCommunicationControl));
}

TEST_F(BacnetDeviceTest, ReinitializeDeviceAfterTheAck) {
    const auto reinit_request = [&](std::uint32_t state, std::string_view password) {
        return confirmed(ConfirmedService::ReinitializeDevice, [&](Writer& w) {
            w.context_enumerated(0, state);
            w.context_character_string(1, password);
        });
    };
    EXPECT_EQ(reinit_request(1, "x"),
              error(ConfirmedService::ReinitializeDevice, ErrorClass::Security, ErrorCode::PasswordFailure));
    EXPECT_EQ(reinit_request(2, "geheim"), error(ConfirmedService::ReinitializeDevice, ErrorClass::Services,
                                                 ErrorCode::OptionalFunctionalityNotSupported));
    EXPECT_EQ(reinit_request(1, "geheim"), simple_ack(ConfirmedService::ReinitializeDevice));
    EXPECT_TRUE(reinits.empty());  // not before the acknowledgment has left
    run(200);
    EXPECT_EQ(reinits, (std::vector<ReinitializeState>{ReinitializeState::Warmstart}));
}

// ---- COV --------------------------------------------------------------------------------------------

TEST_F(BacnetDeviceTest, SubscribeCovNotifiesOnChange) {
    bank.set_input(0, 20);
    EXPECT_EQ(confirmed(ConfirmedService::SubscribeCov,
                        [](Writer& w) {
                            w.context_unsigned(0, 18);
                            w.context_object_id(1, ai5);
                            w.context_boolean(2, false);
                            w.context_unsigned(3, 60);
                        }),
              simple_ack(ConfirmedService::SubscribeCov));
    link.sent.clear();
    run(50);
    ASSERT_EQ(link.sent.size(), 1u);  // the initial notification
    EXPECT_TRUE(link.sent[0].to.same_station(client));
    const auto& n = link.sent[0].apdu;
    EXPECT_EQ(n[1], std::byte{0x02});
    Reader r{std::span(n).subspan(2)};
    std::uint32_t pid = 0, remaining = 0, prop = 0;
    ObjectId dev_id, obj;
    std::span<const std::byte> value;
    ASSERT_TRUE(r.context_unsigned(0, pid) && r.context_object_id(1, dev_id) && r.context_object_id(2, obj) &&
                r.context_unsigned(3, remaining) && r.opening(4) && r.context_enumerated(0, prop) && r.enclosed(2, value));
    EXPECT_EQ(pid, 18u);
    EXPECT_EQ(obj, ai5);
    EXPECT_EQ(remaining, 60u);
    EXPECT_EQ(std::vector<std::byte>(value.begin(), value.end()), bytes({0x44, 0x41, 0xA0, 0x00, 0x00}));
    link.sent.clear();
    bank.set_input(0, 20);  // no change
    run(500);
    EXPECT_TRUE(link.sent.empty());
    bank.set_input(0, 21);  // by the COV increment (1.0)
    run(300);
    EXPECT_EQ(link.sent.size(), 1u);
    // cancellation
    link.sent.clear();
    EXPECT_EQ(confirmed(ConfirmedService::SubscribeCov,
                        [](Writer& w) {
                            w.context_unsigned(0, 18);
                            w.context_object_id(1, ai5);
                        }),
              simple_ack(ConfirmedService::SubscribeCov));
    link.sent.clear();
    bank.set_input(0, 30);
    run(300);
    EXPECT_TRUE(link.sent.empty());
}

TEST_F(BacnetDeviceTest, CovSubscriptionsExpireAndRefuseConfirmed) {
    EXPECT_EQ(confirmed(ConfirmedService::SubscribeCov,
                        [](Writer& w) {
                            w.context_unsigned(0, 1);
                            w.context_object_id(1, ai5);
                            w.context_boolean(2, true);
                            w.context_unsigned(3, 60);
                        }),
              error(ConfirmedService::SubscribeCov, ErrorClass::Services, ErrorCode::OptionalFunctionalityNotSupported));
    EXPECT_EQ(confirmed(ConfirmedService::SubscribeCov,
                        [](Writer& w) {
                            w.context_unsigned(0, 1);
                            w.context_object_id(1, ai5);
                            w.context_boolean(2, false);
                            w.context_unsigned(3, 1);
                        }),
              simple_ack(ConfirmedService::SubscribeCov));
    run(1100);
    link.sent.clear();
    bank.set_input(0, 50);
    run(300);
    EXPECT_TRUE(link.sent.empty());
}

TEST_F(BacnetDeviceTest, SubscribeCovPropertyWithOwnIncrement) {
    bank.set_input(0, 20);
    EXPECT_EQ(confirmed(ConfirmedService::SubscribeCovProperty,
                        [](Writer& w) {
                            w.context_unsigned(0, 3);
                            w.context_object_id(1, ai5);
                            w.context_boolean(2, false);
                            w.context_unsigned(3, 0);
                            w.opening(4);
                            w.context_enumerated(0, 85);
                            w.closing(4);
                            w.context_real(5, 5.0f);
                        }),
              simple_ack(ConfirmedService::SubscribeCovProperty));
    run(50);
    link.sent.clear();
    bank.set_input(0, 23);  // below the subscription's increment
    run(300);
    EXPECT_TRUE(link.sent.empty());
    bank.set_input(0, 26);
    run(300);
    EXPECT_EQ(link.sent.size(), 1u);
    EXPECT_EQ(confirmed(ConfirmedService::SubscribeCovProperty,
                        [](Writer& w) {
                            w.context_unsigned(0, 3);
                            w.context_object_id(1, ai5);
                            w.context_boolean(2, false);
                            w.context_unsigned(3, 0);
                            w.opening(4);
                            w.context_enumerated(0, 77);
                            w.closing(4);
                        }),
              error(ConfirmedService::SubscribeCovProperty, ErrorClass::Property, ErrorCode::NotCovProperty));
}

// ---- intrinsic reporting -------------------------------------------------------------------------------

class BacnetAlarmTest : public BacnetDeviceTest {
protected:
    void SetUp() override {
        BacnetDeviceTest::SetUp();
        clock_ms = 1'795'869'296'780;
        bank.set_input(2, 30);
        // one recipient: the client's address, every day, all transitions, process 77
        EXPECT_EQ(write(nc1, PropertyId::RecipientList,
                        [](Writer& w) {
                            BitString days;
                            for (unsigned d = 0; d < 7; ++d) {
                                days.set(d);
                            }
                            w.bit_string(days);
                            w.time({0, 0, 0, 0});
                            w.time({23, 59, 59, 99});
                            w.opening(1);
                            w.unsigned_(0);
                            const std::array<std::byte, 6> mac{std::byte{192}, std::byte{168}, std::byte{77},
                                                               std::byte{1},   std::byte{0xBA}, std::byte{0xC0}};
                            w.octet_string(mac);
                            w.closing(1);
                            w.unsigned_(77);
                            w.boolean(false);
                            BitString t;
                            t.set(0);
                            t.set(1);
                            t.set(2);
                            w.bit_string(t);
                        }),
                  simple_ack(ConfirmedService::WriteProperty));
        run(300);
        link.sent.clear();
    }
    /// The event notifications sent since the last call: (to-state, notify type).
    std::vector<std::pair<std::uint32_t, std::uint32_t>> notifications() {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
        for (const Sent& s : link.sent) {
            if (s.apdu.size() < 2 || s.apdu[1] != std::byte{0x03}) {
                continue;
            }
            Reader r{std::span(s.apdu).subspan(2)};
            std::uint32_t pid = 0, nc = 0, prio = 0, type = 0, notify = 0, seq = 0, to = 0, from = 0;
            ObjectId a, b;
            DateTime ts;
            bool ack_required = false;
            EXPECT_TRUE(r.context_unsigned(0, pid) && r.context_object_id(1, a) && r.context_object_id(2, b) &&
                        r.context_timestamp(3, ts, seq) && r.context_unsigned(4, nc) && r.context_unsigned(5, prio) &&
                        r.context_enumerated(6, type) && r.context_enumerated(8, notify));
            if (notify != 2) {
                EXPECT_TRUE(r.context_boolean(9, ack_required) && r.context_enumerated(10, from));
            }
            EXPECT_TRUE(r.context_enumerated(11, to));
            if (notify != 2) {
                std::span<const std::byte> values;
                EXPECT_TRUE(r.enclosed(12, values));
            }
            EXPECT_TRUE(r.done());
            EXPECT_EQ(pid, 77u);
            EXPECT_TRUE(s.to.same_station(client));
            out.emplace_back(to, notify);
        }
        link.sent.clear();
        return out;
    }
};

TEST_F(BacnetAlarmTest, OutOfRangeWithTimeDelayAndDeadband) {
    bank.set_input(2, 55);
    run(500);  // Time_Delay 1 s not yet over
    EXPECT_EQ(dev.event_state(ai_pressure), EventState::Normal);
    run(1000);  // Time_Delay + one evaluation period
    EXPECT_EQ(dev.event_state(ai_pressure), EventState::HighLimit);
    EXPECT_EQ(notifications(), (std::vector<std::pair<std::uint32_t, std::uint32_t>>{{3, 0}}));
    EXPECT_EQ(read_value(ai2, PropertyId::AckedTransitions).bit_string.bits, 0b110u);
    EXPECT_TRUE(read_value(ai2, PropertyId::StatusFlags).bit_string.test(0));
    bank.set_input(2, 49);  // within the deadband: stays HIGH_LIMIT
    run(2000);
    EXPECT_EQ(dev.event_state(ai_pressure), EventState::HighLimit);
    bank.set_input(2, 47);
    run(1500);
    EXPECT_EQ(dev.event_state(ai_pressure), EventState::Normal);
    EXPECT_EQ(notifications(), (std::vector<std::pair<std::uint32_t, std::uint32_t>>{{0, 0}}));
}

TEST_F(BacnetAlarmTest, AcknowledgeAlarmAndEventInformation) {
    bank.set_input(2, 5);
    run(1500);
    ASSERT_EQ(dev.event_state(ai_pressure), EventState::LowLimit);
    (void)notifications();
    // GetEventInformation lists the object
    const auto info = confirmed(ConfirmedService::GetEventInformation, [](Writer&) {});
    Reader r{std::span(info).subspan(3)};
    ASSERT_TRUE(r.opening(0));
    ObjectId oid;
    std::uint32_t state = 0;
    ASSERT_TRUE(r.context_object_id(0, oid) && r.context_enumerated(1, state));
    EXPECT_EQ(oid, ai2);
    EXPECT_EQ(state, 4u);
    // the time stamp of the to-offnormal transition
    const auto stamps = ack_value(read(ai2, PropertyId::EventTimeStamps, 1));
    Reader sr(stamps);
    DateTime stamp;
    ASSERT_TRUE(sr.opening(2));
    Value d, t;
    ASSERT_TRUE(sr.application(d) && sr.application(t));
    stamp = {d.date, t.time};
    const auto ack = [&](const DateTime& ts) {
        return confirmed(ConfirmedService::AcknowledgeAlarm, [&](Writer& w) {
            w.context_unsigned(0, 1);
            w.context_object_id(1, ai2);
            w.context_enumerated(2, static_cast<std::uint32_t>(EventState::LowLimit));
            w.context_timestamp(3, ts);
            w.context_character_string(4, "operator");
            w.context_timestamp(5, ts);
        });
    };
    DateTime wrong = stamp;
    wrong.time.second ^= 1;
    EXPECT_EQ(ack(wrong), error(ConfirmedService::AcknowledgeAlarm, ErrorClass::Services, ErrorCode::InvalidTimeStamp));
    EXPECT_EQ(ack(stamp), simple_ack(ConfirmedService::AcknowledgeAlarm));
    run(50);
    EXPECT_EQ(notifications(), (std::vector<std::pair<std::uint32_t, std::uint32_t>>{{4, 2}}));  // ACK_NOTIFICATION
    EXPECT_EQ(read_value(ai2, PropertyId::AckedTransitions).bit_string.bits, 0b111u);
    // GetAlarmSummary: still in alarm
    const auto summary = confirmed(ConfirmedService::GetAlarmSummary, [](Writer&) {});
    Reader ar{std::span(summary).subspan(3)};
    Value obj;
    ASSERT_TRUE(ar.application(obj));
    EXPECT_EQ(obj.object_id, ai2);
}

TEST_F(BacnetAlarmTest, FaultIsImmediateAndBeatsTheAlgorithm) {
    bank.set_input(4, 1);  // the alarm value: TO_OFFNORMAL after Time_Delay 0
    run(300);
    EXPECT_EQ(dev.event_state(bi_fault), EventState::Offnormal);
    EXPECT_EQ(notifications(), (std::vector<std::pair<std::uint32_t, std::uint32_t>>{{2, 0}}));
    bank.set_input(3, 1);  // the fault register
    run(300);
    EXPECT_EQ(dev.event_state(bi_fault), EventState::Fault);
    EXPECT_EQ(notifications(), (std::vector<std::pair<std::uint32_t, std::uint32_t>>{{1, 0}}));
    EXPECT_EQ(read_value(bi2, PropertyId::Reliability).unsigned_value, static_cast<std::uint32_t>(Reliability::NoSensor));
    bank.set_input(3, 0);
    bank.set_input(4, 0);
    run(300);
    EXPECT_EQ(dev.event_state(bi_fault), EventState::Normal);
}

TEST_F(BacnetAlarmTest, RecipientListRefusesConfirmedRecipients) {
    EXPECT_EQ(write(nc1, PropertyId::RecipientList,
                    [](Writer& w) {
                        BitString days;
                        days.set(6);
                        w.bit_string(days);
                        w.time({0, 0, 0, 0});
                        w.time({23, 59, 59, 99});
                        w.context_object_id(0, {ObjectType::Device, 9});
                        w.unsigned_(1);
                        w.boolean(true);
                        BitString t;
                        t.set(0);
                        w.bit_string(t);
                    }),
              error(ConfirmedService::WriteProperty, ErrorClass::Services, ErrorCode::OptionalFunctionalityNotSupported));
}

TEST_F(BacnetAlarmTest, GetEnrollmentSummaryFilters) {
    bank.set_input(2, 60);
    run(1500);
    const auto all = confirmed(ConfirmedService::GetEnrollmentSummary, [](Writer& w) { w.context_enumerated(0, 0); });
    Reader r{std::span(all).subspan(3)};
    std::vector<ObjectId> objects;
    while (!r.done()) {
        Value o, type, state, prio, nc;
        ASSERT_TRUE(r.application(o) && r.application(type) && r.application(state) && r.application(prio) &&
                    r.application(nc));
        objects.push_back(o.object_id);
    }
    EXPECT_EQ(objects, (std::vector<ObjectId>{ai2, bi2}));
    const auto active = confirmed(ConfirmedService::GetEnrollmentSummary, [](Writer& w) {
        w.context_enumerated(0, 0);
        w.context_enumerated(2, 4);  // active
    });
    Reader ra{std::span(active).subspan(3)};
    Value o;
    ASSERT_TRUE(ra.application(o));
    EXPECT_EQ(o.object_id, ai2);
}

// ---- trend logs -------------------------------------------------------------------------------------

TEST_F(BacnetDeviceTest, TrendLogRecordsAndReadRange) {
    clock_ms = 1'795'869'296'000;
    for (int v = 1; v <= 6; ++v) {
        bank.set_input(0, static_cast<std::uint16_t>(v));
        run(1000);
    }
    EXPECT_EQ(read_value(tl1, PropertyId::RecordCount).unsigned_value, 4u);  // the buffer holds 4
    EXPECT_EQ(read_value(tl1, PropertyId::TotalRecordCount).unsigned_value, 6u);
    const auto range = [&](std::function<void(Writer&)> spec) {
        return confirmed(ConfirmedService::ReadRange, [&](Writer& w) {
            w.context_object_id(0, tl1);
            w.context_enumerated(1, static_cast<std::uint32_t>(PropertyId::LogBuffer));
            spec(w);
        });
    };
    const auto values = [](const std::vector<std::byte>& ack, std::uint32_t& flags, std::uint32_t& first_seq) {
        Reader r{std::span(ack).subspan(3)};
        ObjectId oid;
        std::uint32_t prop = 0, count = 0;
        BitString f;
        EXPECT_TRUE(r.context_object_id(0, oid) && r.context_enumerated(1, prop) && r.context_bit_string(3, f) &&
                    r.context_unsigned(4, count) && r.opening(5));
        flags = static_cast<std::uint32_t>(f.bits);
        std::vector<float> out;
        while (!r.next_is_closing(5)) {
            std::span<const std::byte> ts;
            float v = 0;
            BitString status;
            EXPECT_TRUE(r.enclosed(0, ts) && r.opening(1) && r.context_real(2, v) && r.closing(1) &&
                        r.context_bit_string(2, status));
            out.push_back(v);
        }
        EXPECT_TRUE(r.closing(5));
        first_seq = 0;
        if (r.next_is_context(6)) {
            EXPECT_TRUE(r.context_unsigned(6, first_seq));
        }
        EXPECT_EQ(count, out.size());
        return out;
    };
    std::uint32_t flags = 0, seq = 0;
    EXPECT_EQ(values(range([](Writer&) {}), flags, seq), (std::vector<float>{3, 4, 5, 6}));
    EXPECT_EQ(flags, 0b011u);  // first and last item
    const auto by_position = range([](Writer& w) {
        w.opening(3);
        w.unsigned_(4);
        w.signed_(-2);
        w.closing(3);
    });
    EXPECT_EQ(values(by_position, flags, seq), (std::vector<float>{5, 6}));
    EXPECT_EQ(flags, 0b010u);
    const auto by_sequence = range([](Writer& w) {
        w.opening(6);
        w.unsigned_(4);
        w.signed_(2);
        w.closing(6);
    });
    EXPECT_EQ(values(by_sequence, flags, seq), (std::vector<float>{4, 5}));
    EXPECT_EQ(seq, 4u);
    // purge: Record_Count := 0 leaves one buffer-purged record
    EXPECT_EQ(write(tl1, PropertyId::RecordCount, [](Writer& w) { w.unsigned_(0); }),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(read_value(tl1, PropertyId::RecordCount).unsigned_value, 1u);
    EXPECT_EQ(range([](Writer& w) {
                  w.opening(3);
                  w.unsigned_(1);
                  w.signed_(0);
                  w.closing(3);
              }),
              bytes({0x60, invoke, static_cast<int>(RejectReason::ParameterOutOfRange)}));
    EXPECT_EQ(confirmed(ConfirmedService::ReadRange,
                        [](Writer& w) {
                            w.context_object_id(0, ai5);
                            w.context_enumerated(1, 85);
                        }),
              error(ConfirmedService::ReadRange, ErrorClass::Services, ErrorCode::PropertyIsNotAList));
}

TEST_F(BacnetDeviceTest, TrendLogPausesWithoutClock) {
    run(3000);
    EXPECT_EQ(read_value(tl1, PropertyId::RecordCount).unsigned_value, 0u);
}

// ---- every property, every service ------------------------------------------------------------------

constexpr ObjectId np1{ObjectType::NetworkPort, 1};

/// A client (YABE, a building controller) reads whatever Property_List names: each of those must
/// answer, in all three port modes (the Network Port object's list depends on the mode).
TEST_F(BacnetAlarmTest, EveryListedPropertyReads) {
    EXPECT_EQ(confirmed(ConfirmedService::SubscribeCovProperty,
                        [](Writer& w) {
                            w.context_unsigned(0, 3);
                            w.context_object_id(1, ai5);
                            w.context_boolean(2, false);
                            w.context_unsigned(3, 60);
                            w.opening(4);
                            w.context_enumerated(0, 85);
                            w.closing(4);
                            w.context_real(5, 5.0f);
                        }),
              simple_ack(ConfirmedService::SubscribeCovProperty));  // Active_COV_Subscriptions is not empty
    for (const IpMode mode : {IpMode::Normal, IpMode::Foreign, IpMode::Bbmd}) {
        link.mode = mode;
        for (const ObjectId oid : {ai5, ao1, bi1, bo1, mso1, ai2, bi2, nc1, tl1, np1, device}) {
            std::vector<std::uint32_t> listed;
            const auto list = ack_value(read(oid, PropertyId::PropertyList));
            for (Reader r(list); !r.done();) {
                Value v;
                ASSERT_TRUE(r.application(v));
                listed.push_back(v.unsigned_value);
            }
            EXPECT_FALSE(listed.empty());
            for (const std::uint32_t id : listed) {
                const auto p = static_cast<PropertyId>(id);
                const auto answer = read(oid, p);
                if (p == PropertyId::LogBuffer) {
                    EXPECT_EQ(answer, error(ConfirmedService::ReadProperty, ErrorClass::Property, ErrorCode::ReadAccessDenied));
                    continue;  // ReadRange only (12.25.14)
                }
                ASSERT_GE(answer.size(), 3u);
                EXPECT_EQ(answer[0], std::byte{0x30}) << "object type " << static_cast<int>(oid.type) << " property " << id;
            }
        }
    }
}

TEST_F(BacnetDeviceTest, NetworkPortDescribesTheInterface) {
    const auto octets = [&](PropertyId p) {
        const Value v = read_value(np1, p);
        return std::vector<std::byte>(v.octets.begin(), v.octets.end());
    };
    EXPECT_EQ(octets(PropertyId::IpAddress), bytes({192, 168, 77, 2}));
    EXPECT_EQ(octets(PropertyId::IpSubnetMask), bytes({255, 255, 255, 0}));
    EXPECT_EQ(octets(PropertyId::IpDefaultGateway), bytes({192, 168, 77, 254}));
    EXPECT_EQ(read_value(np1, PropertyId::BacnetIpUdpPort).unsigned_value, 47808u);
    EXPECT_EQ(read_value(np1, PropertyId::LinkSpeed).real, 100e6f);
    EXPECT_EQ(read_value(np1, PropertyId::NetworkNumber).unsigned_value, 5u);
    EXPECT_EQ(read_value(np1, PropertyId::NetworkNumberQuality).unsigned_value,
              static_cast<std::uint32_t>(NetworkNumberQuality::Configured));
    link.mode = IpMode::Foreign;
    EXPECT_EQ(read_value(np1, PropertyId::FdSubscriptionLifetime).unsigned_value, 60u);
    // BACnetHostNPort 10.1.0.1:47808
    EXPECT_EQ(ack_value(read(np1, PropertyId::FdBbmdAddress)),
              bytes({0x0E, 0x1C, 10, 1, 0, 1, 0x0F, 0x1A, 0xBA, 0xC0}));
    link.mode = IpMode::Bbmd;
    // BACnetBDTEntry: { [0] BACnetHostNPort, [1] mask }; BACnetFDTEntry: { [0] address, [1] TTL, [2] left }
    EXPECT_EQ(ack_value(read(np1, PropertyId::BbmdBroadcastDistributionTable)),
              bytes({0x0E, 0x0E, 0x1C, 10, 1, 0, 1, 0x0F, 0x1A, 0xBA, 0xC0, 0x0F, 0x1C, 255, 255, 255, 255}));
    EXPECT_EQ(ack_value(read(np1, PropertyId::BbmdForeignDeviceTable)),
              bytes({0x0D, 0x06, 10, 1, 0, 9, 0xBA, 0xC0, 0x19, 60, 0x29, 42}));
}

/// Commissioning over BACnet: the alarm parameters take their type, refuse every other one and
/// values out of range, and an accepted value reads back.
TEST_F(BacnetDeviceTest, AlarmParametersAreCheckedAndReadBack) {
    using Encode = std::function<void(Writer&)>;
    const Encode text = [](Writer& w) { w.character_string("x"); };
    const auto real = [](float v) -> Encode { return [v](Writer& w) { w.real(v); }; };
    const auto number = [](std::uint32_t v) -> Encode { return [v](Writer& w) { w.unsigned_(v); }; };
    const auto choice = [](std::uint32_t v) -> Encode { return [v](Writer& w) { w.enumerated(v); }; };
    const auto flags = [](std::uint64_t bits, unsigned count) -> Encode {
        return [=](Writer& w) {
            BitString b;
            for (unsigned i = 0; i < count; ++i) {
                b.set(i, ((bits >> i) & 1u) != 0);
            }
            w.bit_string(b);
        };
    };
    struct Case {
        ObjectId object;
        PropertyId property;
        Encode good;
        Encode bad;  ///< the right type, out of range (empty: every value is allowed)
    };
    const std::vector<Case> cases{
        {ai2, PropertyId::HighLimit, real(70), real(INFINITY)},
        {ai2, PropertyId::LowLimit, real(-5), real(NAN)},
        {ai2, PropertyId::Deadband, real(3), real(-1)},
        {ai2, PropertyId::LimitEnable, flags(0b01, 2), {}},
        {ai2, PropertyId::EventEnable, flags(0b101, 3), {}},
        {ai2, PropertyId::NotifyType, choice(1), choice(2)},
        {ai2, PropertyId::TimeDelay, number(7), number(0x1'0000)},
        {ai2, PropertyId::NotificationClass, number(4), {}},
        {ai2, PropertyId::EventDetectionEnable, [](Writer& w) { w.boolean(false); }, {}},
        {bi2, PropertyId::AlarmValue, choice(0), choice(2)},
    };
    for (const Case& c : cases) {
        const auto id = static_cast<std::uint32_t>(c.property);
        EXPECT_EQ(write(c.object, c.property, text),
                  error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::InvalidDataType)) << id;
        if (c.bad) {
            EXPECT_EQ(write(c.object, c.property, c.bad),
                      error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::ValueOutOfRange)) << id;
        }
        EXPECT_EQ(write(c.object, c.property, c.good), simple_ack(ConfirmedService::WriteProperty)) << id;
        std::array<std::byte, 16> expected{};
        Writer w(expected);
        c.good(w);
        EXPECT_EQ(ack_value(read(c.object, c.property)), std::vector<std::byte>(w.data().begin(), w.data().end())) << id;
    }
}

TEST_F(BacnetDeviceTest, NotificationClassPrioritiesAndAckRequired) {
    EXPECT_EQ(read_value(nc1, PropertyId::Priority, 0).unsigned_value, 3u);  // the array's size
    EXPECT_EQ(read_value(nc1, PropertyId::Priority, 2).unsigned_value, 50u);
    EXPECT_EQ(read(nc1, PropertyId::Priority, 4),
              error(ConfirmedService::ReadProperty, ErrorClass::Property, ErrorCode::InvalidArrayIndex));
    const auto priorities = [&](std::initializer_list<unsigned> v) {
        return write(nc1, PropertyId::Priority, [&](Writer& w) {
            for (const unsigned p : v) {
                w.unsigned_(p);
            }
        });
    };
    EXPECT_EQ(priorities({1, 2, 3}), simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(ack_value(read(nc1, PropertyId::Priority)), bytes({0x21, 1, 0x21, 2, 0x21, 3}));
    // a wrong list changes nothing
    EXPECT_EQ(priorities({9, 256, 9}),
              error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::ValueOutOfRange));
    EXPECT_EQ(priorities({9, 9}),
              error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::InvalidDataType));
    EXPECT_EQ(priorities({9, 9, 9, 9}),
              error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::InvalidDataType));
    EXPECT_EQ(ack_value(read(nc1, PropertyId::Priority)), bytes({0x21, 1, 0x21, 2, 0x21, 3}));
    EXPECT_EQ(write(nc1, PropertyId::AckRequired, [](Writer& w) { w.unsigned_(1); }),
              error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::InvalidDataType));
    EXPECT_EQ(write(nc1, PropertyId::AckRequired,
                    [](Writer& w) {
                        BitString b;
                        b.set(0, false);
                        b.set(1, true);
                        b.set(2, false);
                        w.bit_string(b);
                    }),
              simple_ack(ConfirmedService::WriteProperty));
    EXPECT_EQ(read_value(nc1, PropertyId::AckRequired).bit_string.bits, 0b010u);
}

/// A recipient given by its device instance: a Who-Is asks for it, its I-Am binds the address,
/// and only then do notifications go there (16.10). A third device replaces the oldest binding.
TEST_F(BacnetAlarmTest, DeviceRecipientIsBoundByItsIAm) {
    const auto recipient = [](std::uint32_t instance) {
        return [instance](Writer& w) {
            BitString days, transitions;
            for (unsigned d = 0; d < 7; ++d) {
                days.set(d);
            }
            for (unsigned t = 0; t < 3; ++t) {
                transitions.set(t);
            }
            w.bit_string(days);
            w.time({0, 0, 0, 0});
            w.time({23, 59, 59, 99});
            w.context_object_id(0, {ObjectType::Device, instance});
            w.unsigned_(77);
            w.boolean(false);
            w.bit_string(transitions);
        };
    };
    const auto i_am = [&](std::uint32_t instance) {
        unconfirmed(UnconfirmedService::IAm, [&](Writer& w) {
            w.object_id({ObjectType::Device, instance});
            w.unsigned_(1476);
            w.enumerated(3);
            w.unsigned_(0);
        });
    };
    link.sent.clear();
    std::array<std::byte, 64> request{};
    Writer w(request);
    w.u8(0x00);
    w.u8(5);
    w.u8(invoke);
    w.u8(static_cast<std::uint8_t>(ConfirmedService::WriteProperty));
    w.context_object_id(0, nc1);
    w.context_enumerated(1, static_cast<std::uint32_t>(PropertyId::RecipientList));
    w.opening(3);
    recipient(9)(w);
    w.closing(3);
    dev.receive(client, w.data(), now);
    ASSERT_EQ(link.sent.size(), 2u);  // the Who-Is 9..9 and the acknowledgement
    EXPECT_EQ(link.sent[0].apdu, bytes({0x10, 0x08, 0x09, 9, 0x19, 9}));
    bank.set_input(2, 55);
    run(1500);
    EXPECT_TRUE(notifications().empty());  // no address yet
    i_am(9);
    bank.set_input(2, 30);
    run(1500);
    EXPECT_EQ(notifications(), (std::vector<std::pair<std::uint32_t, std::uint32_t>>{{0, 0}}));  // to-normal, at the client
    // Device_Address_Binding: the storage has two places, the third device replaces the oldest
    const auto bound = [&] {
        std::vector<std::uint32_t> out;
        const auto list = ack_value(read(device, PropertyId::DeviceAddressBinding));
        for (Reader r(list); !r.done();) {
            Value o, net, mac;
            if (!r.application(o) || !r.application(net) || !r.application(mac)) {
                ADD_FAILURE() << "not a BACnetAddressBinding";
                break;
            }
            EXPECT_EQ(mac.octets.size(), 6u);
            out.push_back(o.object_id.instance);
        }
        std::ranges::sort(out);
        return out;
    };
    now += 100;
    i_am(10);
    EXPECT_EQ(bound(), (std::vector<std::uint32_t>{9, 10}));
    now += 100;
    i_am(9);  // heard again: 10 is now the oldest
    now += 100;
    i_am(11);
    EXPECT_EQ(bound(), (std::vector<std::uint32_t>{9, 11}));
    i_am(123);  // our own instance is never bound
    EXPECT_EQ(bound(), (std::vector<std::uint32_t>{9, 11}));
    // the enrollment filter by device finds the object with this recipient only
    const auto enrolled = [&](std::uint32_t instance) {
        return confirmed(ConfirmedService::GetEnrollmentSummary, [&](Writer& e) {
            e.context_enumerated(0, 0);
            e.opening(1);
            e.opening(0);
            e.context_object_id(0, {ObjectType::Device, instance});
            e.closing(0);
            e.context_unsigned(1, 77);
            e.closing(1);
        });
    };
    EXPECT_GT(enrolled(9).size(), 3u);
    EXPECT_EQ(enrolled(8).size(), 3u);
}

TEST_F(BacnetDeviceTest, TrendLogSettingsAndReadRangeByTime) {
    clock_ms = 1'795'869'296'000;
    for (int v = 1; v <= 4; ++v) {
        bank.set_input(0, static_cast<std::uint16_t>(v));
        run(1000);
    }
    // the time stamps of the records, as ReadRange gives them
    const auto range = [&](const std::function<void(Writer&)>& spec) {
        const auto ack = confirmed(ConfirmedService::ReadRange, [&](Writer& w) {
            w.context_object_id(0, tl1);
            w.context_enumerated(1, static_cast<std::uint32_t>(PropertyId::LogBuffer));
            spec(w);
        });
        std::vector<std::pair<DateTime, float>> out;
        Reader r{std::span(ack).subspan(3)};
        ObjectId oid;
        std::uint32_t prop = 0, count = 0;
        BitString f;
        EXPECT_TRUE(r.context_object_id(0, oid) && r.context_enumerated(1, prop) && r.context_bit_string(3, f) &&
                    r.context_unsigned(4, count) && r.opening(5));
        while (!r.failed() && !r.next_is_closing(5)) {
            Value d, t;
            float v = 0;
            BitString status;
            EXPECT_TRUE(r.opening(0) && r.application(d) && r.application(t) && r.closing(0) && r.opening(1) &&
                        r.context_real(2, v) && r.closing(1) && r.context_bit_string(2, status));
            out.emplace_back(DateTime{d.date, t.time}, v);
        }
        return out;
    };
    const auto all = range([](Writer&) {});
    ASSERT_EQ(all.size(), 4u);
    const auto by_time = [&](const DateTime& reference, std::int32_t count) {
        std::vector<float> out;
        for (const auto& [stamp, value] : range([&](Writer& w) {
                 w.opening(7);
                 w.date(reference.date);
                 w.time(reference.time);
                 w.signed_(count);
                 w.closing(7);
             })) {
            out.push_back(value);
        }
        return out;
    };
    // newer than the second record, older than the third: the reference itself is not part of it (15.8.1.1.4.3)
    EXPECT_EQ(by_time(all[1].first, 10), (std::vector<float>{all[2].second, all[3].second}));
    EXPECT_EQ(by_time(all[1].first, 1), (std::vector<float>{all[2].second}));
    EXPECT_EQ(by_time(all[2].first, -1), (std::vector<float>{all[1].second}));
    EXPECT_TRUE(by_time(all[3].first, 1).empty());
    EXPECT_TRUE(by_time(all[0].first, -1).empty());

    // Enable FALSE stops the log and leaves a status record; the interval has a lower limit
    const auto set = [&](PropertyId p, const std::function<void(Writer&)>& v) { return write(tl1, p, v); };
    const auto ok = simple_ack(ConfirmedService::WriteProperty);
    const auto type_error = error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::InvalidDataType);
    EXPECT_EQ(set(PropertyId::Enable, [](Writer& w) { w.unsigned_(0); }), type_error);
    EXPECT_EQ(set(PropertyId::StopWhenFull, [](Writer& w) { w.unsigned_(0); }), type_error);
    EXPECT_EQ(set(PropertyId::LogInterval, [](Writer& w) { w.boolean(true); }), type_error);
    EXPECT_EQ(set(PropertyId::LogInterval, [](Writer& w) { w.unsigned_(9); }),
              error(ConfirmedService::WriteProperty, ErrorClass::Property, ErrorCode::ValueOutOfRange));
    EXPECT_EQ(set(PropertyId::Enable, [](Writer& w) { w.boolean(false); }), ok);
    const std::uint32_t total = read_value(tl1, PropertyId::TotalRecordCount).unsigned_value;
    run(3000);
    EXPECT_EQ(read_value(tl1, PropertyId::TotalRecordCount).unsigned_value, total);
    EXPECT_EQ(set(PropertyId::LogInterval, [](Writer& w) { w.unsigned_(200); }), ok);
    EXPECT_EQ(read_value(tl1, PropertyId::LogInterval).unsigned_value, 200u);
    EXPECT_EQ(set(PropertyId::Enable, [](Writer& w) { w.boolean(true); }), ok);
    run(4000);  // the status record of the switch-on and one record every 2 s
    const std::uint32_t grown = read_value(tl1, PropertyId::TotalRecordCount).unsigned_value - total;
    EXPECT_GE(grown, 3u);
    EXPECT_LE(grown, 4u);
    // Stop_When_Full with a full buffer: nothing more is recorded
    EXPECT_EQ(set(PropertyId::StopWhenFull, [](Writer& w) { w.boolean(true); }), ok);
    run(3000);
    const std::uint32_t full = read_value(tl1, PropertyId::TotalRecordCount).unsigned_value;
    run(6000);
    EXPECT_EQ(read_value(tl1, PropertyId::TotalRecordCount).unsigned_value, full);
}

/// Every service, cut off after each of its octets and with each octet replaced: always exactly one
/// answer to a confirmed request, with its invoke id, and the device goes on working. (What the bytes
/// do beyond the buffer shows the linux-asan preset.)
TEST_F(BacnetAlarmTest, DamagedRequestsGetExactlyOneAnswer) {
    const DateTime when{{126, 11, 28, 6}, {14, 0, 0, 0}};
    const auto recipient_process = [](Writer& w) {
        w.opening(1);
        w.opening(0);
        w.opening(1);
        w.unsigned_(0);
        const std::array<std::byte, 6> mac{std::byte{192}, std::byte{168}, std::byte{77}, std::byte{1}, std::byte{0xBA}, std::byte{0xC0}};
        w.octet_string(mac);
        w.closing(1);
        w.closing(0);
        w.context_unsigned(1, 77);
        w.closing(1);
    };
    const std::vector<std::pair<ConfirmedService, std::function<void(Writer&)>>> requests{
        {ConfirmedService::AcknowledgeAlarm,
         [&](Writer& w) {
             w.context_unsigned(0, 1);
             w.context_object_id(1, ai2);
             w.context_enumerated(2, 3);
             w.context_timestamp(3, when);
             w.context_character_string(4, "operator");
             w.context_timestamp(5, when);
         }},
        {ConfirmedService::GetEnrollmentSummary,
         [&](Writer& w) {
             w.context_enumerated(0, 1);
             recipient_process(w);
             w.context_enumerated(2, 3);
             w.context_enumerated(3, 5);
             w.opening(4);
             w.context_unsigned(0, 0);
             w.context_unsigned(1, 255);
             w.closing(4);
             w.context_unsigned(5, 1);
         }},
        {ConfirmedService::GetEventInformation, [](Writer& w) { w.context_object_id(0, ai2); }},
        {ConfirmedService::SubscribeCov,
         [](Writer& w) {
             w.context_unsigned(0, 3);
             w.context_object_id(1, ai5);
             w.context_boolean(2, false);
             w.context_unsigned(3, 60);
         }},
        {ConfirmedService::SubscribeCovProperty,
         [](Writer& w) {
             w.context_unsigned(0, 3);
             w.context_object_id(1, ai5);
             w.context_boolean(2, false);
             w.context_unsigned(3, 60);
             w.opening(4);
             w.context_enumerated(0, 85);
             w.context_unsigned(1, 1);
             w.closing(4);
             w.context_real(5, 5.0f);
         }},
        {ConfirmedService::ReadProperty,
         [](Writer& w) {
             w.context_object_id(0, mso1);
             w.context_enumerated(1, static_cast<std::uint32_t>(PropertyId::StateText));
             w.context_unsigned(2, 1);
         }},
        {ConfirmedService::ReadPropertyMultiple,
         [](Writer& w) {
             w.context_object_id(0, mso1);
             w.opening(1);
             w.context_enumerated(0, static_cast<std::uint32_t>(PropertyId::StateText));
             w.context_unsigned(1, 2);
             w.context_enumerated(0, 85);
             w.closing(1);
         }},
        {ConfirmedService::WriteProperty,
         [](Writer& w) {
             w.context_object_id(0, ao1);
             w.context_enumerated(1, 85);
             w.opening(3);
             w.real(12);
             w.closing(3);
             w.context_unsigned(4, 8);
         }},
        {ConfirmedService::WritePropertyMultiple,
         [](Writer& w) {
             w.context_object_id(0, ao1);
             w.opening(1);
             w.context_enumerated(0, 85);
             w.opening(2);
             w.real(12);
             w.closing(2);
             w.context_unsigned(3, 8);
             w.closing(1);
         }},
        {ConfirmedService::ReadRange,
         [&](Writer& w) {
             w.context_object_id(0, tl1);
             w.context_enumerated(1, static_cast<std::uint32_t>(PropertyId::LogBuffer));
             w.opening(7);
             w.date(when.date);
             w.time(when.time);
             w.signed_(2);
             w.closing(7);
         }},
        {ConfirmedService::ReadRange,
         [](Writer& w) {
             w.context_object_id(0, tl1);
             w.context_enumerated(1, static_cast<std::uint32_t>(PropertyId::LogBuffer));
             w.opening(3);
             w.unsigned_(1);
             w.signed_(2);
             w.closing(3);
         }},
        {ConfirmedService::DeviceCommunicationControl,
         [](Writer& w) {
             w.context_unsigned(0, 1);
             w.context_enumerated(1, 0);
             w.context_character_string(2, "geheim");
         }},
        {ConfirmedService::ReinitializeDevice,
         [](Writer& w) {
             w.context_enumerated(0, 7);
             w.context_character_string(1, "geheim");
         }},
    };
    const auto one_answer = [&](std::span<const std::byte> apdu, std::string_view what, std::size_t at) {
        link.sent.clear();
        dev.receive(client, apdu, now);
        std::size_t answers = 0;
        for (const Sent& s : link.sent) {  // a write may also ask for a device's address (Who-Is)
            if (s.apdu.size() >= 3 && s.apdu[0] != std::byte{0x10}) {
                ++answers;
                EXPECT_EQ(s.apdu[1], std::byte{invoke});
            }
        }
        EXPECT_EQ(answers, 1u) << what << " at " << at << ", service " << static_cast<int>(apdu[3]);
    };
    for (const auto& [service, body] : requests) {
        std::array<std::byte, 128> buf{};
        Writer w(buf);
        w.u8(0x00);
        w.u8(5);
        w.u8(invoke);
        w.u8(static_cast<std::uint8_t>(service));
        body(w);
        ASSERT_FALSE(w.overflow());
        for (std::size_t n = 4; n <= w.size(); ++n) {
            one_answer(w.data().first(n), "cut", n);
        }
        for (std::size_t n = 4; n < w.size(); ++n) {
            for (const int v : {0x00, 0x0E, 0x1F, 0x2E, 0x3E, 0x75, 0xFF}) {
                const std::byte before = std::exchange(buf[n], static_cast<std::byte>(v));
                if (service != ConfirmedService::DeviceCommunicationControl) {  // may switch the answers off
                    one_answer(w.data(), "replaced", n);
                }
                buf[n] = before;
            }
        }
    }
    EXPECT_EQ(read_value(ai5, PropertyId::ObjectName).text(), "Temperatur");
}

}  // namespace
