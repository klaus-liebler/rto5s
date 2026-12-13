// SPDX-License-Identifier: EUPL-1.2
//
// The BACnet application layer of a device (ANSI/ASHRAE 135-2020), independent of the data
// link: it takes APDUs from a Link (rtos/net/bacnet_ip.hpp for BACnet/IP) and hands its own
// APDUs back to it. Objects: Device, the points of a PointDef table (rtos/bacnet/objects.hpp),
// Notification Class, Trend Log and one Network Port per port of the link.
//
// Services (server side; no segmentation, unconfirmed notifications only):
//   Who-Is/I-Am, Who-Has/I-Have, ReadProperty, ReadPropertyMultiple, WriteProperty,
//   WritePropertyMultiple, SubscribeCOV, SubscribeCOVProperty (UnconfirmedCOVNotification),
//   DeviceCommunicationControl, ReinitializeDevice, TimeSynchronization, UTCTimeSynchronization,
//   ReadRange (Trend Log buffers), GetEventInformation, GetAlarmSummary, GetEnrollmentSummary,
//   AcknowledgeAlarm, intrinsic reporting (UnconfirmedEventNotification to the recipients of
//   the Notification Class objects).
//   Not supported: segmentation (Abort segmentation-not-supported), confirmed notifications
//   (a subscription or recipient asking for them is refused), object creation/deletion, files.
//
// Threading: one thread (the network thread) calls receive(), service() and the queries. The
// register map synchronises with the application (rtos::modbus::RegisterBank's guard).
//
// Time: receive()/service() get the monotonic milliseconds of the network thread; the wall
// clock is the Clock (SNTP in the firmware). Without a valid wall clock Local_Date/Local_Time
// read as unspecified and the trend logs pause; a (UTC)TimeSynchronization sets the clock
// only if the Clock accepts it (set_unix_ms).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <inplace_vector>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/bacnet/apdu.hpp"
#include "rtos/bacnet/bvll.hpp"
#include "rtos/bacnet/codec.hpp"
#include "rtos/bacnet/npdu.hpp"
#include "rtos/bacnet/objects.hpp"
#include "rtos/modbus/modbus.hpp"
#include "rtos/trace.hpp"

namespace rtos::bacnet {

/// What the device shows of a link port (Network Port object).
struct PortInfo {
    std::string_view name = "port";
    bool up = false;
    std::uint32_t ip = 0, mask = 0, gateway = 0;
    std::uint16_t udp_port = default_udp_port;
    bool dhcp = false;
    float link_speed = 0;  ///< bits per second (0: unknown)
    IpMode mode = IpMode::Normal;
    std::uint16_t network_number = 0;
    Reliability reliability = Reliability::NoFaultDetected;
    // BBMD
    bool accept_fd_registrations = false;
    // foreign device
    BipAddress fd_bbmd{};
    std::uint16_t fd_ttl_s = 0;
};

/// The data link the device sends through (implemented by the B/IP server).
class Link {
public:
    /// Send `apdu` (NPDU and BVLC added by the link). A broadcast destination with link
    /// all_links goes out on every port.
    virtual bool send(const Address& destination, bool expecting_reply, std::span<const std::byte> apdu) noexcept = 0;
    [[nodiscard]] virtual std::size_t port_count() const noexcept = 0;
    [[nodiscard]] virtual PortInfo port(std::size_t index) const noexcept = 0;
    /// Network Port BBMD_Broadcast_Distribution_Table / BBMD_Foreign_Device_Table (BBMD mode).
    virtual void encode_bdt(std::size_t index, Writer& w) const noexcept = 0;
    virtual void encode_fdt(std::size_t index, Writer& w) const noexcept = 0;
    /// A request of `from` was answered (trace.hpp). Default: not traced.
    virtual void trace(const Address& /*from*/, const rtos::trace::Operation& /*op*/) noexcept {}

protected:
    ~Link() = default;
};

struct Clock {
    void* context = nullptr;
    /// UTC milliseconds since 1970, 0 while unknown.
    std::uint64_t (*unix_ms)(void* context) noexcept = nullptr;
    /// Set the clock (TimeSynchronization); null: the device refuses to set the time.
    void (*set_unix_ms)(void* context, std::uint64_t unix_ms) noexcept = nullptr;
};

struct DeviceHooks {
    void* context = nullptr;
    /// Coldstart/Warmstart: called from service() after the SimpleAck went out.
    void (*reinitialize)(void* context, ReinitializeState state) noexcept = nullptr;
};

struct DeviceConfig {
    std::uint32_t instance = 0;
    std::string_view name = "device";
    std::string_view description{};
    std::string_view location{};
    std::string_view vendor_name = "rto5s";
    std::uint16_t vendor_id = 0;
    std::string_view model_name = "rto5s BACnet device";
    std::string_view firmware_revision = "0";
    std::string_view application_software_version = "0";
    std::string_view serial_number{};
    std::int16_t utc_offset_min = 0;  ///< UTC_Offset: minutes, west positive (CET: -60)
    bool eu_summer_time = false;      ///< Daylight_Savings_Status by the EU rule
    std::string_view password{};      ///< DeviceCommunicationControl / ReinitializeDevice (empty: none)
    std::uint32_t database_revision = 1;
    std::uint16_t apdu_timeout_ms = 3000;
    std::uint8_t apdu_retries = 3;
    std::uint32_t evaluation_ms = 250;  ///< period of COV and event evaluation
    RestartReason restart_reason = RestartReason::Unknown;  ///< Last_Restart_Reason
};

struct Tables {
    std::span<const PointDef> points{};
    std::span<const NotificationClassDef> notification_classes{};
    std::span<const TrendLogDef> trend_logs{};
};

struct DeviceStats {
    std::uint32_t requests = 0;       ///< confirmed requests
    std::uint32_t unconfirmed = 0;    ///< unconfirmed requests
    std::uint32_t errors = 0;         ///< Error responses
    std::uint32_t rejects = 0;
    std::uint32_t aborts = 0;
    std::uint32_t cov_notifications = 0;
    std::uint32_t event_notifications = 0;
    std::uint32_t dropped = 0;        ///< malformed or not for this device
};

/// The outcome of a service or property access: Ok, an Error PDU's content, or a Reject.
struct Status {
    ErrorClass cls = ErrorClass::Device;
    ErrorCode code = ErrorCode::Other;
    bool ok = true;
    bool reject = false;
    RejectReason reason = RejectReason::Other;
    [[nodiscard]] static constexpr Status error(ErrorClass c, ErrorCode e) noexcept { return {c, e, false, false, {}}; }
    [[nodiscard]] static constexpr Status rejected(RejectReason r) noexcept {
        return {ErrorClass::Services, ErrorCode::Other, false, true, r};
    }
};
inline constexpr Status status_ok{};

class Device {
public:
    Device(const DeviceConfig& config, Tables tables, Storage storage, modbus::RegisterMap& registers,
           Clock clock = {}, DeviceHooks hooks = {}) noexcept;
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    /// Attach the link (before start()).
    void attach(Link& link) noexcept { link_ = &link; }
    /// Announce the device (I-Am broadcast) and start the timers.
    void start(std::uint32_t now_ms) noexcept;
    /// An APDU from `source` (the link resolved NPDU routing information into the address).
    void receive(const Address& source, std::span<const std::byte> apdu, std::uint32_t now_ms) noexcept;
    /// COV, intrinsic reporting, trend logs, timers.
    void service(std::uint32_t now_ms) noexcept;
    /// Absolute time service() must run again (0: none).
    [[nodiscard]] std::uint32_t next_deadline() const noexcept;
    /// Broadcast I-Am (e.g. after an address change).
    void announce() noexcept;

    [[nodiscard]] const DeviceConfig& config() const noexcept { return config_; }
    [[nodiscard]] const DeviceStats& stats() const noexcept { return stats_; }
    [[nodiscard]] ObjectId id() const noexcept { return {ObjectType::Device, config_.instance}; }
    [[nodiscard]] CommunicationEnable communication() const noexcept { return dcc_; }
    /// The engineering value of point `index` (as Present_Value reads it).
    [[nodiscard]] float present_value(std::size_t index) noexcept;
    [[nodiscard]] EventState event_state(std::size_t index) const noexcept { return state(index).event.state; }

    /// The object of a property access.
    enum class Kind : std::uint8_t { None, Device, Point, NotificationClass, TrendLog, NetworkPort };
    struct Object {
        Kind kind = Kind::None;
        std::size_t index = 0;
    };
    [[nodiscard]] Object find(ObjectId id) const noexcept;
    /// ReadProperty of one property into `w` (the value only, no tags around it).
    Status read_property(Object o, PropertyId p, std::uint32_t index, Writer& w) noexcept;
    /// WriteProperty; `value` holds the encoded value (application tags, maybe several).
    Status write_property(Object o, PropertyId p, std::uint32_t index, std::span<const std::byte> value,
                          std::uint8_t priority) noexcept;

private:
    struct Prop {
        PropertyId id;
        bool required;
    };
    using PropList = std::inplace_vector<Prop, 64>;

    // ---- dispatch (device.cpp) ----
    void confirmed(const Address& source, const ConfirmedHeader& h, std::uint32_t now_ms) noexcept;
    void unconfirmed(const Address& source, std::uint8_t service, std::span<const std::byte> body,
                     std::uint32_t now_ms) noexcept;
    void respond(const Address& to, std::span<const std::byte> apdu) noexcept;
    bool initiate(const Address& to, std::span<const std::byte> apdu) noexcept;  ///< DCC-checked
    void send_i_am(const Address& to) noexcept;
    void who_is(const Address& source, std::span<const std::byte> body) noexcept;
    void who_has(const Address& source, std::span<const std::byte> body) noexcept;
    void i_am(const Address& source, std::span<const std::byte> body, std::uint32_t now_ms) noexcept;
    void time_sync(std::span<const std::byte> body, bool utc) noexcept;
    Status service_read_property(Reader& r, Writer& w) noexcept;
    Status service_read_property_multiple(Reader& r, Writer& w) noexcept;
    Status service_write_property(Reader& r) noexcept;
    Status service_write_property_multiple(Reader& r, Writer& w, bool& wpm_error) noexcept;
    Status service_dcc(Reader& r, std::uint32_t now_ms) noexcept;
    Status service_reinitialize(Reader& r, std::uint32_t now_ms) noexcept;
    Status service_subscribe_cov(Reader& r, const Address& source, bool by_property, std::uint32_t now_ms) noexcept;
    Status service_read_range(Reader& r, Writer& w) noexcept;
    Status service_get_event_information(Reader& r, Writer& w) noexcept;
    Status service_get_alarm_summary(Writer& w) noexcept;
    Status service_get_enrollment_summary(Reader& r, Writer& w) noexcept;
    Status service_acknowledge_alarm(Reader& r, std::uint32_t now_ms) noexcept;

    // ---- properties (properties.cpp) ----
    void property_list(Object o, PropList& out) const noexcept;
    [[nodiscard]] bool has_property(Object o, PropertyId p) const noexcept;
    [[nodiscard]] ObjectId id_of(Object o) const noexcept;
    Status read_device(PropertyId p, std::uint32_t index, Writer& w) noexcept;
    Status read_point(std::size_t i, PropertyId p, std::uint32_t index, Writer& w) noexcept;
    Status read_notification_class(std::size_t i, PropertyId p, std::uint32_t index, Writer& w) noexcept;
    Status read_trend_log(std::size_t i, PropertyId p, std::uint32_t index, Writer& w) noexcept;
    Status read_network_port(std::size_t i, PropertyId p, std::uint32_t index, Writer& w) noexcept;
    Status write_device(PropertyId p, Reader& r) noexcept;
    Status write_point(std::size_t i, PropertyId p, std::uint32_t index, Reader& r, std::uint8_t priority) noexcept;
    Status write_notification_class(std::size_t i, PropertyId p, std::uint32_t index, Reader& r) noexcept;
    Status write_trend_log(std::size_t i, PropertyId p, Reader& r) noexcept;
    [[nodiscard]] std::size_t object_count() const noexcept;
    [[nodiscard]] ObjectId object_at(std::size_t i) const noexcept;  ///< Object_List order
    [[nodiscard]] std::string_view object_name(Object o) const noexcept;

    // ---- points (points.cpp) ----
    [[nodiscard]] std::optional<std::int32_t> read_raw(const RegisterRef& r) noexcept;
    [[nodiscard]] float physical_value(std::size_t i) noexcept;
    [[nodiscard]] Reliability reliability(std::size_t i) noexcept;
    [[nodiscard]] std::uint8_t status_flags(std::size_t i) noexcept;
    [[nodiscard]] std::optional<float> arbitrated(std::size_t i, unsigned* level = nullptr) const noexcept;
    Status write_physical(std::size_t i, float value) noexcept;
    Status command(std::size_t i, std::optional<float> value, std::uint8_t priority) noexcept;
    [[nodiscard]] float to_engineering(const PointDef& d, std::int32_t raw) const noexcept;
    [[nodiscard]] std::uint32_t number_of_states(const PointDef& d) const noexcept {
        return static_cast<std::uint32_t>(d.states.size());
    }
    void encode_present_value(std::size_t i, float v, Writer& w) const noexcept;
    Status decode_present_value(std::size_t i, const Value& v, std::optional<float>& out) const noexcept;
    [[nodiscard]] PointState& state(std::size_t i) noexcept { return storage_.points[i]; }
    [[nodiscard]] const PointState& state(std::size_t i) const noexcept { return storage_.points[i]; }

    // ---- COV (cov.cpp) ----
    void service_cov(std::uint32_t now_ms) noexcept;
    void send_cov(CovSubscription& s, std::uint32_t now_ms) noexcept;
    [[nodiscard]] float cov_value(const CovSubscription& s) noexcept;

    // ---- events (events.cpp) ----
    void service_events(std::uint32_t now_ms) noexcept;
    void transition(std::size_t i, EventState to, float value) noexcept;
    /// An UnconfirmedEventNotification to every matching recipient of the point's class;
    /// `ack`: an ACK_NOTIFICATION for the transition to `to`.
    void notify(std::size_t i, EventState from, EventState to, float value, bool ack, const DateTime& stamp) noexcept;
    [[nodiscard]] const NotificationClassState* notification_class(std::uint32_t number) const noexcept;
    [[nodiscard]] std::optional<Address> resolve(const Destination& d) noexcept;
    [[nodiscard]] EventType event_type(std::size_t i, EventState from, EventState to) const noexcept;
    void encode_event_summary(std::size_t i, Writer& w) noexcept;

    // ---- trend logs (trend.cpp) ----
    void service_trends(std::uint32_t now_ms) noexcept;
    void log(std::size_t t, const LogRecord& r) noexcept;
    void log_status(std::size_t t, std::uint8_t bits) noexcept;
    [[nodiscard]] std::span<LogRecord> buffer(std::size_t t) noexcept;
    [[nodiscard]] const LogRecord& record(std::size_t t, std::uint32_t position) noexcept;  ///< 1 = oldest
    void encode_record(const LogRecord& r, Writer& w) const noexcept;

    // ---- time ----
    [[nodiscard]] std::uint64_t utc_ms() const noexcept;
    [[nodiscard]] std::int64_t local_offset_ms(std::uint64_t utc) const noexcept;
    [[nodiscard]] DateTime local_time() const noexcept;
    [[nodiscard]] DateTime local_time_of(std::uint64_t utc) const noexcept;

    [[nodiscard]] bool password_ok(std::string_view given, bool present) const noexcept;

    DeviceConfig config_;
    Tables tables_;
    Storage storage_;
    modbus::RegisterMap& registers_;
    Clock clock_;
    DeviceHooks hooks_;
    Link* link_ = nullptr;
    DeviceStats stats_{};

    CommunicationEnable dcc_ = CommunicationEnable::Enable;
    bool dcc_timed_ = false;  ///< the DCC state ends at dcc_until_ms_
    std::uint32_t dcc_until_ms_ = 0;
    std::optional<ReinitializeState> reinit_pending_;
    std::uint32_t reinit_at_ms_ = 0;
    std::uint32_t next_eval_ms_ = 0;
    std::uint32_t now_ms_ = 0;
    std::uint8_t invoke_id_ = 0;  ///< of the confirmed request being answered
    std::uint64_t restart_utc_ms_ = 0;
    bool restart_time_set_ = false;

    std::array<std::byte, device_max_apdu> tx_{};  ///< responses and notifications (one at a time)
};

}  // namespace rtos::bacnet
