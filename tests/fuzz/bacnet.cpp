// SPDX-License-Identifier: EUPL-1.2
// AFL++ harness: BACnet - the B/IP framing (rtos/bacnet/bvll.hpp), the NPDU (npdu.hpp) and the
// device's application layer (rtos/bacnet/device.hpp) behind it. Input: one datagram; if it is
// not a well-formed BVLC message, the whole input is taken as an APDU. After every APDU the
// device runs its timers (COV, events, trend logs) once. A response longer than the device's
// maximum APDU, or one that is not an APDU at all, is a finding.
#include <array>
#include <span>

#include "fuzz_main.hpp"
#include "rtos/bacnet/bvll.hpp"
#include "rtos/bacnet/device.hpp"
#include "rtos/bacnet/npdu.hpp"
#include "rtos/modbus/register_bank.hpp"

namespace bn = rtos::bacnet;
using rtos::modbus::Table;

namespace {

constexpr std::array<std::string_view, 3> states{"a", "b", "c"};
constexpr std::array<bn::PointDef, 6> points{{
    {.type = bn::ObjectType::AnalogInput, .instance = 1, .name = "ai", .value = {Table::Input, 0, 1, true},
     .alarm = {.enabled = true, .notification_class = 1, .high_limit = 10, .low_limit = -10, .deadband = 1,
               .limit_enable = 3}},
    {.type = bn::ObjectType::AnalogOutput, .instance = 1, .name = "ao", .value = {Table::Holding, 0, 2, false},
     .scale = 0.5f, .min_value = 0, .max_value = 1000},
    {.type = bn::ObjectType::BinaryOutput, .instance = 1, .name = "bo", .value = {Table::Holding, 2}},
    {.type = bn::ObjectType::BinaryInput, .instance = 1, .name = "bi", .value = {Table::Input, 1}, .has_fault = true,
     .fault = {Table::Input, 2}, .alarm = {.enabled = true, .notification_class = 1, .alarm_values = 1}},
    {.type = bn::ObjectType::MultiStateValue, .instance = 1, .name = "msv", .value = {Table::Holding, 3},
     .states = states, .alarm = {.enabled = true, .notification_class = 1, .alarm_values = 2}},
    {.type = bn::ObjectType::AnalogValue, .instance = 1, .name = "av", .value = {Table::Holding, 4}},
}};
constexpr std::array<bn::NotificationClassDef, 1> classes{{{.instance = 1, .name = "nc", .ack_required = 7}}};
constexpr std::array<bn::TrendLogDef, 1> trends{
    {{.instance = 1, .name = "tl", .monitored = {bn::ObjectType::AnalogInput, 1}, .interval_s = 1, .records = 8}}};

class CheckingLink final : public bn::Link {
public:
    bool send(const bn::Address&, bool, std::span<const std::byte> apdu) noexcept override {
        if (apdu.empty() || apdu.size() > bn::device_max_apdu) __builtin_trap();
        if ((std::to_integer<unsigned>(apdu[0]) >> 4) > 7) __builtin_trap();
        return true;
    }
    std::size_t port_count() const noexcept override { return 1; }
    bn::PortInfo port(std::size_t) const noexcept override { return {.mode = bn::IpMode::Bbmd}; }
    void encode_bdt(std::size_t, bn::Writer& w) const noexcept override {
        bn::encode_bdt_entry(w, {{0x0A00'0001, 47808}, 0xFFFF'FF00});
    }
    void encode_fdt(std::size_t, bn::Writer& w) const noexcept override {
        bn::encode_fdt_entry(w, {{0x0A00'0002, 47808}, 60, 0}, 30);
    }
};

std::uint64_t clock_ms = 1'795'869'296'000;

}  // namespace

void fuzz_one(std::span<const std::uint8_t> input) {
    static rtos::modbus::RegisterBank<8, 8> bank;
    static bn::DeviceStorage<points.size(), classes.size(), trends.size(), 8, 4, 2> storage;
    static CheckingLink link;
    static bn::Device device{
        {.instance = 1, .name = "fuzz", .password = "pw"},
        {points, classes, trends},
        storage.view(),
        bank,
        {nullptr, [](void*) noexcept { return clock_ms; }, [](void*, std::uint64_t v) noexcept { clock_ms = v; }},
        {nullptr, [](void*, bn::ReinitializeState) noexcept {}}};
    static std::uint32_t now = 1000;
    static bool started = false;
    if (!started) {
        device.attach(link);
        device.start(now);
        started = true;
    }
    const auto data = std::as_bytes(input);
    bn::BbmdTables<4, 4> tables;
    bn::Bvlc b;
    std::span<const std::byte> apdu = data;
    bn::Address source = bn::Address::ip(0, 0xC0A8'0001, 47808);
    if (bn::decode_bvlc(data, b)) {
        if (b.function == bn::BvlcFunction::WriteBdt) {
            (void)tables.write_bdt(b.payload);
            return;
        }
        bn::Npdu n;
        if (!bn::decode_npdu(b.payload, n) || n.network_message) {
            return;
        }
        if (n.payload.size() > b.payload.size()) __builtin_trap();
        source = bn::source_address(n, source);
        apdu = n.payload;
    }
    device.receive(source, apdu, now);
    // vary the inputs between the requests, so the event algorithms move
    bank.set_input(0, static_cast<std::uint16_t>(input.empty() ? 0 : static_cast<std::int8_t>(input[0])));
    bank.set_input(1, static_cast<std::uint16_t>(input.size() & 1));
    now += 300;
    clock_ms += 300;
    device.service(now);
}
