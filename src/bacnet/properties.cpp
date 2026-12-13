// SPDX-License-Identifier: EUPL-1.2
//
// Property lists of every object type of rtos::bacnet::Device, and the Device (12.11),
// Notification Class (12.21) and Network Port (12.56) objects. ANSI/ASHRAE 135-2020.
#include <algorithm>

#include "internal.hpp"
#include "rtos/bacnet/device.hpp"

namespace rtos::bacnet {

namespace {

using detail::bits;

constexpr Status denied = Status::error(ErrorClass::Property, ErrorCode::WriteAccessDenied);
constexpr Status out_of_range = Status::error(ErrorClass::Property, ErrorCode::ValueOutOfRange);
constexpr Status bad_type = Status::error(ErrorClass::Property, ErrorCode::InvalidDataType);
constexpr Status bad_index = Status::error(ErrorClass::Property, ErrorCode::InvalidArrayIndex);

constexpr std::uint8_t protocol_revision = 22;  // ANSI/ASHRAE 135-2020

BitString services_supported_bits() noexcept {
    namespace s = services_supported;
    BitString b;
    b.count = s::count;
    for (const unsigned bit :
         {s::acknowledge_alarm, s::get_alarm_summary, s::get_enrollment_summary, s::subscribe_cov, s::read_property,
          s::read_property_multiple, s::write_property, s::write_property_multiple, s::device_communication_control,
          s::reinitialize_device, s::i_am, s::i_have, s::unconfirmed_cov_notification, s::unconfirmed_event_notification,
          s::time_synchronization, s::who_has, s::who_is, s::read_range, s::utc_time_synchronization,
          s::subscribe_cov_property, s::get_event_information}) {
        b.set(bit);
    }
    b.count = s::count;
    return b;
}

BitString object_types_supported() noexcept {
    BitString b;
    for (const ObjectType t : {ObjectType::AnalogInput, ObjectType::AnalogOutput, ObjectType::AnalogValue,
                               ObjectType::BinaryInput, ObjectType::BinaryOutput, ObjectType::BinaryValue,
                               ObjectType::Device, ObjectType::MultiStateInput, ObjectType::MultiStateOutput,
                               ObjectType::NotificationClass, ObjectType::MultiStateValue, ObjectType::TrendLog,
                               ObjectType::NetworkPort}) {
        b.set(static_cast<unsigned>(t));
    }
    b.count = object_types_supported_count;
    return b;
}

/// A recipient (BACnetRecipient CHOICE) of a Destination.
void encode_recipient(Writer& w, const Destination& d) noexcept {
    if (d.by_device) {
        w.context_object_id(0, {ObjectType::Device, d.device_instance});
    } else {
        w.opening(1);
        detail::encode_address(w, d.address);
        w.closing(1);
    }
}

}  // namespace

// ---- property lists ---------------------------------------------------------------------------------

void Device::property_list(Object o, PropList& out) const noexcept {
    out.clear();
    const auto add = [&](PropertyId p, bool required) { out.push_back({p, required}); };
    using P = PropertyId;
    switch (o.kind) {
        case Kind::Device:
            for (const P p : {P::SystemStatus, P::VendorName, P::VendorIdentifier, P::ModelName, P::FirmwareRevision,
                              P::ApplicationSoftwareVersion, P::ProtocolVersion, P::ProtocolRevision,
                              P::ProtocolServicesSupported, P::ProtocolObjectTypesSupported, P::ObjectList,
                              P::MaxApduLengthAccepted, P::SegmentationSupported, P::ApduTimeout, P::NumberOfApduRetries,
                              P::DeviceAddressBinding, P::DatabaseRevision}) {
                add(p, true);
            }
            add(P::Description, false);
            add(P::Location, false);
            if (!config_.serial_number.empty()) {
                add(P::SerialNumber, false);
            }
            for (const P p : {P::LocalDate, P::LocalTime, P::UtcOffset, P::DaylightSavingsStatus, P::ActiveCovSubscriptions,
                              P::LastRestartReason, P::TimeOfDeviceRestart, P::StatusFlags}) {
                add(p, false);
            }
            break;
        case Kind::Point: {
            const PointDef& d = tables_.points[o.index];
            add(P::PresentValue, true);
            add(P::Description, false);
            add(P::StatusFlags, true);
            add(P::EventState, true);
            add(P::Reliability, false);
            add(P::OutOfService, true);
            if (is_analog(d.type)) {
                add(P::Units, true);
                add(P::MinPresValue, false);
                add(P::MaxPresValue, false);
                add(P::Resolution, false);
                add(P::CovIncrement, true);  // required with COV reporting (12.2.27)
            } else if (is_binary(d.type)) {
                if (d.type != ObjectType::BinaryValue) {
                    add(P::Polarity, true);
                }
                add(P::InactiveText, false);
                add(P::ActiveText, false);
            } else {
                add(P::NumberOfStates, true);
                add(P::StateText, false);
            }
            if (is_commandable(d.type)) {
                add(P::PriorityArray, true);
                add(P::RelinquishDefault, true);
                add(P::CurrentCommandPriority, true);
            }
            if (d.alarm.enabled) {  // required with intrinsic reporting (13.3)
                for (const P p : {P::TimeDelay, P::NotificationClass, P::EventEnable, P::AckedTransitions, P::NotifyType,
                                  P::EventTimeStamps, P::EventDetectionEnable}) {
                    add(p, true);
                }
                if (is_analog(d.type)) {
                    for (const P p : {P::HighLimit, P::LowLimit, P::Deadband, P::LimitEnable}) {
                        add(p, true);
                    }
                } else if (is_binary(d.type) && d.type != ObjectType::BinaryOutput) {
                    add(P::AlarmValue, true);
                } else if (is_multistate(d.type) && d.type != ObjectType::MultiStateOutput) {
                    add(P::AlarmValues, true);
                }
            }
            break;
        }
        case Kind::NotificationClass:
            add(P::NotificationClass, true);
            add(P::Priority, true);
            add(P::AckRequired, true);
            add(P::RecipientList, true);
            add(P::Description, false);
            break;
        case Kind::TrendLog:
            for (const P p : {P::Enable, P::StopWhenFull, P::BufferSize, P::LogBuffer, P::RecordCount,
                              P::TotalRecordCount, P::EventState, P::LoggingType, P::StatusFlags}) {
                add(p, true);
            }
            add(P::Description, false);
            add(P::LogDeviceObjectProperty, false);
            add(P::LogInterval, false);
            break;
        case Kind::NetworkPort: {
            for (const P p : {P::StatusFlags, P::Reliability, P::OutOfService, P::NetworkType, P::ProtocolLevel,
                              P::NetworkNumber, P::NetworkNumberQuality, P::ChangesPending, P::ApduLength, P::LinkSpeed,
                              P::MacAddress, P::BacnetIpMode, P::IpAddress, P::BacnetIpUdpPort, P::IpSubnetMask}) {
                add(p, true);
            }
            add(P::IpDefaultGateway, false);
            add(P::IpDhcpEnable, false);
            const IpMode mode = link_ != nullptr ? link_->port(o.index).mode : IpMode::Normal;
            if (mode == IpMode::Bbmd) {
                add(P::BbmdAcceptFdRegistrations, true);
                add(P::BbmdBroadcastDistributionTable, true);
                add(P::BbmdForeignDeviceTable, true);
            } else if (mode == IpMode::Foreign) {
                add(P::FdBbmdAddress, true);
                add(P::FdSubscriptionLifetime, true);
            }
            break;
        }
        default: break;
    }
}

bool Device::has_property(Object o, PropertyId p) const noexcept {
    if (o.kind == Kind::None) {
        return false;
    }
    if (p == PropertyId::ObjectIdentifier || p == PropertyId::ObjectName || p == PropertyId::ObjectType ||
        p == PropertyId::PropertyList) {
        return true;
    }
    PropList list;
    property_list(o, list);
    return std::ranges::any_of(list, [&](const Prop& q) { return q.id == p; });
}

// ---- Device --------------------------------------------------------------------------------------------

Status Device::read_device(PropertyId p, std::uint32_t index, Writer& w) noexcept {
    switch (p) {
        case PropertyId::SystemStatus: w.enumerated(static_cast<std::uint32_t>(DeviceStatus::Operational)); return status_ok;
        case PropertyId::VendorName: w.character_string(config_.vendor_name); return status_ok;
        case PropertyId::VendorIdentifier: w.unsigned_(config_.vendor_id); return status_ok;
        case PropertyId::ModelName: w.character_string(config_.model_name); return status_ok;
        case PropertyId::FirmwareRevision: w.character_string(config_.firmware_revision); return status_ok;
        case PropertyId::ApplicationSoftwareVersion: w.character_string(config_.application_software_version); return status_ok;
        case PropertyId::Description: w.character_string(config_.description); return status_ok;
        case PropertyId::Location: w.character_string(config_.location); return status_ok;
        case PropertyId::SerialNumber: w.character_string(config_.serial_number); return status_ok;
        case PropertyId::ProtocolVersion: w.unsigned_(1); return status_ok;
        case PropertyId::ProtocolRevision: w.unsigned_(protocol_revision); return status_ok;
        case PropertyId::ProtocolServicesSupported: w.bit_string(services_supported_bits()); return status_ok;
        case PropertyId::ProtocolObjectTypesSupported: w.bit_string(object_types_supported()); return status_ok;
        case PropertyId::ObjectList: {
            const std::size_t n = object_count();
            if (index == 0) {
                w.unsigned_(n);
            } else if (index == array_all) {
                for (std::size_t i = 0; i < n; ++i) {
                    w.object_id(object_at(i));
                }
            } else if (index <= n) {
                w.object_id(object_at(index - 1));
            } else {
                return bad_index;
            }
            return status_ok;
        }
        case PropertyId::MaxApduLengthAccepted: w.unsigned_(device_max_apdu); return status_ok;
        case PropertyId::SegmentationSupported: w.enumerated(static_cast<std::uint32_t>(Segmentation::None)); return status_ok;
        case PropertyId::ApduTimeout: w.unsigned_(config_.apdu_timeout_ms); return status_ok;
        case PropertyId::NumberOfApduRetries: w.unsigned_(config_.apdu_retries); return status_ok;
        case PropertyId::DeviceAddressBinding:
            for (const Binding& b : storage_.bindings) {
                if (b.used) {
                    w.object_id({ObjectType::Device, b.instance});
                    detail::encode_address(w, b.address);
                }
            }
            return status_ok;
        case PropertyId::DatabaseRevision: w.unsigned_(config_.database_revision); return status_ok;
        case PropertyId::LocalDate: w.date(local_time().date); return status_ok;
        case PropertyId::LocalTime: w.time(local_time().time); return status_ok;
        case PropertyId::UtcOffset: w.signed_(config_.utc_offset_min); return status_ok;
        case PropertyId::DaylightSavingsStatus: {
            const std::uint64_t utc = utc_ms();
            w.boolean(config_.eu_summer_time && utc != 0 && eu_summer_time(static_cast<std::int64_t>(utc)));
            return status_ok;
        }
        case PropertyId::ActiveCovSubscriptions:
            for (const CovSubscription& s : storage_.cov) {
                if (!s.active) {
                    continue;
                }
                // BACnetCOVSubscription (21)
                w.opening(0);  // recipient: BACnetRecipientProcess
                w.opening(0);  // recipient: BACnetRecipient, address choice
                w.opening(1);
                detail::encode_address(w, s.subscriber);
                w.closing(1);
                w.closing(0);
                w.context_unsigned(1, s.process_id);
                w.closing(0);
                w.opening(1);  // monitoredPropertyReference
                w.context_object_id(0, s.object);
                w.context_enumerated(1, static_cast<std::uint32_t>(s.property));
                w.closing(1);
                w.context_boolean(2, false);
                w.context_unsigned(3, s.lifetime_s == 0 || rtos::reached(now_ms_, s.expires_ms)
                                          ? 0
                                          : (s.expires_ms - now_ms_ + 999) / 1000);
                if (s.has_increment) {
                    w.context_real(4, s.increment);
                }
            }
            return status_ok;
        case PropertyId::LastRestartReason: w.enumerated(static_cast<std::uint32_t>(config_.restart_reason)); return status_ok;
        case PropertyId::TimeOfDeviceRestart:
            detail::timestamp(w, restart_time_set_ ? local_time_of(restart_utc_ms_) : DateTime{});
            return status_ok;
        case PropertyId::StatusFlags: w.bit_string(bits(0, 4)); return status_ok;
        default: return Status::error(ErrorClass::Property, ErrorCode::UnknownProperty);
    }
}

Status Device::write_device(PropertyId p, Reader& r) noexcept {
    if (p != PropertyId::UtcOffset) {
        return denied;
    }
    Value v;
    if (!r.application(v) || !r.done()) {
        return bad_type;
    }
    if (v.tag != AppTag::Signed) {
        return bad_type;
    }
    if (v.signed_value < -780 || v.signed_value > 780) {
        return out_of_range;
    }
    config_.utc_offset_min = static_cast<std::int16_t>(v.signed_value);
    return status_ok;
}

// ---- Notification Class ---------------------------------------------------------------------------------

Status Device::read_notification_class(std::size_t i, PropertyId p, std::uint32_t index, Writer& w) noexcept {
    const NotificationClassDef& d = tables_.notification_classes[i];
    const NotificationClassState& s = storage_.classes[i];
    switch (p) {
        case PropertyId::NotificationClass: w.unsigned_(d.instance); return status_ok;
        case PropertyId::Description: w.character_string(d.description); return status_ok;
        case PropertyId::Priority:
            if (index == 0) {
                w.unsigned_(3);
            } else if (index == array_all) {
                for (const std::uint8_t v : s.priority) {
                    w.unsigned_(v);
                }
            } else if (index <= 3) {
                w.unsigned_(s.priority[index - 1]);
            } else {
                return bad_index;
            }
            return status_ok;
        case PropertyId::AckRequired: w.bit_string(bits(s.ack_required, 3)); return status_ok;
        case PropertyId::RecipientList:
            for (std::size_t k = 0; k < s.recipient_count; ++k) {
                const Destination& d2 = s.recipients[k];
                w.bit_string(bits(d2.valid_days, 7));
                w.time(d2.from);
                w.time(d2.to);
                encode_recipient(w, d2);
                w.unsigned_(d2.process_id);
                w.boolean(d2.confirmed);
                w.bit_string(bits(d2.transitions, 3));
            }
            return status_ok;
        default: return Status::error(ErrorClass::Property, ErrorCode::UnknownProperty);
    }
}

Status Device::write_notification_class(std::size_t i, PropertyId p, std::uint32_t index, Reader& r) noexcept {
    NotificationClassState& s = storage_.classes[i];
    Value v;
    switch (p) {
        case PropertyId::Priority: {
            std::array<std::uint8_t, 3> prio = s.priority;
            const std::size_t first = index == array_all ? 0 : index - 1;
            const std::size_t count = index == array_all ? 3 : 1;
            if (index == 0 || (index != array_all && index > 3)) {
                return index == 0 ? denied : bad_index;
            }
            for (std::size_t k = first; k < first + count; ++k) {
                if (!r.application(v) || v.tag != AppTag::Unsigned) {
                    return bad_type;
                }
                if (v.unsigned_value > 255) {
                    return out_of_range;
                }
                prio[k] = static_cast<std::uint8_t>(v.unsigned_value);
            }
            if (!r.done()) {
                return bad_type;
            }
            s.priority = prio;
            return status_ok;
        }
        case PropertyId::AckRequired:
            if (!r.application(v) || !r.done() || v.tag != AppTag::BitString) {
                return bad_type;
            }
            s.ack_required = static_cast<std::uint8_t>(v.bit_string.bits & transition::all);
            return status_ok;
        case PropertyId::RecipientList: {
            std::array<Destination, max_recipients> list{};
            std::size_t n = 0;
            while (!r.done()) {
                Destination d;
                Value days, from, to;
                if (!r.application(days) || days.tag != AppTag::BitString || !r.application(from) ||
                    from.tag != AppTag::Time || !r.application(to) || to.tag != AppTag::Time) {
                    return bad_type;
                }
                d.valid_days = static_cast<std::uint8_t>(days.bit_string.bits & 0x7F);
                d.from = from.time;
                d.to = to.time;
                if (r.next_is_context(0)) {
                    ObjectId dev;
                    if (!r.context_object_id(0, dev) || dev.type != ObjectType::Device) {
                        return bad_type;
                    }
                    d.by_device = true;
                    d.device_instance = dev.instance;
                } else if (!r.opening(1) || !detail::decode_address(r, d.address) || !r.closing(1)) {
                    return bad_type;
                }
                Value pid, confirmed, transitions;
                if (!r.application(pid) || pid.tag != AppTag::Unsigned || !r.application(confirmed) ||
                    confirmed.tag != AppTag::Boolean || !r.application(transitions) ||
                    transitions.tag != AppTag::BitString) {
                    return bad_type;
                }
                d.process_id = pid.unsigned_value;
                d.confirmed = confirmed.boolean;
                d.transitions = static_cast<std::uint8_t>(transitions.bit_string.bits & transition::all);
                if (d.confirmed) {
                    // ConfirmedEventNotification needs a client TSM, which this device does not have
                    return Status::error(ErrorClass::Services, ErrorCode::OptionalFunctionalityNotSupported);
                }
                if (n == list.size()) {
                    return Status::error(ErrorClass::Resources, ErrorCode::NoSpaceToWriteProperty);
                }
                list[n++] = d;
            }
            s.recipients = list;
            s.recipient_count = static_cast<std::uint8_t>(n);
            // learn the addresses of device recipients before the first notification (16.10)
            for (std::size_t k = 0; k < n; ++k) {
                if (list[k].by_device) {
                    (void)resolve(list[k]);
                }
            }
            return status_ok;
        }
        default: return denied;
    }
}

// ---- Network Port ---------------------------------------------------------------------------------------

Status Device::read_network_port(std::size_t i, PropertyId p, std::uint32_t, Writer& w) noexcept {
    const PortInfo port = link_->port(i);
    switch (p) {
        case PropertyId::StatusFlags:
            w.bit_string(bits(port.reliability != Reliability::NoFaultDetected ? status_flag::fault : 0, 4));
            return status_ok;
        case PropertyId::Reliability: w.enumerated(static_cast<std::uint32_t>(port.reliability)); return status_ok;
        case PropertyId::OutOfService: w.boolean(false); return status_ok;
        case PropertyId::NetworkType: w.enumerated(static_cast<std::uint32_t>(NetworkType::Ipv4)); return status_ok;
        case PropertyId::ProtocolLevel:
            w.enumerated(static_cast<std::uint32_t>(ProtocolLevel::BacnetApplication));
            return status_ok;
        case PropertyId::NetworkNumber: w.unsigned_(port.network_number); return status_ok;
        case PropertyId::NetworkNumberQuality:
            w.enumerated(static_cast<std::uint32_t>(port.network_number != 0 ? NetworkNumberQuality::Configured
                                                                             : NetworkNumberQuality::Unknown));
            return status_ok;
        case PropertyId::ChangesPending: w.boolean(false); return status_ok;
        case PropertyId::ApduLength: w.unsigned_(device_max_apdu); return status_ok;
        case PropertyId::LinkSpeed: w.real(port.link_speed); return status_ok;
        case PropertyId::MacAddress: w.octet_string(bip_octets({port.ip, port.udp_port})); return status_ok;
        case PropertyId::BacnetIpMode: w.enumerated(static_cast<std::uint32_t>(port.mode)); return status_ok;
        case PropertyId::IpAddress: w.octet_string(ip_octets(port.ip)); return status_ok;
        case PropertyId::BacnetIpUdpPort: w.unsigned_(port.udp_port); return status_ok;
        case PropertyId::IpSubnetMask: w.octet_string(ip_octets(port.mask)); return status_ok;
        case PropertyId::IpDefaultGateway: w.octet_string(ip_octets(port.gateway)); return status_ok;
        case PropertyId::IpDhcpEnable: w.boolean(port.dhcp); return status_ok;
        case PropertyId::BbmdAcceptFdRegistrations: w.boolean(port.accept_fd_registrations); return status_ok;
        case PropertyId::BbmdBroadcastDistributionTable: link_->encode_bdt(i, w); return status_ok;
        case PropertyId::BbmdForeignDeviceTable: link_->encode_fdt(i, w); return status_ok;
        case PropertyId::FdBbmdAddress: encode_host_n_port(w, port.fd_bbmd); return status_ok;
        case PropertyId::FdSubscriptionLifetime: w.unsigned_(port.fd_ttl_s); return status_ok;
        default: return Status::error(ErrorClass::Property, ErrorCode::UnknownProperty);
    }
}

}  // namespace rtos::bacnet
