// SPDX-License-Identifier: EUPL-1.2
//
// The implementation under test for independent CANopen masters (emulation/conformance/canopen):
// rtos::canopen::Slave over a test dictionary with every value source and data type the slave
// serves, in virtual time, driven over stdin/stdout. The master's script sees a CAN bus:
//
//   > rx <id> <hex>     a frame to the slave (id hexadecimal, 0..8 data bytes)
//   > run <ms>          advance time in 1 ms steps (tick); stops early once the slave sent something
//   > set i|h <address> <value>   write an input or holding register
//   > get h <address>   < val <value>
//   > od                the dictionary: < obj <index> <code> <name> / < ent <index> <sub> <type> <bits> <access> <name>
//   > restart           power on again (registers to their defaults)
//   < tx <id> <hex>     a frame the slave sent
//   < ev <event>        what a received frame did (state_changed, reset_node, ...)
//   < ok <now_ms>       end of the answer
#include <array>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>

#include "rtos/canopen/pdo.hpp"
#include "rtos/canopen/slave.hpp"
#include "rtos/ethercat/object_dictionary.hpp"
#include "rtos/modbus/register_bank.hpp"

namespace {

namespace co = rtos::canopen;
namespace ec = rtos::ethercat;

constexpr ec::DeviceInfo device{.name = "rto5s CANopen IUT", .hardware_version = "1", .software_version = "1.0",
                                .vendor_id = 0, .product_code = 0x434F, .revision = 1, .serial = 0x1234'5678};
constexpr ec::StandardEntries standard = ec::standard_entries(device);
constexpr std::string_view long_text = "A visible string longer than seven bytes: segments, or a block";

constexpr std::array blob_entries{
    ec::count_entry(2),
    ec::OdEntry{.subindex = 1, .data_type = ec::dtype::octet_string, .bits = 64, .access = ec::access::read_write,
                .source = ec::Source::holding, .address = 8, .name = "Blob"},
    ec::OdEntry{.subindex = 2, .data_type = ec::dtype::visible_string, .bits = 8 * long_text.size(), .access = ec::access::read,
                .source = ec::Source::string, .text = long_text, .name = "Text"}};
constexpr std::array constant_entry{
    ec::OdEntry{.subindex = 0, .data_type = ec::dtype::uint8, .bits = 8, .access = ec::access::read, .value = 0x2A, .name = "Answer"}};
constexpr std::array inputs_entries{
    ec::count_entry(3),
    ec::OdEntry{.subindex = 1, .data_type = ec::dtype::uint16, .bits = 16, .access = ec::access::read | ec::access::txpdo,
                .source = ec::Source::input, .address = 0, .name = "Level"},
    ec::OdEntry{.subindex = 2, .data_type = ec::dtype::int32, .bits = 32, .access = ec::access::read | ec::access::txpdo,
                .source = ec::Source::input, .address = 1, .name = "Position", .is_signed = true},
    ec::OdEntry{.subindex = 3, .data_type = ec::dtype::int16, .bits = 16, .access = ec::access::read | ec::access::txpdo,
                .source = ec::Source::input, .address = 3, .name = "Temperature", .is_signed = true}};
constexpr std::array outputs_entries{
    ec::count_entry(3),
    ec::OdEntry{.subindex = 1, .data_type = ec::dtype::uint16, .bits = 16, .access = ec::access::read_write | ec::access::rxpdo,
                .source = ec::Source::holding, .address = 0, .name = "Valve"},
    ec::OdEntry{.subindex = 2, .data_type = ec::dtype::uint16, .bits = 16, .access = ec::access::read | ec::access::write_preop,
                .source = ec::Source::holding, .address = 7, .name = "Mode"},
    ec::OdEntry{.subindex = 3, .data_type = ec::dtype::int16, .bits = 16, .access = ec::access::read_write | ec::access::rxpdo,
                .source = ec::Source::holding, .address = 2, .name = "Setpoint", .is_signed = true}};
constexpr std::array config_entries{
    ec::count_entry(1),
    ec::OdEntry{.subindex = 1, .data_type = ec::dtype::uint32, .bits = 32, .access = ec::access::read_write,
                .source = ec::Source::holding, .address = 4, .name = "Speed"}};
constexpr std::array<ec::OdObject, 5> application{
    ec::OdObject{.index = 0x2000, .code = ec::object_record, .name = "Blobs", .entries = blob_entries},
    ec::OdObject{.index = 0x2001, .code = ec::object_var, .name = "Answer", .entries = constant_entry},
    ec::OdObject{.index = 0x6000, .code = ec::object_record, .name = "Inputs", .entries = inputs_entries},
    ec::OdObject{.index = 0x7000, .code = ec::object_record, .name = "Outputs", .entries = outputs_entries},
    ec::OdObject{.index = 0x8000, .code = ec::object_record, .name = "Configuration", .entries = config_entries}};
constexpr auto od = ec::join_objects(co::standard_objects(standard), application);
static_assert(co::valid_dictionary(od));

// RPDO1 (200h): Valve, Setpoint. TPDO1 (180h, on change): Level, Position. TPDO2 (280h, every SYNC):
// Temperature. TPDO3: not valid, free for the master to configure.
constexpr std::array<std::uint32_t, 5> pdo_map{0x70000110, 0x70000310, 0x60000110, 0x60000220, 0x60000310};
constexpr std::array<co::PdoDefault, 1> rpdo_defaults{{{.function_code = 0x200, .count = 2, .first = 0}}};
constexpr std::array<co::PdoDefault, 3> tpdo_defaults{{
    {.function_code = 0x180, .count = 2, .first = 2},
    {.function_code = 0x280, .transmission = 1, .count = 1, .first = 4},
    {.count = 0},
}};
constexpr co::PdoTables pdos{.rpdo = rpdo_defaults, .tpdo = tpdo_defaults, .map = pdo_map};
static_assert(co::valid_pdos(pdos));

constexpr std::uint8_t node = 0x20;

struct Iut {
    rtos::modbus::RegisterBank<16, 16> bank;
    co::Slave<32, 256, 1, 3, 2> slave{od, bank, {.node_id = node, .heartbeat_ms = 0, .sdo_timeout_ms = 1000}, pdos};
    std::uint32_t now = 1000;

    explicit Iut(std::uint32_t at) : now(at) {
        defaults();
        slave.boot(now);
    }
    void defaults() {
        for (std::uint16_t a = 0; a < 16; ++a) {
            bank.set_holding(a, 0);
        }
        bank.set_holding(4, 0), bank.set_holding(5, 1500);  // Speed 1500
        bank.set_input(0, 42);
        bank.set_input(1, 0xFFFF), bank.set_input(2, 0xFF38);  // Position -200
        bank.set_input(3, static_cast<std::uint16_t>(-15));     // Temperature -15
    }
};

std::string hex(const co::Frame& f) {
    std::string s;
    char b[3];
    for (std::size_t i = 0; i < f.length; ++i) {
        std::snprintf(b, sizeof b, "%02x", f.data[i]);
        s += b;
    }
    return s;
}

void flush(Iut& iut, bool& any) {
    co::Frame f;
    while (iut.slave.pop(f)) {
        std::printf("tx %x %s\n", f.id, hex(f).c_str());
        any = true;
    }
}

const char* event_name(co::Event e) {
    switch (e) {
        case co::Event::state_changed: return "state_changed";
        case co::Event::reset_node: return "reset_node";
        case co::Event::reset_communication: return "reset_communication";
        case co::Event::store_parameters: return "store_parameters";
        case co::Event::restore_defaults: return "restore_defaults";
        default: return nullptr;
    }
}

}  // namespace

int main() {
    auto iut = std::make_unique<Iut>(1000);
    bool any = false;
    flush(*iut, any);  // the boot-up message is the master's to see: it goes out with the first answer
    std::string line;
    while (std::getline(std::cin, line)) {
        std::istringstream in(line);
        std::string cmd;
        in >> cmd;
        any = false;
        if (cmd == "rx") {
            std::string id, data;
            in >> id >> data;
            co::Frame f{.id = static_cast<std::uint16_t>(std::stoul(id, nullptr, 16)),
                        .length = static_cast<std::uint8_t>(data.size() / 2)};
            for (std::size_t i = 0; i < f.length && i < 8; ++i) {
                f.data[i] = static_cast<std::uint8_t>(std::stoul(data.substr(2 * i, 2), nullptr, 16));
            }
            const co::Event e = iut->slave.receive(f, iut->now);
            if (e == co::Event::reset_node) {
                iut->defaults();
            }
            if (const char* n = event_name(e)) {
                std::printf("ev %s\n", n);
            }
            flush(*iut, any);
        } else if (cmd == "run") {
            std::uint32_t ms = 0;
            in >> ms;
            for (std::uint32_t t = 0; t < ms && !any; ++t) {
                ++iut->now;
                iut->slave.tick(iut->now);
                flush(*iut, any);
            }
        } else if (cmd == "set" || cmd == "get") {
            std::string table;
            unsigned address = 0, value = 0;
            in >> table >> address >> value;
            const auto a = static_cast<std::uint16_t>(address);
            if (cmd == "get") {
                std::printf("val %u\n", table == "h" ? iut->bank.holding(a) : iut->bank.input(a));
            } else if (table == "h") {
                iut->bank.set_holding(a, static_cast<std::uint16_t>(value));
            } else {
                iut->bank.set_input(a, static_cast<std::uint16_t>(value));
            }
        } else if (cmd == "od") {
            for (const ec::OdObject& o : od) {
                std::printf("obj %04x %u %.*s\n", o.index, o.code, static_cast<int>(o.name.size()), o.name.data());
                for (const ec::OdEntry& e : o.entries) {
                    const std::string_view n = e.name.empty() ? o.name : e.name;
                    std::printf("ent %04x %u %u %u %u %.*s\n", o.index, e.subindex, e.data_type, e.bits, e.access,
                                static_cast<int>(n.size()), n.data());
                }
            }
        } else if (cmd == "restart") {
            iut = std::make_unique<Iut>(iut->now);
            flush(*iut, any);
        } else if (!cmd.empty()) {
            std::printf("error unknown command %s\n", cmd.c_str());
        }
        std::printf("ok %u\n", iut->now);
        std::fflush(stdout);
    }
}
