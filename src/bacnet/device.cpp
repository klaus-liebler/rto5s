// SPDX-License-Identifier: EUPL-1.2
//
// rtos::bacnet::Device: construction, APDU dispatch, the device management services
// (Who-Is, Who-Has, DeviceCommunicationControl, ReinitializeDevice, time synchronisation) and
// the property access services (ReadProperty, ReadPropertyMultiple, WriteProperty,
// WritePropertyMultiple). Clause numbers refer to ANSI/ASHRAE 135-2020.
#include "rtos/bacnet/device.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

#include "rtos/time.hpp"

namespace rtos::bacnet {

namespace {

constexpr Status reject_tag = Status::rejected(RejectReason::InvalidTag);

/// The reader must be at its end: leftovers are too many arguments (20.1.6.2), a failed read a
/// bad tag.
Status finish(const Reader& r) noexcept {
    if (r.failed()) {
        return reject_tag;
    }
    return r.done() ? status_ok : Status::rejected(RejectReason::TooManyArguments);
}

std::uint32_t earliest(std::uint32_t a, std::uint32_t b) noexcept {
    if (a == 0) {
        return b;
    }
    if (b == 0) {
        return a;
    }
    return rtos::earlier(a, b) ? a : b;
}

}  // namespace

Device::Device(const DeviceConfig& config, Tables tables, Storage storage, modbus::RegisterMap& registers, Clock clock,
               DeviceHooks hooks) noexcept
    : config_(config), tables_(tables), storage_(storage), registers_(registers), clock_(clock), hooks_(hooks) {
    contract_assert(storage.points.size() >= tables.points.size());
    contract_assert(storage.classes.size() >= tables.notification_classes.size());
    contract_assert(storage.trends.size() >= tables.trend_logs.size());
    contract_assert(config.instance < max_instance);
    std::size_t records = 0;
    for (const TrendLogDef& t : tables.trend_logs) {
        records += t.records;
    }
    contract_assert(records <= storage.records.size());
    for (std::size_t i = 0; i < tables.points.size(); ++i) {
        const PointDef& d = tables.points[i];
        PointState& s = storage.points[i];
        s = PointState{};
        s.cov_increment = d.cov_increment;
        s.priority.fill(null_priority);
        s.relinquish_default = d.relinquish_default;
        s.oos_value = is_multistate(d.type) ? 1.0f : 0.0f;
        EventRuntime& e = s.event;
        e.detection_enable = d.alarm.enabled;
        e.notification_class = d.alarm.notification_class;
        e.event_enable = d.alarm.event_enable;
        e.notify_type = d.alarm.notify_type;
        e.time_delay_s = d.alarm.time_delay_s;
        e.high_limit = d.alarm.high_limit;
        e.low_limit = d.alarm.low_limit;
        e.deadband = d.alarm.deadband;
        e.limit_enable = d.alarm.limit_enable;
        e.alarm_values = d.alarm.alarm_values;
    }
    for (std::size_t i = 0; i < tables.notification_classes.size(); ++i) {
        storage.classes[i] = NotificationClassState{};
        storage.classes[i].priority = tables.notification_classes[i].priority;
        storage.classes[i].ack_required = tables.notification_classes[i].ack_required;
    }
    for (std::size_t i = 0; i < tables.trend_logs.size(); ++i) {
        storage.trends[i] = TrendState{};
        storage.trends[i].interval_cs = tables.trend_logs[i].interval_s * 100;
    }
    for (CovSubscription& c : storage.cov) {
        c = CovSubscription{};
    }
    for (Binding& b : storage.bindings) {
        b = Binding{};
    }
}

void Device::start(std::uint32_t now_ms) noexcept {
    now_ms_ = now_ms;
    next_eval_ms_ = now_ms;
    for (TrendState& t : storage_.trends.first(tables_.trend_logs.size())) {
        t.next_ms = now_ms;
    }
    announce();
}

void Device::announce() noexcept {
    if (dcc_ == CommunicationEnable::Enable) {
        send_i_am(Address::global_broadcast());
    }
}

// ---- time ----------------------------------------------------------------------------------------

std::uint64_t Device::utc_ms() const noexcept { return clock_.unix_ms != nullptr ? clock_.unix_ms(clock_.context) : 0; }

std::int64_t Device::local_offset_ms(std::uint64_t utc) const noexcept {
    std::int64_t offset = -std::int64_t{config_.utc_offset_min} * 60'000;
    if (config_.eu_summer_time && eu_summer_time(static_cast<std::int64_t>(utc))) {
        offset += 3'600'000;
    }
    return offset;
}

DateTime Device::local_time_of(std::uint64_t utc) const noexcept {
    if (utc == 0) {
        return {};
    }
    return to_date_time(static_cast<std::int64_t>(utc) + local_offset_ms(utc));
}

DateTime Device::local_time() const noexcept { return local_time_of(utc_ms()); }

bool Device::password_ok(std::string_view given, bool present) const noexcept {
    return config_.password.empty() || (present && given == config_.password);
}

// ---- receive ---------------------------------------------------------------------------------------

void Device::receive(const Address& source, std::span<const std::byte> apdu, std::uint32_t now_ms) noexcept {
    now_ms_ = now_ms;
    if (link_ == nullptr || apdu.size() < 2) {
        ++stats_.dropped;
        return;
    }
    const auto type = static_cast<PduType>(std::to_integer<std::uint8_t>(apdu[0]) >> 4);
    if (type == PduType::ConfirmedRequest) {
        ConfirmedHeader h;
        if (!decode_confirmed(apdu, h)) {
            ++stats_.dropped;
            return;
        }
        const auto service = static_cast<ConfirmedService>(h.service);
        if (dcc_ == CommunicationEnable::Disable && service != ConfirmedService::DeviceCommunicationControl &&
            service != ConfirmedService::ReinitializeDevice) {
            ++stats_.dropped;  // 16.1.1.3.1: everything else is ignored
            return;
        }
        ++stats_.requests;
        if (h.segmented) {
            Writer w(tx_);
            encode_abort(w, h.invoke_id, AbortReason::SegmentationNotSupported);
            ++stats_.aborts;
            respond(source, w.data());
            return;
        }
        confirmed(source, h, now_ms);
    } else if (type == PduType::UnconfirmedRequest) {
        if (dcc_ == CommunicationEnable::Disable) {
            ++stats_.dropped;
            return;
        }
        ++stats_.unconfirmed;
        unconfirmed(source, std::to_integer<std::uint8_t>(apdu[1]), apdu.subspan(2), now_ms);
    }
    // acknowledgements, errors and aborts: the device sends no confirmed requests
}

void Device::respond(const Address& to, std::span<const std::byte> apdu) noexcept {
    if (link_ != nullptr) {
        (void)link_->send(to, false, apdu);
    }
}

bool Device::initiate(const Address& to, std::span<const std::byte> apdu) noexcept {
    if (link_ == nullptr || dcc_ != CommunicationEnable::Enable) {
        return false;
    }
    return link_->send(to, false, apdu);
}

namespace {

/// Object, property and a single value for the trace: of a request, or of a ReadProperty answer.
void describe(ConfirmedService service, std::span<const std::byte> body, trace::Operation& op) noexcept {
    using enum ConfirmedService;
    const bool multiple = service == ReadPropertyMultiple || service == WritePropertyMultiple;
    const bool one = service == ReadProperty || service == WriteProperty;
    Reader r(body);
    ObjectId oid;
    std::uint32_t pid = 0, property = 0, index = 0;
    if (service == SubscribeCov || service == SubscribeCovProperty) {
        if (r.context_unsigned(0, pid) && r.context_object_id(1, oid)) {
            op.object = oid.encoded();
            op.item = static_cast<std::uint32_t>(PropertyId::PresentValue);
        }
        return;
    }
    if ((!multiple && !one) || !r.context_object_id(0, oid)) {
        return;
    }
    op.object = oid.encoded();
    if ((multiple && !r.opening(1)) || !r.context_enumerated(multiple ? 0 : 1, property)) {
        return;
    }
    op.item = property;
    Value v;
    if (multiple || (r.next_is_context(2) && !r.context_unsigned(2, index)) || !r.opening(3) || !r.application(v)) {
        return;
    }
    switch (v.tag) {
        case AppTag::Boolean: op.kind = trace::ValueKind::Boolean, op.value = v.boolean; break;
        case AppTag::Unsigned:
        case AppTag::Enumerated: op.kind = trace::ValueKind::Unsigned, op.value = v.unsigned_value; break;
        case AppTag::Signed: op.kind = trace::ValueKind::Signed, op.value = static_cast<std::uint32_t>(v.signed_value); break;
        case AppTag::Real: op.kind = trace::ValueKind::Real, op.value = std::bit_cast<std::uint32_t>(v.real); break;
        default: break;
    }
}

}  // namespace

void Device::confirmed(const Address& source, const ConfirmedHeader& h, std::uint32_t now_ms) noexcept {
    Writer w(tx_);
    w.limit(h.max_apdu);
    invoke_id_ = h.invoke_id;
    Reader r(h.body);
    const auto service = static_cast<ConfirmedService>(h.service);
    bool complex = false, wpm_error = false;
    Status st = status_ok;
    const auto complex_header = [&] {
        encode_complex_ack_header(w, h.invoke_id, h.service);
        complex = true;
    };
    switch (service) {
        case ConfirmedService::ReadProperty:
            complex_header();
            st = service_read_property(r, w);
            break;
        case ConfirmedService::ReadPropertyMultiple:
            complex_header();
            st = service_read_property_multiple(r, w);
            break;
        case ConfirmedService::WriteProperty: st = service_write_property(r); break;
        case ConfirmedService::WritePropertyMultiple: st = service_write_property_multiple(r, w, wpm_error); break;
        case ConfirmedService::SubscribeCov: st = service_subscribe_cov(r, source, false, now_ms); break;
        case ConfirmedService::SubscribeCovProperty: st = service_subscribe_cov(r, source, true, now_ms); break;
        case ConfirmedService::DeviceCommunicationControl: st = service_dcc(r, now_ms); break;
        case ConfirmedService::ReinitializeDevice: st = service_reinitialize(r, now_ms); break;
        case ConfirmedService::ReadRange:
            complex_header();
            st = service_read_range(r, w);
            break;
        case ConfirmedService::GetEventInformation:
            complex_header();
            st = service_get_event_information(r, w);
            break;
        case ConfirmedService::GetAlarmSummary:
            complex_header();
            st = r.done() ? service_get_alarm_summary(w) : Status::rejected(RejectReason::TooManyArguments);
            break;
        case ConfirmedService::GetEnrollmentSummary:
            complex_header();
            st = service_get_enrollment_summary(r, w);
            break;
        case ConfirmedService::AcknowledgeAlarm: st = service_acknowledge_alarm(r, now_ms); break;
        default: st = Status::rejected(RejectReason::UnrecognizedService); break;
    }
    trace::Operation op{.code = h.service};
    describe(service, h.body, op);
    if (st.ok && !st.reject && service == ConfirmedService::ReadProperty && w.size() > 3) {
        describe(service, w.data().subspan(3), op);  // behind the ComplexACK header: the value read
    }
    if (const Object o = find(ObjectId::decode(op.object)); op.item != 0 && o.kind != Kind::None) {
        op.text = object_name(o);
    }
    op.error = st.reject || !st.ok || wpm_error;
    op.status = st.reject ? trace::bacnet_reject | static_cast<std::uint32_t>(st.reason)
                : !st.ok  ? static_cast<std::uint32_t>(st.cls) << 16 | static_cast<std::uint32_t>(st.code)
                          : 0;
    if (st.reject) {
        w.rewind(0);
        encode_reject(w, h.invoke_id, st.reason);
        ++stats_.rejects;
    } else if (!st.ok) {
        w.rewind(0);
        encode_error(w, h.invoke_id, h.service, st.cls, st.code);
        ++stats_.errors;
    } else if (wpm_error) {
        ++stats_.errors;  // the service wrote its WritePropertyMultiple-Error
    } else if (!complex) {
        w.rewind(0);
        encode_simple_ack(w, h.invoke_id, h.service);
    }
    if (w.overflow()) {
        // longer than the requester accepts, and the device cannot segment (5.4.5.3)
        w.rewind(0);
        encode_abort(w, h.invoke_id, AbortReason::SegmentationNotSupported);
        ++stats_.aborts;
        op.error = true;
        op.status = trace::bacnet_abort | static_cast<std::uint32_t>(AbortReason::SegmentationNotSupported);
    }
    respond(source, w.data());
    link_->trace(source, op);
}

void Device::unconfirmed(const Address& source, std::uint8_t service, std::span<const std::byte> body,
                         std::uint32_t now_ms) noexcept {
    link_->trace(source, {.code = static_cast<std::uint16_t>(trace::bacnet_unconfirmed | service)});
    switch (static_cast<UnconfirmedService>(service)) {
        case UnconfirmedService::WhoIs: who_is(source, body); break;
        case UnconfirmedService::WhoHas: who_has(source, body); break;
        case UnconfirmedService::IAm: i_am(source, body, now_ms); break;
        case UnconfirmedService::TimeSynchronization: time_sync(body, false); break;
        case UnconfirmedService::UtcTimeSynchronization: time_sync(body, true); break;
        default: break;  // notifications and other services are for clients
    }
}

// ---- device and object binding (16.10, 16.9) --------------------------------------------------------

void Device::send_i_am(const Address& to) noexcept {
    if (link_ == nullptr) {
        return;
    }
    std::array<std::byte, 32> buf [[indeterminate]];
    Writer w(buf);
    encode_unconfirmed_header(w, UnconfirmedService::IAm);
    w.object_id(id());
    w.unsigned_(device_max_apdu);
    w.enumerated(static_cast<std::uint32_t>(Segmentation::None));
    w.unsigned_(config_.vendor_id);
    (void)link_->send(to, false, w.data());
}

void Device::who_is(const Address& source, std::span<const std::byte> body) noexcept {
    Reader r(body);
    std::uint32_t low = 0, high = max_instance;
    if (!r.done()) {
        if (!r.context_unsigned(0, low) || !r.context_unsigned(1, high) || !r.done()) {
            ++stats_.dropped;  // a range needs both limits (16.10.1.1)
            return;
        }
    }
    if (config_.instance < low || config_.instance > high) {
        return;
    }
    // I-Am is the one initiation DCC "disable initiation" still allows (16.1.1.3.1)
    send_i_am(source.net != 0 ? Address::global_broadcast(source.link) : Address::local_broadcast(source.link));
}

void Device::who_has(const Address& source, std::span<const std::byte> body) noexcept {
    Reader r(body);
    std::uint32_t low = 0, high = max_instance;
    if (r.next_is_context(0)) {
        if (!r.context_unsigned(0, low) || !r.context_unsigned(1, high)) {
            return;
        }
    }
    if (config_.instance < low || config_.instance > high) {
        return;
    }
    Object found{};
    if (r.next_is_context(2)) {
        ObjectId oid;
        if (!r.context_object_id(2, oid)) {
            return;
        }
        found = find(oid);
    } else {
        std::string_view name;
        bool utf8 = false;
        if (!r.context_character_string(3, name, utf8) || !utf8) {
            return;
        }
        for (std::size_t i = 0; i < object_count() && found.kind == Kind::None; ++i) {
            const Object o = find(object_at(i));
            if (object_name(o) == name) {
                found = o;
            }
        }
    }
    if (found.kind == Kind::None || !r.done()) {
        return;
    }
    std::array<std::byte, 128> buf [[indeterminate]];
    Writer w(buf);
    encode_unconfirmed_header(w, UnconfirmedService::IHave);
    w.object_id(id());
    w.object_id(id_of(found));
    w.character_string(object_name(found));
    if (!w.overflow()) {
        (void)initiate(source.net != 0 ? Address::global_broadcast(source.link) : Address::local_broadcast(source.link),
                       w.data());
    }
}

void Device::i_am(const Address& source, std::span<const std::byte> body, std::uint32_t now_ms) noexcept {
    Reader r(body);
    Value oid, max_apdu, segmentation, vendor;
    if (!r.application(oid) || oid.tag != AppTag::ObjectId || oid.object_id.type != ObjectType::Device ||
        !r.application(max_apdu) || !r.application(segmentation) || !r.application(vendor) ||
        oid.object_id.instance == config_.instance) {
        return;
    }
    Binding* slot = nullptr;
    for (Binding& b : storage_.bindings) {
        if (b.used && b.instance == oid.object_id.instance) {
            slot = &b;
            break;
        }
    }
    if (slot == nullptr) {
        for (Binding& b : storage_.bindings) {
            if (!b.used && slot == nullptr) {
                slot = &b;
            }
        }
    }
    if (slot == nullptr) {
        // full: replace the oldest binding
        for (Binding& b : storage_.bindings) {
            if (slot == nullptr || rtos::earlier(b.learned_ms, slot->learned_ms)) {
                slot = &b;
            }
        }
    }
    if (slot != nullptr) {
        *slot = {true, oid.object_id.instance, source, now_ms};
    }
}

void Device::time_sync(std::span<const std::byte> body, bool utc) noexcept {
    Reader r(body);
    Value d, t;
    if (!r.application(d) || d.tag != AppTag::Date || !r.application(t) || t.tag != AppTag::Time || !r.done()) {
        return;
    }
    const DateTime dt{d.date, t.time};
    if (clock_.set_unix_ms == nullptr || dt.date.year == unspecified || dt.date.month < 1 || dt.date.month > 12 ||
        dt.date.day < 1 || dt.date.day > 31 || dt.time.hour > 23 || dt.time.minute > 59 || dt.time.second > 59) {
        return;
    }
    std::int64_t ms = to_unix_ms(dt);
    if (!utc) {
        // local -> UTC: standard time offset, then summer time if it applies at that instant
        ms += std::int64_t{config_.utc_offset_min} * 60'000;
        if (config_.eu_summer_time && eu_summer_time(ms - 3'600'000)) {
            ms -= 3'600'000;
        }
    }
    if (ms > 0) {
        clock_.set_unix_ms(clock_.context, static_cast<std::uint64_t>(ms));
    }
}

// ---- DeviceCommunicationControl (16.1), ReinitializeDevice (16.4) ---------------------------------------

Status Device::service_dcc(Reader& r, std::uint32_t now_ms) noexcept {
    std::uint32_t minutes = 0, enable = 0;
    bool has_duration = false;
    if (r.next_is_context(0)) {
        has_duration = r.context_unsigned(0, minutes);
        if (!has_duration || minutes > 0xFFFF) {
            return reject_tag;
        }
    }
    if (!r.context_enumerated(1, enable)) {
        return reject_tag;
    }
    std::string_view password;
    bool utf8 = true, has_password = false;
    if (r.next_is_context(2)) {
        has_password = r.context_character_string(2, password, utf8);
        if (!has_password) {
            return reject_tag;
        }
    }
    if (const Status s = finish(r); !s.ok) {
        return s;
    }
    if (enable > static_cast<std::uint32_t>(CommunicationEnable::DisableInitiation)) {
        return Status::rejected(RejectReason::UndefinedEnumeration);
    }
    if (!password_ok(password, has_password) || !utf8) {
        return Status::error(ErrorClass::Security, ErrorCode::PasswordFailure);
    }
    dcc_ = static_cast<CommunicationEnable>(enable);
    dcc_timed_ = dcc_ != CommunicationEnable::Enable && has_duration && minutes > 0;
    dcc_until_ms_ = now_ms + minutes * 60'000;
    return status_ok;
}

Status Device::service_reinitialize(Reader& r, std::uint32_t now_ms) noexcept {
    std::uint32_t state = 0;
    if (!r.context_enumerated(0, state)) {
        return reject_tag;
    }
    std::string_view password;
    bool utf8 = true, has_password = false;
    if (r.next_is_context(1)) {
        has_password = r.context_character_string(1, password, utf8);
        if (!has_password) {
            return reject_tag;
        }
    }
    if (const Status s = finish(r); !s.ok) {
        return s;
    }
    if (state > static_cast<std::uint32_t>(ReinitializeState::ActivateChanges)) {
        return Status::rejected(RejectReason::UndefinedEnumeration);
    }
    if (!password_ok(password, has_password) || !utf8) {
        return Status::error(ErrorClass::Security, ErrorCode::PasswordFailure);
    }
    const auto s = static_cast<ReinitializeState>(state);
    switch (s) {
        case ReinitializeState::Coldstart:
        case ReinitializeState::Warmstart:
            if (hooks_.reinitialize == nullptr) {
                return Status::error(ErrorClass::Services, ErrorCode::OptionalFunctionalityNotSupported);
            }
            reinit_pending_ = s;
            reinit_at_ms_ = now_ms + 100;  // after the SimpleAck has left
            return status_ok;
        case ReinitializeState::ActivateChanges: return status_ok;  // nothing is pending (Changes_Pending FALSE)
        default: return Status::error(ErrorClass::Services, ErrorCode::OptionalFunctionalityNotSupported);
    }
}

// ---- ReadProperty (15.5) -----------------------------------------------------------------------------

Status Device::service_read_property(Reader& r, Writer& w) noexcept {
    ObjectId oid;
    std::uint32_t prop = 0, index = array_all;
    if (!r.context_object_id(0, oid) || !r.context_enumerated(1, prop)) {
        return reject_tag;
    }
    if (r.next_is_context(2) && !r.context_unsigned(2, index)) {
        return reject_tag;
    }
    if (const Status s = finish(r); !s.ok) {
        return s;
    }
    const Object o = find(oid);
    if (o.kind == Kind::None) {
        return Status::error(ErrorClass::Object, ErrorCode::UnknownObject);
    }
    const auto p = static_cast<PropertyId>(prop);
    if (p == PropertyId::All || p == PropertyId::Required || p == PropertyId::Optional) {
        return Status::error(ErrorClass::Property, ErrorCode::UnknownProperty);  // RPM only (15.7)
    }
    w.context_object_id(0, id_of(o));
    w.context_enumerated(1, prop);
    if (index != array_all) {
        w.context_unsigned(2, index);
    }
    w.opening(3);
    if (const Status s = read_property(o, p, index, w); !s.ok) {
        return s;
    }
    w.closing(3);
    return status_ok;
}

// ---- ReadPropertyMultiple (15.7) --------------------------------------------------------------------------

Status Device::service_read_property_multiple(Reader& r, Writer& w) noexcept {
    if (r.done()) {
        return Status::rejected(RejectReason::MissingRequiredParameter);
    }
    const auto result = [&](Object o, PropertyId p, std::uint32_t index) {
        if (w.overflow()) {
            return;
        }
        w.context_enumerated(2, static_cast<std::uint32_t>(p));
        if (index != array_all) {
            w.context_unsigned(3, index);
        }
        const std::size_t mark = w.size();
        w.opening(4);
        const Status s = o.kind == Kind::None ? Status::error(ErrorClass::Object, ErrorCode::UnknownObject)
                                               : read_property(o, p, index, w);
        if (s.ok) {
            w.closing(4);
        } else if (!w.overflow()) {
            w.rewind(mark);
            w.opening(5);
            w.enumerated(static_cast<std::uint32_t>(s.cls));
            w.enumerated(static_cast<std::uint32_t>(s.code));
            w.closing(5);
        }
    };
    while (!r.done()) {
        ObjectId oid;
        if (!r.context_object_id(0, oid) || !r.opening(1) || r.next_is_closing(1)) {
            return r.failed() ? reject_tag : Status::rejected(RejectReason::MissingRequiredParameter);
        }
        const Object o = find(oid);
        w.context_object_id(0, o.kind == Kind::None ? oid : id_of(o));
        w.opening(1);
        while (!r.next_is_closing(1)) {
            std::uint32_t prop = 0, index = array_all;
            if (!r.context_enumerated(0, prop) || (r.next_is_context(1) && !r.context_unsigned(1, index))) {
                return reject_tag;
            }
            const auto p = static_cast<PropertyId>(prop);
            if ((p == PropertyId::All || p == PropertyId::Required || p == PropertyId::Optional) && o.kind != Kind::None) {
                if (p != PropertyId::Optional) {
                    result(o, PropertyId::ObjectIdentifier, array_all);
                    result(o, PropertyId::ObjectName, array_all);
                    result(o, PropertyId::ObjectType, array_all);
                }
                PropList list;
                property_list(o, list);
                for (const Prop& q : list) {
                    if (p == PropertyId::All || (p == PropertyId::Required) == q.required) {
                        result(o, q.id, array_all);
                    }
                }
            } else {
                result(o, p, index);
            }
        }
        if (!r.closing(1)) {
            return reject_tag;
        }
        w.closing(1);
        if (w.overflow()) {
            return status_ok;  // confirmed() turns it into the Abort
        }
    }
    return r.failed() ? reject_tag : status_ok;
}

// ---- WriteProperty (15.9), WritePropertyMultiple (15.10) ------------------------------------------------

Status Device::service_write_property(Reader& r) noexcept {
    ObjectId oid;
    std::uint32_t prop = 0, index = array_all, priority = 16;
    std::span<const std::byte> value;
    if (!r.context_object_id(0, oid) || !r.context_enumerated(1, prop)) {
        return reject_tag;
    }
    if (r.next_is_context(2) && !r.context_unsigned(2, index)) {
        return reject_tag;
    }
    if (!r.enclosed(3, value)) {
        return reject_tag;
    }
    if (r.next_is_context(4) && !r.context_unsigned(4, priority)) {
        return reject_tag;
    }
    if (const Status s = finish(r); !s.ok) {
        return s;
    }
    if (priority < 1 || priority > 16) {
        return Status::error(ErrorClass::Property, ErrorCode::ValueOutOfRange);
    }
    return write_property(find(oid), static_cast<PropertyId>(prop), index, value, static_cast<std::uint8_t>(priority));
}

Status Device::service_write_property_multiple(Reader& r, Writer& w, bool& wpm_error) noexcept {
    if (r.done()) {
        return Status::rejected(RejectReason::MissingRequiredParameter);
    }
    while (!r.done()) {
        ObjectId oid;
        if (!r.context_object_id(0, oid) || !r.opening(1) || r.next_is_closing(1)) {
            return r.failed() ? reject_tag : Status::rejected(RejectReason::MissingRequiredParameter);
        }
        const Object o = find(oid);
        while (!r.next_is_closing(1)) {
            std::uint32_t prop = 0, index = array_all, priority = 16;
            std::span<const std::byte> value;
            if (!r.context_enumerated(0, prop) || (r.next_is_context(1) && !r.context_unsigned(1, index)) ||
                !r.enclosed(2, value) || (r.next_is_context(3) && !r.context_unsigned(3, priority))) {
                return reject_tag;
            }
            Status s = priority < 1 || priority > 16 ? Status::error(ErrorClass::Property, ErrorCode::ValueOutOfRange)
                                                     : write_property(o, static_cast<PropertyId>(prop), index, value,
                                                                      static_cast<std::uint8_t>(priority));
            if (s.reject) {
                return s;
            }
            if (!s.ok) {
                // WritePropertyMultiple-Error (15.10.1.3.2): the error and the first failed write
                w.rewind(0);
                w.u8(static_cast<std::uint8_t>(PduType::Error) << 4);
                w.u8(invoke_id_);
                w.u8(static_cast<std::uint8_t>(ConfirmedService::WritePropertyMultiple));
                w.opening(0);
                w.enumerated(static_cast<std::uint32_t>(s.cls));
                w.enumerated(static_cast<std::uint32_t>(s.code));
                w.closing(0);
                w.opening(1);
                w.context_object_id(0, oid);
                w.context_enumerated(1, prop);
                if (index != array_all) {
                    w.context_unsigned(2, index);
                }
                w.closing(1);
                wpm_error = true;
                return status_ok;
            }
        }
        if (!r.closing(1)) {
            return reject_tag;
        }
    }
    return r.failed() ? reject_tag : status_ok;
}

// ---- generic property access --------------------------------------------------------------------------

namespace {
[[nodiscard]] constexpr bool is_array_property(PropertyId p) noexcept {
    switch (p) {
        case PropertyId::ObjectList:
        case PropertyId::PriorityArray:
        case PropertyId::StateText:
        case PropertyId::EventTimeStamps:
        case PropertyId::Priority:
        case PropertyId::PropertyList: return true;
        default: return false;
    }
}
[[nodiscard]] constexpr bool is_core(PropertyId p) noexcept {
    return p == PropertyId::ObjectIdentifier || p == PropertyId::ObjectName || p == PropertyId::ObjectType ||
           p == PropertyId::PropertyList;
}
}  // namespace

Status Device::read_property(Object o, PropertyId p, std::uint32_t index, Writer& w) noexcept {
    if (o.kind == Kind::None) {
        return Status::error(ErrorClass::Object, ErrorCode::UnknownObject);
    }
    if (!has_property(o, p)) {
        return Status::error(ErrorClass::Property, ErrorCode::UnknownProperty);
    }
    if (index != array_all && !is_array_property(p)) {
        return Status::error(ErrorClass::Property, ErrorCode::PropertyIsNotAnArray);
    }
    switch (p) {
        case PropertyId::ObjectIdentifier: w.object_id(id_of(o)); return status_ok;
        case PropertyId::ObjectName: w.character_string(object_name(o)); return status_ok;
        case PropertyId::ObjectType: w.enumerated(static_cast<std::uint32_t>(id_of(o).type)); return status_ok;
        case PropertyId::PropertyList: {
            PropList list;
            property_list(o, list);
            if (index == 0) {
                w.unsigned_(list.size());
            } else if (index == array_all) {
                for (const Prop& q : list) {
                    w.enumerated(static_cast<std::uint32_t>(q.id));
                }
            } else if (index <= list.size()) {
                w.enumerated(static_cast<std::uint32_t>(list[index - 1].id));
            } else {
                return Status::error(ErrorClass::Property, ErrorCode::InvalidArrayIndex);
            }
            return status_ok;
        }
        default: break;
    }
    switch (o.kind) {
        case Kind::Device: return read_device(p, index, w);
        case Kind::Point: return read_point(o.index, p, index, w);
        case Kind::NotificationClass: return read_notification_class(o.index, p, index, w);
        case Kind::TrendLog: return read_trend_log(o.index, p, index, w);
        case Kind::NetworkPort: return read_network_port(o.index, p, index, w);
        default: return Status::error(ErrorClass::Object, ErrorCode::UnknownObject);
    }
}

Status Device::write_property(Object o, PropertyId p, std::uint32_t index, std::span<const std::byte> value,
                              std::uint8_t priority) noexcept {
    if (o.kind == Kind::None) {
        return Status::error(ErrorClass::Object, ErrorCode::UnknownObject);
    }
    if (!has_property(o, p)) {
        return Status::error(ErrorClass::Property, ErrorCode::UnknownProperty);
    }
    if (index != array_all && !is_array_property(p)) {
        return Status::error(ErrorClass::Property, ErrorCode::PropertyIsNotAnArray);
    }
    if (is_core(p)) {
        return Status::error(ErrorClass::Property, ErrorCode::WriteAccessDenied);
    }
    Reader r(value);
    switch (o.kind) {
        case Kind::Device:
            if (index != array_all) {
                return Status::error(ErrorClass::Property, ErrorCode::WriteAccessDenied);
            }
            return write_device(p, r);
        case Kind::Point: return write_point(o.index, p, index, r, priority);
        case Kind::NotificationClass: return write_notification_class(o.index, p, index, r);
        case Kind::TrendLog:
            if (index != array_all) {
                return Status::error(ErrorClass::Property, ErrorCode::WriteAccessDenied);
            }
            return write_trend_log(o.index, p, r);
        default: return Status::error(ErrorClass::Property, ErrorCode::WriteAccessDenied);
    }
}

// ---- objects -----------------------------------------------------------------------------------------

std::size_t Device::object_count() const noexcept {
    return 1 + tables_.points.size() + tables_.notification_classes.size() + tables_.trend_logs.size() +
           (link_ != nullptr ? link_->port_count() : 0);
}

ObjectId Device::object_at(std::size_t i) const noexcept {
    if (i == 0) {
        return id();
    }
    --i;
    if (i < tables_.points.size()) {
        return {tables_.points[i].type, tables_.points[i].instance};
    }
    i -= tables_.points.size();
    if (i < tables_.notification_classes.size()) {
        return {ObjectType::NotificationClass, tables_.notification_classes[i].instance};
    }
    i -= tables_.notification_classes.size();
    if (i < tables_.trend_logs.size()) {
        return {ObjectType::TrendLog, tables_.trend_logs[i].instance};
    }
    i -= tables_.trend_logs.size();
    return {ObjectType::NetworkPort, static_cast<std::uint32_t>(i + 1)};
}

Device::Object Device::find(ObjectId oid) const noexcept {
    switch (oid.type) {
        case ObjectType::Device:
            // the wildcard instance addresses this device (12.11.1)
            return oid.instance == config_.instance || oid.instance == max_instance ? Object{Kind::Device, 0} : Object{};
        case ObjectType::NotificationClass:
            for (std::size_t i = 0; i < tables_.notification_classes.size(); ++i) {
                if (tables_.notification_classes[i].instance == oid.instance) {
                    return {Kind::NotificationClass, i};
                }
            }
            return {};
        case ObjectType::TrendLog:
            for (std::size_t i = 0; i < tables_.trend_logs.size(); ++i) {
                if (tables_.trend_logs[i].instance == oid.instance) {
                    return {Kind::TrendLog, i};
                }
            }
            return {};
        case ObjectType::NetworkPort:
            if (link_ != nullptr && oid.instance >= 1 && oid.instance <= link_->port_count()) {
                return {Kind::NetworkPort, oid.instance - 1};
            }
            return {};
        default:
            for (std::size_t i = 0; i < tables_.points.size(); ++i) {
                if (tables_.points[i].type == oid.type && tables_.points[i].instance == oid.instance) {
                    return {Kind::Point, i};
                }
            }
            return {};
    }
}

ObjectId Device::id_of(Object o) const noexcept {
    switch (o.kind) {
        case Kind::Device: return id();
        case Kind::Point: return {tables_.points[o.index].type, tables_.points[o.index].instance};
        case Kind::NotificationClass: return {ObjectType::NotificationClass, tables_.notification_classes[o.index].instance};
        case Kind::TrendLog: return {ObjectType::TrendLog, tables_.trend_logs[o.index].instance};
        case Kind::NetworkPort: return {ObjectType::NetworkPort, static_cast<std::uint32_t>(o.index + 1)};
        default: return {};
    }
}

std::string_view Device::object_name(Object o) const noexcept {
    switch (o.kind) {
        case Kind::Device: return config_.name;
        case Kind::Point: return tables_.points[o.index].name;
        case Kind::NotificationClass: return tables_.notification_classes[o.index].name;
        case Kind::TrendLog: return tables_.trend_logs[o.index].name;
        case Kind::NetworkPort: return link_ != nullptr ? link_->port(o.index).name : std::string_view{};
        default: return {};
    }
}

// ---- timers ----------------------------------------------------------------------------------------

void Device::service(std::uint32_t now_ms) noexcept {
    now_ms_ = now_ms;
    if (dcc_timed_ && rtos::reached(now_ms, dcc_until_ms_)) {
        dcc_ = CommunicationEnable::Enable;
        dcc_timed_ = false;
    }
    if (reinit_pending_ && rtos::reached(now_ms, reinit_at_ms_)) {
        const ReinitializeState s = *reinit_pending_;
        reinit_pending_.reset();
        hooks_.reinitialize(hooks_.context, s);
    }
    if (!restart_time_set_) {
        if (const std::uint64_t utc = utc_ms(); utc != 0) {
            restart_utc_ms_ = utc - now_ms;  // the restart was now_ms milliseconds ago (tick starts at boot)
            restart_time_set_ = true;
        }
    }
    if (rtos::reached(now_ms, next_eval_ms_)) {
        next_eval_ms_ = now_ms + config_.evaluation_ms;
        service_events(now_ms);
        service_cov(now_ms);
    }
    service_trends(now_ms);
}

std::uint32_t Device::next_deadline() const noexcept {
    std::uint32_t next = next_eval_ms_ == 0 ? 1 : next_eval_ms_;
    if (dcc_timed_) {
        next = earliest(next, dcc_until_ms_ == 0 ? 1 : dcc_until_ms_);
    }
    if (reinit_pending_) {
        next = earliest(next, reinit_at_ms_ == 0 ? 1 : reinit_at_ms_);
    }
    for (std::size_t t = 0; t < tables_.trend_logs.size(); ++t) {
        if (storage_.trends[t].enable) {
            next = earliest(next, storage_.trends[t].next_ms == 0 ? 1 : storage_.trends[t].next_ms);
        }
    }
    return next;
}

}  // namespace rtos::bacnet
