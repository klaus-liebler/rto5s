// SPDX-License-Identifier: MIT
//
// The implementation under test for the VTS scripts (emulation/conformance/vts/vts.py): the
// rto5s network stack with net::BacnetIpServer and a bacnet::Device with one object of each
// kind, in virtual time, driven over stdin/stdout (the test device is 192.168.77.1:47808):
//
//   > rx u|b <hex>     a BACnet/IP datagram from the TD (unicast to the IUT, or subnet broadcast)
//   > run <ms>         advance time in 1 ms steps until the IUT sends something or <ms> passed
//   > restart          a fresh stack and device (between scripts)
//   > set <table> <address> <value>   write a register (h: holding, i: input)
//   < tx u|b <hex>     a datagram the IUT sent (to the TD, or b: to the subnet broadcast)
//   < ok <now_ms>      end of the answer
//
// The objects match tests/vts/iut.tpi (the EPICS the scripts read values from). A
// ReinitializeDevice COLDSTART/WARMSTART boots a fresh stack and device, as the firmware does;
// time goes on.
#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "../net_grant.hpp"
#include "../net_fixture.hpp"
#include "rtos/bacnet/device.hpp"
#include "rtos/modbus/register_bank.hpp"
#include "rtos/net/bacnet_ip.hpp"

namespace {

using namespace test;
namespace bn = rtos::bacnet;
using rtos::modbus::Table;

constexpr std::uint16_t bip = 47808;
constexpr Ipv4Address subnet_broadcast = Ipv4Address::from(192, 168, 77, 255);

constexpr std::array<std::string_view, 3> fan_states{"aus", "stufe 1", "stufe 2"};
constexpr std::array<std::string_view, 4> mode_states{"auto", "hand", "aus", "service"};

// holding: 0 AO1, 1 AV1, 2 BO1, 3 BV1, 4 MSO1, 5 MSV1, 6 AV2, 7 AV3, 8 BV2, 9 BV3, 10 MSV2
// input: 0 AI1, 1 AI2, 2 BI1, 3 BI2, 4 BI2 fault, 5 MSI1, 6 MSI2
constexpr std::array<bn::PointDef, 17> points{{
    {.type = bn::ObjectType::AnalogInput, .instance = 1, .name = "AI Temperatur", .description = "Vorlauf",
     .value = {Table::Input, 0, 1, true}, .units = bn::Units::DegreesCelsius, .scale = 0.1f, .cov_increment = 1},
    {.type = bn::ObjectType::AnalogInput, .instance = 2, .name = "AI Druck", .description = "Druck",
     .value = {Table::Input, 1, 1, true}, .units = bn::Units::Percent,
     .alarm = {.enabled = true, .notification_class = 1, .time_delay_s = 0, .high_limit = 50, .low_limit = 10,
               .deadband = 2, .limit_enable = bn::limit_enable::low | bn::limit_enable::high}},
    {.type = bn::ObjectType::AnalogOutput, .instance = 1, .name = "AO Ventil", .description = "Ventil",
     .value = {Table::Holding, 0}, .units = bn::Units::Percent, .scale = 0.1f, .min_value = 0, .max_value = 100},
    {.type = bn::ObjectType::AnalogValue, .instance = 1, .name = "AV Sollwert", .description = "Sollwert",
     .value = {Table::Holding, 1, 1, true}, .units = bn::Units::DegreesCelsius, .scale = 0.1f,
     .cov_increment = 5},
    {.type = bn::ObjectType::BinaryInput, .instance = 1, .name = "BI Schalter", .description = "Schalter",
     .value = {Table::Input, 2}},
    {.type = bn::ObjectType::BinaryInput, .instance = 2, .name = "BI Stoerung", .description = "Stoerung",
     .value = {Table::Input, 3}, .has_fault = true, .fault = {Table::Input, 4},
     .alarm = {.enabled = true, .notification_class = 1, .alarm_values = 1}},
    {.type = bn::ObjectType::BinaryOutput, .instance = 1, .name = "BO Pumpe", .description = "Pumpe",
     .value = {Table::Holding, 2}},
    {.type = bn::ObjectType::BinaryValue, .instance = 1, .name = "BV Freigabe", .description = "Freigabe",
     .value = {Table::Holding, 3}},
    {.type = bn::ObjectType::MultiStateInput, .instance = 1, .name = "MSI Luefter", .description = "Luefter",
     .value = {Table::Input, 5}, .states = fan_states},
    {.type = bn::ObjectType::MultiStateOutput, .instance = 1, .name = "MSO Luefter", .description = "Luefter",
     .value = {Table::Holding, 4}, .states = fan_states, .relinquish_default = 1},
    {.type = bn::ObjectType::MultiStateValue, .instance = 1, .name = "MSV Betriebsart", .description = "Betriebsart",
     .value = {Table::Holding, 5}, .states = mode_states},
    // more objects of the kinds the scripts name most (OBJECTn = analog-value, 2 ...)
    {.type = bn::ObjectType::AnalogValue, .instance = 2, .name = "AV Grenzwert", .description = "Grenzwert",
     .value = {Table::Holding, 6, 1, true}, .units = bn::Units::Percent, .scale = 0.1f},
    {.type = bn::ObjectType::AnalogValue, .instance = 3, .name = "AV Faktor", .description = "Faktor",
     .value = {Table::Holding, 7, 1, true}, .units = bn::Units::NoUnits, .scale = 0.1f},
    {.type = bn::ObjectType::BinaryValue, .instance = 2, .name = "BV Handbetrieb", .description = "Handbetrieb",
     .value = {Table::Holding, 8}},
    {.type = bn::ObjectType::BinaryValue, .instance = 3, .name = "BV Quittung", .description = "Quittung",
     .value = {Table::Holding, 9}},
    {.type = bn::ObjectType::MultiStateInput, .instance = 2, .name = "MSI Klappe", .description = "Klappe",
     .value = {Table::Input, 6}, .states = fan_states},
    {.type = bn::ObjectType::MultiStateValue, .instance = 2, .name = "MSV Modus", .description = "Modus",
     .value = {Table::Holding, 10}, .states = mode_states},
}};
static_assert(bn::points_valid(points));
constexpr std::array<bn::NotificationClassDef, 1> classes{{
    {.instance = 1, .name = "NC Stoerungen", .description = "Stoerungen", .priority = {100, 50, 200},
     .ack_required = bn::transition::to_offnormal | bn::transition::to_fault},
}};
constexpr std::array<bn::TrendLogDef, 1> trends{{
    {.instance = 1, .name = "TL Temperatur", .description = "Temperatur",
     .monitored = {bn::ObjectType::AnalogInput, 1}, .interval_s = 60, .records = 16},
}};

/// 2026-01-14 08:00:00 UTC (a Wednesday).
constexpr std::uint64_t clock_start_ms = 1'768'377'600'000ull;

class Iut : public NetTest {
public:
    rtos::modbus::RegisterBank<16, 16> bank;
    bn::DeviceStorage<points.size(), classes.size(), trends.size(), 16, 8, 4> storage;
    std::int64_t clock_offset_ms = 0;  // set by TimeSynchronization
    static std::uint64_t read_clock(void* c) noexcept {
        auto* self = static_cast<Iut*>(c);
        return clock_start_ms + self->now + static_cast<std::uint64_t>(self->clock_offset_ms);
    }
    static void set_clock(void* c, std::uint64_t v) noexcept {
        auto* self = static_cast<Iut*>(c);
        self->clock_offset_ms = static_cast<std::int64_t>(v - clock_start_ms - self->now);
    }
    bool reboot = false;  // ReinitializeDevice: main() replaces this instance
    static void reinitialize(void* c, bn::ReinitializeState) noexcept { static_cast<Iut*>(c)->reboot = true; }
    bn::Device device{bn::DeviceConfig{.instance = 481641, .name = "rto5s VTS IUT", .description = "VTS",
                                       .location = "Labor", .vendor_name = "rto5s", .vendor_id = 0,
                                       .model_name = "rto5s", .firmware_revision = "1",
                                       .application_software_version = "1", .password = "filister"},
                      {points, classes, trends}, storage.view(), bank, {this, &read_clock, &set_clock},
                      {this, &reinitialize}};
    rtos::net::BacnetIpServer<TestStack> server{stack, device};

    void TestBody() override {}
    [[nodiscard]] std::uint32_t time_ms() const { return now; }

    void begin(std::uint32_t at_ms = 0) {
        SetUp();
        if (at_ms != 0) {
            now = at_ms;
        }
        bank.set_input(0, 215);   // 21.5 °C
        bank.set_input(1, 30);    // within the limits
        bank.set_holding(1, 200);
        ASSERT_TRUE(server.start(granted(server)));
        step(0);
    }

    void step(std::uint32_t advance_ms) {
        poll(advance_ms);
        server.service();
        poll();
    }

    /// The BACnet datagrams sent since the last call.
    std::vector<std::string> output() {
        std::vector<std::string> out;
        for (const Frame& f : sent()) {
            if (f.ethertype() != ethertype_ipv4 || f.ip_protocol() != ip_proto_udp || f.udp_src_port() != bip) {
                continue;
            }
            const auto p = f.udp_payload();
            std::string hex;
            for (const char c : p) {
                char b[3];
                std::snprintf(b, sizeof b, "%02x", static_cast<unsigned char>(c));
                hex += b;
            }
            out.push_back(std::string("tx ") + (f.ip_dst() == subnet_broadcast ? "b " : "u ") + hex);
        }
        return out;
    }

    void receive(bool broadcast, const std::vector<std::byte>& data) {
        deliver(udp(bip, bip, data, broadcast ? subnet_broadcast : device_ip));
        server.service();
        poll();
    }
};

std::vector<std::byte> from_hex(const std::string& s) {
    std::vector<std::byte> out;
    for (std::size_t i = 0; i + 1 < s.size(); i += 2) {
        out.push_back(static_cast<std::byte>(std::stoi(s.substr(i, 2), nullptr, 16)));
    }
    return out;
}

}  // namespace

int main() {
    auto iut = std::make_unique<Iut>();
    iut->begin();
    (void)iut->output();
    std::string line;
    while (std::getline(std::cin, line)) {
        std::istringstream in(line);
        std::string cmd;
        in >> cmd;
        std::vector<std::string> out;
        if (cmd == "rx") {
            std::string kind, hex;
            in >> kind >> hex;
            iut->receive(kind == "b", from_hex(hex));
            out = iut->output();
        } else if (cmd == "run") {
            std::uint32_t ms = 0;
            in >> ms;
            for (std::uint32_t t = 0; t < ms && out.empty(); ++t) {
                iut->step(1);
                out = iut->output();
                if (iut->reboot) {
                    const std::uint32_t at = iut->time_ms();
                    iut = std::make_unique<Iut>();
                    iut->begin(at);
                    out = iut->output();  // the I-Am of the restart
                }
            }
        } else if (cmd == "restart") {
            iut = std::make_unique<Iut>();
            iut->begin();
            (void)iut->output();
        } else if (cmd == "set") {
            std::string table;
            unsigned address = 0;
            unsigned value = 0;
            in >> table >> address >> value;
            if (table == "h") {
                iut->bank.set_holding(static_cast<std::uint16_t>(address), static_cast<std::uint16_t>(value));
            } else {
                iut->bank.set_input(static_cast<std::uint16_t>(address), static_cast<std::uint16_t>(value));
            }
        } else if (!cmd.empty()) {
            std::cout << "error unknown command " << cmd << "\n";
        }
        for (const auto& o : out) {
            std::cout << o << "\n";
        }
        std::cout << "ok " << iut->time_ms() << std::endl;
    }
    return 0;
}
