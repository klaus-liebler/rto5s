// SPDX-License-Identifier: EUPL-1.2
//
// BACnet (ANSI/ASHRAE 135-2020) enumerations and primitive value types used by the
// rto5s BACnet stack. Only the values this stack encodes, decodes or checks are named;
// every enumeration is an open set (the numbers come from Clause 21, cross-checked
// with bacnet-stack's bacenum.h).
#pragma once

#include <cstdint>

namespace rtos::bacnet {

// ---- object types (Clause 21 BACnetObjectType) ----------------------------------------------
enum class ObjectType : std::uint16_t {
    AnalogInput = 0,
    AnalogOutput = 1,
    AnalogValue = 2,
    BinaryInput = 3,
    BinaryOutput = 4,
    BinaryValue = 5,
    Device = 8,
    MultiStateInput = 13,
    MultiStateOutput = 14,
    NotificationClass = 15,
    MultiStateValue = 19,
    TrendLog = 20,
    NetworkPort = 56,
};
inline constexpr std::uint32_t max_instance = 0x3F'FFFF;  ///< 4194303: "no instance" / wildcard

/// BACnetObjectIdentifier: 10-bit type, 22-bit instance.
struct ObjectId {
    ObjectType type{};
    std::uint32_t instance = 0;

    [[nodiscard]] constexpr std::uint32_t encoded() const noexcept {
        return (std::uint32_t{static_cast<std::uint16_t>(type)} << 22) | (instance & max_instance);
    }
    [[nodiscard]] static constexpr ObjectId decode(std::uint32_t v) noexcept {
        return {static_cast<ObjectType>(v >> 22), v & max_instance};
    }
    friend constexpr bool operator==(ObjectId, ObjectId) noexcept = default;
};

// ---- property identifiers (Clause 21 BACnetPropertyIdentifier) --------------------------------
enum class PropertyId : std::uint32_t {
    AckedTransitions = 0,
    AckRequired = 1,
    ActiveText = 4,
    AlarmValue = 6,
    AlarmValues = 7,
    All = 8,
    ApduSegmentTimeout = 10,
    ApduTimeout = 11,
    ApplicationSoftwareVersion = 12,
    NotificationClass = 17,
    CovIncrement = 22,
    DaylightSavingsStatus = 24,
    Deadband = 25,
    Description = 28,
    DeviceAddressBinding = 30,
    EventEnable = 35,
    EventState = 36,
    EventType = 37,
    FirmwareRevision = 44,
    HighLimit = 45,
    InactiveText = 46,
    LimitEnable = 52,
    LocalDate = 56,
    LocalTime = 57,
    Location = 58,
    LowLimit = 59,
    MaxApduLengthAccepted = 62,
    MaxPresValue = 65,
    MinPresValue = 69,
    ModelName = 70,
    NotifyType = 72,
    NumberOfApduRetries = 73,
    NumberOfStates = 74,
    ObjectIdentifier = 75,
    ObjectList = 76,
    ObjectName = 77,
    ObjectType = 79,
    Optional = 80,
    OutOfService = 81,
    Polarity = 84,
    PresentValue = 85,
    Priority = 86,
    PriorityArray = 87,
    ProtocolObjectTypesSupported = 96,
    ProtocolServicesSupported = 97,
    ProtocolVersion = 98,
    RecipientList = 102,
    Reliability = 103,
    RelinquishDefault = 104,
    Required = 105,
    Resolution = 106,
    SegmentationSupported = 107,
    StateText = 110,
    StatusFlags = 111,
    SystemStatus = 112,
    TimeDelay = 113,
    Units = 117,
    UtcOffset = 119,
    VendorIdentifier = 120,
    VendorName = 121,
    BufferSize = 126,
    EventTimeStamps = 130,
    LogBuffer = 131,
    LogDeviceObjectProperty = 132,
    Enable = 133,
    LogInterval = 134,
    ProtocolRevision = 139,
    RecordCount = 141,
    StartTime = 142,
    StopTime = 143,
    StopWhenFull = 144,
    TotalRecordCount = 145,
    ActiveCovSubscriptions = 152,
    DatabaseRevision = 155,
    LastRestartReason = 196,
    LoggingType = 197,
    TimeOfDeviceRestart = 203,
    EventDetectionEnable = 353,
    PropertyList = 371,
    SerialNumber = 372,
    ApduLength = 399,
    IpAddress = 400,
    IpDefaultGateway = 401,
    IpDhcpEnable = 402,
    BacnetIpMode = 408,
    IpSubnetMask = 411,
    BacnetIpUdpPort = 412,
    BbmdAcceptFdRegistrations = 413,
    BbmdBroadcastDistributionTable = 414,
    BbmdForeignDeviceTable = 415,
    ChangesPending = 416,
    FdBbmdAddress = 418,
    FdSubscriptionLifetime = 419,
    LinkSpeed = 420,
    MacAddress = 423,
    NetworkNumber = 425,
    NetworkNumberQuality = 426,
    NetworkType = 427,
    CurrentCommandPriority = 431,
    ProtocolLevel = 482,
};
/// BACNET_ARRAY_ALL: no array index given.
inline constexpr std::uint32_t array_all = 0xFFFF'FFFFu;

// ---- engineering units (Clause 21 BACnetEngineeringUnits) -------------------------------------
enum class Units : std::uint16_t {
    Milliamperes = 2,
    Amperes = 3,
    Volts = 5,
    KilowattHours = 19,
    Hertz = 27,
    PercentRelativeHumidity = 29,
    Millimeters = 30,
    Meters = 31,
    Luxes = 37,
    Kilograms = 39,
    Watts = 47,
    Kilowatts = 48,
    Pascals = 53,
    Kilopascals = 54,
    Bars = 55,
    DegreesCelsius = 62,
    Minutes = 72,
    Seconds = 73,
    DegreesAngular = 90,
    NoUnits = 95,
    Percent = 98,
    RevolutionsPerMinute = 104,
    Centimeters = 118,
    Millivolts = 124,
    Milliwatts = 132,
    Millibars = 134,
    Milliseconds = 159,
    Grams = 195,
};

// ---- errors (Clause 18, Clause 21 Error) --------------------------------------------------------
enum class ErrorClass : std::uint8_t { Device = 0, Object = 1, Property = 2, Resources = 3, Security = 4, Services = 5, Communication = 7 };
enum class ErrorCode : std::uint16_t {
    Other = 0,
    InconsistentParameters = 7,
    InvalidDataType = 9,
    InvalidTimeStamp = 14,
    MissingRequiredParameter = 16,
    NoSpaceToAddListElement = 19,
    NoSpaceToWriteProperty = 20,
    PropertyIsNotAList = 22,
    PasswordFailure = 26,
    ReadAccessDenied = 27,
    ServiceRequestDenied = 29,
    UnknownObject = 31,
    UnknownProperty = 32,
    ValueOutOfRange = 37,
    WriteAccessDenied = 40,
    CharacterSetNotSupported = 41,
    InvalidArrayIndex = 42,
    CovSubscriptionFailed = 43,
    NotCovProperty = 44,
    OptionalFunctionalityNotSupported = 45,
    PropertyIsNotAnArray = 50,
    InvalidEventState = 73,
    NoAlarmConfigured = 74,
    UnknownSubscription = 79,
    ParameterOutOfRange = 80,
    CommunicationDisabled = 83,
};
enum class RejectReason : std::uint8_t {
    Other = 0,
    BufferOverflow = 1,
    InconsistentParameters = 2,
    InvalidParameterDataType = 3,
    InvalidTag = 4,
    MissingRequiredParameter = 5,
    ParameterOutOfRange = 6,
    TooManyArguments = 7,
    UndefinedEnumeration = 8,
    UnrecognizedService = 9,
};
enum class AbortReason : std::uint8_t {
    Other = 0,
    BufferOverflow = 1,
    InvalidApduInThisState = 2,
    SegmentationNotSupported = 4,
    OutOfResources = 9,
    ApduTooLong = 11,
};

// ---- services (Clause 21 BACnetConfirmedServiceChoice / BACnetUnconfirmedServiceChoice) -------
enum class ConfirmedService : std::uint8_t {
    AcknowledgeAlarm = 0,
    ConfirmedCovNotification = 1,
    ConfirmedEventNotification = 2,
    GetAlarmSummary = 3,
    GetEnrollmentSummary = 4,
    SubscribeCov = 5,
    ReadProperty = 12,
    ReadPropertyMultiple = 14,
    WriteProperty = 15,
    WritePropertyMultiple = 16,
    DeviceCommunicationControl = 17,
    ReinitializeDevice = 20,
    ReadRange = 26,
    SubscribeCovProperty = 28,
    GetEventInformation = 29,
};
enum class UnconfirmedService : std::uint8_t {
    IAm = 0,
    IHave = 1,
    CovNotification = 2,
    EventNotification = 3,
    TimeSynchronization = 6,
    WhoHas = 7,
    WhoIs = 8,
    UtcTimeSynchronization = 9,
};
/// Bit positions in Protocol_Services_Supported (BACnetServicesSupported).
namespace services_supported {
inline constexpr unsigned acknowledge_alarm = 0, get_alarm_summary = 3, get_enrollment_summary = 4, subscribe_cov = 5,
                          read_property = 12, read_property_multiple = 14, write_property = 15,
                          write_property_multiple = 16, device_communication_control = 17, reinitialize_device = 20,
                          i_am = 26, i_have = 27, unconfirmed_cov_notification = 28, unconfirmed_event_notification = 29,
                          time_synchronization = 32, who_has = 33, who_is = 34, read_range = 35,
                          utc_time_synchronization = 36, subscribe_cov_property = 38, get_event_information = 39;
inline constexpr unsigned count = 50;  ///< bits in the bit string (protocol revision 22)
}  // namespace services_supported
inline constexpr unsigned object_types_supported_count = 63;  ///< bits in Protocol_Object_Types_Supported

// ---- states and flags -----------------------------------------------------------------------------
enum class EventState : std::uint8_t { Normal = 0, Fault = 1, Offnormal = 2, HighLimit = 3, LowLimit = 4 };
enum class EventType : std::uint8_t { ChangeOfState = 1, OutOfRange = 5, ChangeOfReliability = 19 };
enum class NotifyType : std::uint8_t { Alarm = 0, Event = 1, AckNotification = 2 };
enum class Reliability : std::uint8_t {
    NoFaultDetected = 0,
    NoSensor = 1,
    OverRange = 2,
    UnderRange = 3,
    UnreliableOther = 7,
    MultiStateFault = 9,
    CommunicationFailure = 12,
    RenewFdRegistrationFailure = 19,
};
enum class Polarity : std::uint8_t { Normal = 0, Reverse = 1 };
enum class DeviceStatus : std::uint8_t { Operational = 0, OperationalReadOnly = 1, NonOperational = 4 };
enum class Segmentation : std::uint8_t { Both = 0, Transmit = 1, Receive = 2, None = 3 };
enum class RestartReason : std::uint8_t { Unknown = 0, Coldstart = 1, Warmstart = 2, DetectedPowerLost = 3 };
enum class LoggingType : std::uint8_t { Polled = 0 };
enum class NetworkType : std::uint8_t { Ipv4 = 5 };
enum class ProtocolLevel : std::uint8_t { BacnetApplication = 2 };
enum class IpMode : std::uint8_t { Normal = 0, Foreign = 1, Bbmd = 2 };
enum class NetworkNumberQuality : std::uint8_t { Unknown = 0, Learned = 1, LearnedConfigured = 2, Configured = 3 };
enum class CommunicationEnable : std::uint8_t { Enable = 0, Disable = 1, DisableInitiation = 2 };
enum class ReinitializeState : std::uint8_t {
    Coldstart = 0,
    Warmstart = 1,
    StartBackup = 2,
    EndBackup = 3,
    StartRestore = 4,
    EndRestore = 5,
    AbortRestore = 6,
    ActivateChanges = 7,
};

/// Status_Flags bits (BACnetStatusFlags).
namespace status_flag {
inline constexpr std::uint8_t in_alarm = 1u << 0, fault = 1u << 1, overridden = 1u << 2, out_of_service = 1u << 3;
}
/// Event_Enable / Acked_Transitions / Ack_Required / transitions bits (BACnetEventTransitionBits).
namespace transition {
inline constexpr std::uint8_t to_offnormal = 1u << 0, to_fault = 1u << 1, to_normal = 1u << 2, all = 0x7;
}
/// Limit_Enable bits (BACnetLimitEnable).
namespace limit_enable {
inline constexpr std::uint8_t low = 1u << 0, high = 1u << 1;
}
/// Index of a transition (Event_Time_Stamps, Priority): to-offnormal 0, to-fault 1, to-normal 2.
[[nodiscard]] constexpr unsigned transition_index(EventState to) noexcept {
    return to == EventState::Normal ? 2 : to == EventState::Fault ? 1 : 0;
}

// ---- date and time (20.2.12, 20.2.13) ---------------------------------------------------------------
inline constexpr std::uint8_t unspecified = 0xFF;

struct Date {
    std::uint8_t year = unspecified;  ///< year - 1900
    std::uint8_t month = unspecified;  ///< 1..12
    std::uint8_t day = unspecified;    ///< 1..31
    std::uint8_t weekday = unspecified;  ///< 1 = Monday .. 7 = Sunday
    friend constexpr bool operator==(Date, Date) noexcept = default;
};
struct Time {
    std::uint8_t hour = unspecified, minute = unspecified, second = unspecified, hundredths = unspecified;
    friend constexpr bool operator==(Time, Time) noexcept = default;
};
struct DateTime {
    Date date;
    Time time;
    friend constexpr bool operator==(DateTime, DateTime) noexcept = default;
    [[nodiscard]] constexpr bool specified() const noexcept { return date.year != unspecified; }
};

/// Days since 1970-01-01 for a civil date (H. Hinnant's algorithm).
[[nodiscard]] constexpr std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) noexcept {
    y -= m <= 2;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

/// The civil date and time of `unix_ms` (milliseconds since 1970-01-01, already shifted to local time).
[[nodiscard]] constexpr DateTime to_date_time(std::int64_t unix_ms) noexcept {
    std::int64_t days = unix_ms >= 0 ? unix_ms / 86'400'000 : (unix_ms - 86'399'999) / 86'400'000;
    const auto ms = static_cast<std::uint32_t>(unix_ms - days * 86'400'000);
    const std::int64_t z = days + 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    const std::int64_t y = static_cast<std::int64_t>(yoe) + era * 400 + (m <= 2);
    // 1970-01-01 was a Thursday (4 in BACnet's Monday = 1 numbering)
    const auto weekday = static_cast<std::uint8_t>(((days % 7 + 7 + 3) % 7) + 1);
    return {{static_cast<std::uint8_t>(y - 1900), static_cast<std::uint8_t>(m), static_cast<std::uint8_t>(d), weekday},
            {static_cast<std::uint8_t>(ms / 3'600'000), static_cast<std::uint8_t>(ms / 60'000 % 60),
             static_cast<std::uint8_t>(ms / 1000 % 60), static_cast<std::uint8_t>(ms % 1000 / 10)}};
}

/// Milliseconds since 1970-01-01 of a fully specified date and time (no time zone applied).
[[nodiscard]] constexpr std::int64_t to_unix_ms(const DateTime& t) noexcept {
    const std::int64_t days = days_from_civil(1900 + t.date.year, t.date.month, t.date.day);
    return days * 86'400'000 + t.time.hour * 3'600'000ll + t.time.minute * 60'000ll + t.time.second * 1000ll +
           (t.time.hundredths == unspecified ? 0 : t.time.hundredths * 10ll);
}

/// European summer time (2002/84/EC): from the last Sunday of March 01:00 UTC to the last Sunday
/// of October 01:00 UTC.
[[nodiscard]] constexpr bool eu_summer_time(std::int64_t unix_utc_ms) noexcept {
    const DateTime t = to_date_time(unix_utc_ms);
    const std::int64_t year = 1900 + t.date.year;
    const auto last_sunday = [&](unsigned month) {
        const std::int64_t last = days_from_civil(year, month, 31);
        const std::int64_t wd = ((last % 7) + 7 + 3) % 7;  // 0 = Monday
        return (last - (wd + 1) % 7) * 86'400'000 + 3'600'000;
    };
    return unix_utc_ms >= last_sunday(3) && unix_utc_ms < last_sunday(10);
}

}  // namespace rtos::bacnet
