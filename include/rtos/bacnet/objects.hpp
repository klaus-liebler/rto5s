// SPDX-License-Identifier: EUPL-1.2
//
// The BACnet object definitions of a device: constexpr tables (Flash), usually generated from
// the register map schema (register_map_bacnet.hpp), and the run-time state the device keeps
// for them (RAM).
//
//   PointDef  an Analog/Binary/Multi-state Input/Output/Value whose Present_Value is a Modbus
//             register (rtos::modbus::RegisterMap): every protocol sees the same value.
//               analog       engineering value = raw * scale + offset (REAL)
//               binary       raw != 0 -> active (1)
//               multi-state  state n (1..N) <-> raw value state_values[n-1] (empty: n-1)
//             Outputs (AO, BO, MSO) are commandable: a 16-level priority array; the highest
//             non-NULL level is written to the register, relinquishing the last level writes
//             Relinquish_Default. Values (AV, BV, MSV) of holding registers are written directly.
//             An optional fault register (!= 0) sets Reliability (e.g. "no sensor").
//             Intrinsic reporting (AlarmDef): OUT_OF_RANGE for analog, CHANGE_OF_STATE for binary
//             and multi-state, CHANGE_OF_RELIABILITY for faults.
//   NotificationClassDef  priorities and Ack_Required of a class; recipients are written at run time.
//   TrendLogDef  a polled Trend Log of a point's Present_Value.
//
// Writable configuration (limits, COV increment, recipients, trend log settings ...) lives in
// RAM only: it starts from the definitions after every restart.
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>

#include "rtos/bacnet/npdu.hpp"
#include "rtos/bacnet/types.hpp"
#include "rtos/modbus/modbus.hpp"

namespace rtos::bacnet {

struct RegisterRef {
    modbus::Table table = modbus::Table::Input;
    std::uint16_t address = 0;
    std::uint8_t words = 1;  ///< 1 or 2 (32 bit, high word first)
    bool is_signed = false;
};

struct AlarmDef {
    bool enabled = false;
    std::uint32_t notification_class = 0;
    std::uint8_t event_enable = transition::all;
    NotifyType notify_type = NotifyType::Alarm;
    std::uint16_t time_delay_s = 0;
    // analog (OUT_OF_RANGE)
    float high_limit = 0, low_limit = 0, deadband = 0;
    std::uint8_t limit_enable = 0;
    /// binary: the alarm value (0 inactive, 1 active); multi-state: bit n-1 = state n is an alarm state
    std::uint32_t alarm_values = 0;
};

struct PointDef {
    ObjectType type = ObjectType::AnalogInput;
    std::uint32_t instance = 0;
    std::string_view name{};
    std::string_view description{};
    RegisterRef value;
    // analog
    Units units = Units::NoUnits;
    float scale = 1, offset = 0;
    float min_value = -std::numeric_limits<float>::max(), max_value = std::numeric_limits<float>::max();
    float cov_increment = 1;
    // binary
    std::string_view inactive_text = "inactive", active_text = "active";
    // multi-state
    std::span<const std::string_view> states{};
    std::span<const std::uint16_t> state_values{};
    // fault register: != 0 -> Reliability = fault_reliability
    bool has_fault = false;
    RegisterRef fault{};
    Reliability fault_reliability = Reliability::NoSensor;
    /// Relinquish_Default of a commandable output (engineering value, 0/1, state number).
    float relinquish_default = 0;
    AlarmDef alarm{};
};

struct NotificationClassDef {
    std::uint32_t instance = 0;
    std::string_view name{};
    std::string_view description{};
    std::array<std::uint8_t, 3> priority{255, 255, 255};  ///< to-offnormal, to-fault, to-normal
    std::uint8_t ack_required = 0;                       ///< transition bits
};

struct TrendLogDef {
    std::uint32_t instance = 0;
    std::string_view name{};
    std::string_view description{};
    ObjectId monitored{};             ///< a point of the device; its Present_Value is logged
    std::uint32_t interval_s = 60;
    std::uint32_t records = 0;        ///< Buffer_Size (records in DeviceStorage::Records)
};

// ---- object classes ------------------------------------------------------------------------------
[[nodiscard]] constexpr bool is_analog(ObjectType t) noexcept {
    return t == ObjectType::AnalogInput || t == ObjectType::AnalogOutput || t == ObjectType::AnalogValue;
}
[[nodiscard]] constexpr bool is_binary(ObjectType t) noexcept {
    return t == ObjectType::BinaryInput || t == ObjectType::BinaryOutput || t == ObjectType::BinaryValue;
}
[[nodiscard]] constexpr bool is_multistate(ObjectType t) noexcept {
    return t == ObjectType::MultiStateInput || t == ObjectType::MultiStateOutput || t == ObjectType::MultiStateValue;
}
[[nodiscard]] constexpr bool is_point(ObjectType t) noexcept { return is_analog(t) || is_binary(t) || is_multistate(t); }
[[nodiscard]] constexpr bool is_commandable(ObjectType t) noexcept {
    return t == ObjectType::AnalogOutput || t == ObjectType::BinaryOutput || t == ObjectType::MultiStateOutput;
}
[[nodiscard]] constexpr bool is_input(ObjectType t) noexcept {
    return t == ObjectType::AnalogInput || t == ObjectType::BinaryInput || t == ObjectType::MultiStateInput;
}

/// Compile-time checks of a table (generated code static_asserts them).
template <std::size_t N>
[[nodiscard]] constexpr bool points_valid(const std::array<PointDef, N>& p) noexcept {
    for (std::size_t i = 0; i < N; ++i) {
        const PointDef& d = p[i];
        if (!is_point(d.type) || d.instance >= max_instance || d.name.empty() || d.value.words < 1 ||
            d.value.words > 2 || d.scale == 0) {
            return false;
        }
        if (is_commandable(d.type) && d.value.table != modbus::Table::Holding) {
            return false;  // an output needs a holding register
        }
        if (is_multistate(d.type) && (d.states.empty() || d.states.size() > 32 ||
                                      (!d.state_values.empty() && d.state_values.size() != d.states.size()))) {
            return false;
        }
        for (std::size_t j = 0; j < i; ++j) {
            if ((p[j].type == d.type && p[j].instance == d.instance) || p[j].name == d.name) {
                return false;  // object identifiers and names are unique in a device (12.1.1)
            }
        }
    }
    return true;
}

// ---- run-time state ---------------------------------------------------------------------------------
inline constexpr float null_priority = std::numeric_limits<float>::quiet_NaN();

struct EventRuntime {
    EventState state = EventState::Normal;
    std::uint8_t acked = transition::all;
    std::array<DateTime, 3> stamps{};
    EventState pending = EventState::Normal;
    std::uint32_t pending_since_ms = 0;
    bool detection_enable = true;
    // writable copies of the AlarmDef
    std::uint32_t notification_class = 0;
    std::uint8_t event_enable = 0;
    NotifyType notify_type = NotifyType::Alarm;
    std::uint16_t time_delay_s = 0;
    float high_limit = 0, low_limit = 0, deadband = 0;
    std::uint8_t limit_enable = 0;
    std::uint32_t alarm_values = 0;
    // AcknowledgeAlarm: ACK_NOTIFICATIONs still to send (service()), with the acknowledgment time
    std::uint8_t ack_notify = 0;
    DateTime ack_time{};
};

struct PointState {
    bool out_of_service = false;
    float oos_value = 0;  ///< Present_Value while out of service (inputs and values)
    Reliability oos_reliability = Reliability::NoFaultDetected;
    float cov_increment = 1;
    std::array<float, 16> priority{};
    float relinquish_default = 0;
    EventRuntime event{};
};

/// A Recipient_List entry (BACnetDestination).
struct Destination {
    std::uint8_t valid_days = 0x7F;  ///< bit 0 Monday .. bit 6 Sunday
    Time from{0, 0, 0, 0};
    Time to{23, 59, 59, 99};
    bool by_device = false;
    std::uint32_t device_instance = 0;
    Address address{};
    std::uint32_t process_id = 0;
    bool confirmed = false;
    std::uint8_t transitions = transition::all;
};
inline constexpr std::size_t max_recipients = 4;

struct NotificationClassState {
    std::array<std::uint8_t, 3> priority{};
    std::uint8_t ack_required = 0;
    std::array<Destination, max_recipients> recipients{};
    std::uint8_t recipient_count = 0;
};

/// One trend log record: UTC time, the value or a log status.
struct LogRecord {
    std::uint32_t unix_s = 0;
    float value = 0;
    std::uint8_t hundredths = 0;
    std::uint8_t datum = 0;  ///< BACnetLogRecord logDatum choice: 0 log-status, 2 real, 3 enumerated, 4 unsigned
    std::uint8_t flags = 0;  ///< status flags (values) or log status bits (log-status)
    std::uint8_t has_flags = 0;
};

struct TrendState {
    bool enable = true;
    bool stop_when_full = false;
    std::uint32_t interval_cs = 6000;  ///< Log_Interval in hundredths of a second
    std::uint32_t head = 0;            ///< next write position
    std::uint32_t count = 0;           ///< Record_Count
    std::uint32_t total = 0;           ///< Total_Record_Count = sequence number of the newest record
    std::uint32_t next_ms = 0;
    bool clock_was_valid = false;
};

struct CovSubscription {
    bool active = false;
    Address subscriber{};
    std::uint32_t process_id = 0;
    ObjectId object{};
    bool by_property = false;  ///< SubscribeCOVProperty
    PropertyId property = PropertyId::PresentValue;
    bool has_increment = false;
    float increment = 0;
    std::uint32_t lifetime_s = 0;  ///< 0: indefinite
    std::uint32_t expires_ms = 0;
    float last_value = 0;
    std::uint8_t last_flags = 0;
    bool initial = false;  ///< the notification after a (re)subscription is still due (13.14.2)
};

/// Device_Address_Binding: a device instance learned from I-Am.
struct Binding {
    bool used = false;
    std::uint32_t instance = 0;
    Address address{};
    std::uint32_t learned_ms = 0;
};

/// Everything a Device keeps in RAM, sized at compile time.
struct Storage {
    std::span<PointState> points;
    std::span<NotificationClassState> classes;
    std::span<TrendState> trends;
    std::span<LogRecord> records;
    std::span<CovSubscription> cov;
    std::span<Binding> bindings;
};

/// An array without an initializer: the state types have non-zero defaults (NULL priorities,
/// unspecified time stamps, ...), with which a static DeviceStorage would be a constant-initialized
/// object in .data - its image in Flash (18 KB for the FCU). In the union it is zero-initialized
/// (.bss); the Device constructor assigns every element it uses (the elements are trivially
/// copyable: the assignment begins their lifetime).
template <class T, std::size_t N>
union Uninitialized {
    static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>);
    std::array<T, N> items;
    Uninitialized() noexcept {}
};

template <std::size_t Points, std::size_t Classes, std::size_t Trends, std::size_t Records,
          std::size_t CovSubscriptions = 16, std::size_t Bindings = 8>
struct DeviceStorage {
    Uninitialized<PointState, Points> points;
    Uninitialized<NotificationClassState, Classes> classes;
    Uninitialized<TrendState, Trends> trends;
    Uninitialized<LogRecord, Records> records;
    Uninitialized<CovSubscription, CovSubscriptions> cov;
    Uninitialized<Binding, Bindings> bindings;

    [[nodiscard]] Storage view() noexcept {
        return {points.items, classes.items, trends.items, records.items, cov.items, bindings.items};
    }
};

}  // namespace rtos::bacnet
