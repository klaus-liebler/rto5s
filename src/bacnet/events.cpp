// SPDX-License-Identifier: EUPL-1.2
//
// Intrinsic reporting of rtos::bacnet::Device (ANSI/ASHRAE 135-2020 Clause 13.2-13.3, 13.5,
// 13.6-13.10):
//
//   * event algorithms: OUT_OF_RANGE (analog: High_Limit, Low_Limit, Deadband, Limit_Enable),
//     CHANGE_OF_STATE (binary Alarm_Value, multi-state Alarm_Values); fault detection
//     (Reliability != NO_FAULT_DETECTED -> FAULT, reported as CHANGE_OF_RELIABILITY) wins
//     over both. Offnormal and normal transitions wait Time_Delay; fault transitions are
//     immediate.
//   * a transition stamps Event_Time_Stamps, clears its Acked_Transitions bit when the
//     Notification Class requires an acknowledgment, and - if Event_Enable has its bit - sends
//     an UnconfirmedEventNotification to each recipient whose days, time window and
//     transitions match. A device recipient is resolved through Device_Address_Binding (I-Am);
//     an unknown one gets a Who-Is and misses this notification.
//   * AcknowledgeAlarm sets the bit again and sends an ACK_NOTIFICATION (from service()).
//   * GetEventInformation (with continuation), GetAlarmSummary, GetEnrollmentSummary.
#include <algorithm>
#include <cmath>

#include "internal.hpp"
#include "rtos/bacnet/device.hpp"
#include "rtos/time.hpp"

namespace rtos::bacnet {

namespace {

constexpr Status reject_tag = Status::rejected(RejectReason::InvalidTag);

[[nodiscard]] constexpr bool offnormal(EventState s) noexcept {
    return s == EventState::Offnormal || s == EventState::HighLimit || s == EventState::LowLimit;
}

[[nodiscard]] constexpr bool time_le(Time a, Time b) noexcept {
    const auto key = [](Time t) {
        return (t.hour == unspecified ? 0u : t.hour) * 1'000'000u + (t.minute == unspecified ? 0u : t.minute) * 10'000u +
               (t.second == unspecified ? 0u : t.second) * 100u + (t.hundredths == unspecified ? 0u : t.hundredths);
    };
    return key(a) <= key(b);
}

}  // namespace

const NotificationClassState* Device::notification_class(std::uint32_t number) const noexcept {
    for (std::size_t i = 0; i < tables_.notification_classes.size(); ++i) {
        if (tables_.notification_classes[i].instance == number) {
            return &storage_.classes[i];
        }
    }
    return nullptr;
}

EventType Device::event_type(std::size_t i, EventState from, EventState to) const noexcept {
    if (from == EventState::Fault || to == EventState::Fault) {
        return EventType::ChangeOfReliability;
    }
    return is_analog(tables_.points[i].type) ? EventType::OutOfRange : EventType::ChangeOfState;
}

// ---- event state detection ------------------------------------------------------------------------

void Device::service_events(std::uint32_t now_ms) noexcept {
    for (std::size_t i = 0; i < tables_.points.size(); ++i) {
        const PointDef& d = tables_.points[i];
        EventRuntime& e = state(i).event;
        if (!d.alarm.enabled) {
            continue;
        }
        if (e.ack_notify != 0) {
            const float value = present_value(i);
            for (unsigned idx = 0; idx < 3; ++idx) {
                if ((e.ack_notify >> idx) & 1u) {
                    const EventState acked_state =
                        idx == 2 ? EventState::Normal : idx == 1 ? EventState::Fault
                                                                 : (offnormal(e.state) ? e.state : EventState::Offnormal);
                    notify(i, acked_state, acked_state, value, true, e.ack_time);
                }
            }
            e.ack_notify = 0;
        }
        if (!e.detection_enable) {
            continue;
        }
        const float v = present_value(i);
        EventState target = e.state;
        if (reliability(i) != Reliability::NoFaultDetected) {
            target = EventState::Fault;
        } else if (e.state == EventState::Fault) {
            target = EventState::Normal;
        } else if (is_analog(d.type)) {
            const bool high_on = (e.limit_enable & limit_enable::high) != 0;
            const bool low_on = (e.limit_enable & limit_enable::low) != 0;
            const bool above = high_on && v > e.high_limit;
            const bool below = low_on && v < e.low_limit;
            switch (e.state) {
                case EventState::HighLimit:
                    target = below ? EventState::LowLimit
                             : (!high_on || v < e.high_limit - e.deadband) ? EventState::Normal
                                                                            : EventState::HighLimit;
                    break;
                case EventState::LowLimit:
                    target = above ? EventState::HighLimit
                             : (!low_on || v > e.low_limit + e.deadband) ? EventState::Normal
                                                                          : EventState::LowLimit;
                    break;
                default: target = above ? EventState::HighLimit : below ? EventState::LowLimit : EventState::Normal; break;
            }
        } else if (is_binary(d.type)) {
            target = static_cast<std::uint32_t>(v) == e.alarm_values ? EventState::Offnormal : EventState::Normal;
        } else {
            const auto n = static_cast<std::uint32_t>(v);
            target = n >= 1 && n <= 32 && ((e.alarm_values >> (n - 1)) & 1u) != 0 ? EventState::Offnormal
                                                                                  : EventState::Normal;
        }
        if (target == e.state) {
            e.pending = target;
            continue;
        }
        if (target == EventState::Fault || e.state == EventState::Fault) {
            transition(i, target, v);
            continue;
        }
        if (e.pending != target) {
            e.pending = target;
            e.pending_since_ms = now_ms;
        }
        if (now_ms - e.pending_since_ms >= std::uint32_t{e.time_delay_s} * 1000) {
            transition(i, target, v);
        }
    }
}

void Device::transition(std::size_t i, EventState to, float value) noexcept {
    EventRuntime& e = state(i).event;
    const EventState from = e.state;
    e.state = to;
    e.pending = to;
    const DateTime stamp = local_time();
    const unsigned idx = transition_index(to);
    const auto bit = static_cast<std::uint8_t>(1u << idx);
    e.stamps[idx] = stamp;
    const NotificationClassState* nc = notification_class(e.notification_class);
    const bool enabled = (e.event_enable & bit) != 0;
    if (enabled && nc != nullptr && (nc->ack_required & bit) != 0) {
        e.acked = static_cast<std::uint8_t>(e.acked & ~bit);
    } else {
        e.acked |= bit;
    }
    if (enabled) {
        notify(i, from, to, value, false, stamp);
    }
}

std::optional<Address> Device::resolve(const Destination& d) noexcept {
    if (!d.by_device) {
        return d.address;
    }
    for (const Binding& b : storage_.bindings) {
        if (b.used && b.instance == d.device_instance) {
            return b.address;
        }
    }
    std::array<std::byte, 16> buf [[indeterminate]];
    Writer w(buf);
    encode_unconfirmed_header(w, UnconfirmedService::WhoIs);
    w.context_unsigned(0, d.device_instance);
    w.context_unsigned(1, d.device_instance);
    (void)initiate(Address::global_broadcast(), w.data());
    return std::nullopt;
}

void Device::notify(std::size_t i, EventState from, EventState to, float value, bool ack, const DateTime& stamp) noexcept {
    const PointDef& d = tables_.points[i];
    const EventRuntime& e = state(i).event;
    const NotificationClassState* nc = notification_class(e.notification_class);
    if (nc == nullptr) {
        return;
    }
    const unsigned idx = transition_index(to);
    const auto bit = static_cast<std::uint8_t>(1u << idx);
    const EventType type = event_type(i, from, to);
    const std::uint8_t flags = status_flags(i);
    const DateTime now = local_time();
    for (std::size_t k = 0; k < nc->recipient_count; ++k) {
        const Destination& r = nc->recipients[k];
        if ((r.transitions & bit) == 0) {
            continue;
        }
        if (now.specified()) {
            if (now.date.weekday >= 1 && now.date.weekday <= 7 && ((r.valid_days >> (now.date.weekday - 1)) & 1u) == 0) {
                continue;
            }
            if (!time_le(r.from, now.time) || !time_le(now.time, r.to)) {
                continue;
            }
        }
        const std::optional<Address> to_address = resolve(r);
        if (!to_address) {
            continue;
        }
        Writer w(tx_);
        encode_unconfirmed_header(w, UnconfirmedService::EventNotification);
        w.context_unsigned(0, r.process_id);
        w.context_object_id(1, id());
        w.context_object_id(2, {d.type, d.instance});
        w.context_timestamp(3, stamp);
        w.context_unsigned(4, e.notification_class);
        w.context_unsigned(5, nc->priority[idx]);
        w.context_enumerated(6, static_cast<std::uint32_t>(type));
        w.context_enumerated(8, static_cast<std::uint32_t>(ack ? NotifyType::AckNotification : e.notify_type));
        if (!ack) {
            w.context_boolean(9, (nc->ack_required & bit) != 0);
            w.context_enumerated(10, static_cast<std::uint32_t>(from));
        }
        w.context_enumerated(11, static_cast<std::uint32_t>(to));
        if (!ack) {
            w.opening(12);
            switch (type) {
                case EventType::OutOfRange: {
                    const EventState side = offnormal(to) ? to : from;
                    w.opening(5);
                    w.context_real(0, value);
                    w.context_bit_string(1, detail::bits(flags, 4));
                    w.context_real(2, e.deadband);
                    w.context_real(3, side == EventState::LowLimit ? e.low_limit : e.high_limit);
                    w.closing(5);
                    break;
                }
                case EventType::ChangeOfState:
                    w.opening(1);
                    w.opening(0);  // new-state: BACnetPropertyStates
                    if (is_binary(d.type)) {
                        w.context_enumerated(1, static_cast<std::uint32_t>(value));  // binary-value
                    } else {
                        w.context_unsigned(11, static_cast<std::uint32_t>(value));  // unsigned-value
                    }
                    w.closing(0);
                    w.context_bit_string(1, detail::bits(flags, 4));
                    w.closing(1);
                    break;
                case EventType::ChangeOfReliability:
                    w.opening(19);
                    w.context_enumerated(0, static_cast<std::uint32_t>(reliability(i)));
                    w.context_bit_string(1, detail::bits(flags, 4));
                    w.opening(2);  // property-values: the Present_Value
                    w.context_enumerated(0, static_cast<std::uint32_t>(PropertyId::PresentValue));
                    w.opening(2);
                    encode_present_value(i, value, w);
                    w.closing(2);
                    w.closing(2);
                    w.closing(19);
                    break;
            }
            w.closing(12);
        }
        if (!w.overflow() && initiate(*to_address, w.data())) {
            ++stats_.event_notifications;
        }
    }
}

// ---- AcknowledgeAlarm (13.5) ------------------------------------------------------------------------

Status Device::service_acknowledge_alarm(Reader& r, std::uint32_t now_ms) noexcept {
    std::uint32_t pid = 0, acked_state = 0, seq = 0, seq2 = 0;
    ObjectId oid;
    DateTime stamp, ack_time;
    std::string_view source;
    bool utf8 = true;
    if (!r.context_unsigned(0, pid) || !r.context_object_id(1, oid) || !r.context_enumerated(2, acked_state) ||
        !r.context_timestamp(3, stamp, seq) || !r.context_character_string(4, source, utf8) ||
        !r.context_timestamp(5, ack_time, seq2)) {
        return reject_tag;
    }
    if (!r.done()) {
        return Status::rejected(RejectReason::TooManyArguments);
    }
    const Object o = find(oid);
    if (o.kind == Kind::None) {
        return Status::error(ErrorClass::Object, ErrorCode::UnknownObject);
    }
    if (o.kind != Kind::Point || !tables_.points[o.index].alarm.enabled) {
        return Status::error(ErrorClass::Object, ErrorCode::NoAlarmConfigured);
    }
    if (acked_state > static_cast<std::uint32_t>(EventState::LowLimit)) {
        return Status::error(ErrorClass::Services, ErrorCode::InvalidEventState);
    }
    EventRuntime& e = state(o.index).event;
    const auto s = static_cast<EventState>(acked_state);
    const unsigned idx = transition_index(s);
    const auto bit = static_cast<std::uint8_t>(1u << idx);
    if (e.stamps[idx] != stamp) {
        return Status::error(ErrorClass::Services, ErrorCode::InvalidTimeStamp);
    }
    if ((e.acked & bit) != 0) {
        return status_ok;  // already acknowledged
    }
    e.acked |= bit;
    e.ack_notify |= bit;
    e.ack_time = ack_time.specified() ? ack_time : local_time();
    next_eval_ms_ = now_ms;  // the ACK_NOTIFICATION at the next service() pass
    return status_ok;
}

// ---- GetEventInformation (13.12), GetAlarmSummary (13.10), GetEnrollmentSummary (13.11) ---------------

void Device::encode_event_summary(std::size_t i, Writer& w) noexcept {
    const PointDef& d = tables_.points[i];
    const EventRuntime& e = state(i).event;
    const NotificationClassState* nc = notification_class(e.notification_class);
    w.context_object_id(0, {d.type, d.instance});
    w.context_enumerated(1, static_cast<std::uint32_t>(e.state));
    w.context_bit_string(2, detail::bits(e.acked, 3));
    w.opening(3);
    for (const DateTime& t : e.stamps) {
        detail::timestamp(w, t);
    }
    w.closing(3);
    w.context_enumerated(4, static_cast<std::uint32_t>(e.notify_type));
    w.context_bit_string(5, detail::bits(e.event_enable, 3));
    w.opening(6);
    for (unsigned k = 0; k < 3; ++k) {
        w.unsigned_(nc != nullptr ? nc->priority[k] : 255);
    }
    w.closing(6);
}

Status Device::service_get_event_information(Reader& r, Writer& w) noexcept {
    ObjectId last{};
    bool has_last = false;
    if (r.next_is_context(0)) {
        has_last = r.context_object_id(0, last);
        if (!has_last) {
            return reject_tag;
        }
    }
    if (!r.done()) {
        return r.failed() ? reject_tag : Status::rejected(RejectReason::TooManyArguments);
    }
    bool skipping = has_last, more = false;
    w.opening(0);
    for (std::size_t i = 0; i < tables_.points.size(); ++i) {
        const PointDef& d = tables_.points[i];
        if (skipping) {
            skipping = !(d.type == last.type && d.instance == last.instance);
            continue;
        }
        const EventRuntime& e = state(i).event;
        if (!d.alarm.enabled || (e.state == EventState::Normal && e.acked == transition::all)) {
            continue;
        }
        const std::size_t mark = w.size();
        encode_event_summary(i, w);
        if (w.overflow() || w.remaining() < 4) {  // room for the closing tag and moreEvents
            w.rewind(mark);
            more = true;
            break;
        }
    }
    w.closing(0);
    w.context_boolean(1, more);
    return status_ok;
}

Status Device::service_get_alarm_summary(Writer& w) noexcept {
    for (std::size_t i = 0; i < tables_.points.size(); ++i) {
        const PointDef& d = tables_.points[i];
        const EventRuntime& e = state(i).event;
        if (d.alarm.enabled && e.state != EventState::Normal && e.notify_type == NotifyType::Alarm) {
            w.object_id({d.type, d.instance});
            w.enumerated(static_cast<std::uint32_t>(e.state));
            w.bit_string(detail::bits(e.acked, 3));
        }
    }
    return status_ok;
}

Status Device::service_get_enrollment_summary(Reader& r, Writer& w) noexcept {
    std::uint32_t ack_filter = 0, state_filter = 3, type_filter = 0, min_priority = 0, max_priority = 255, nc_filter = 0;
    bool has_type = false, has_nc = false, has_enrollment = false;
    Destination enrollment{};  // the recipient and process identifier of the enrollment filter
    if (!r.context_enumerated(0, ack_filter)) {
        return reject_tag;
    }
    if (r.next_is_opening(1)) {
        // BACnetRecipientProcess: recipient [0] BACnetRecipient, processIdentifier [1]
        has_enrollment = true;
        if (!r.opening(1) || !r.opening(0)) {
            return reject_tag;
        }
        if (r.next_is_context(0)) {
            ObjectId dev;
            if (!r.context_object_id(0, dev)) {
                return reject_tag;
            }
            enrollment.by_device = true;
            enrollment.device_instance = dev.instance;
        } else if (!r.opening(1) || !detail::decode_address(r, enrollment.address) || !r.closing(1)) {
            return reject_tag;
        }
        if (!r.closing(0) || !r.context_unsigned(1, enrollment.process_id) || !r.closing(1)) {
            return reject_tag;
        }
    }
    if (r.next_is_context(2) && !r.context_enumerated(2, state_filter)) {
        return reject_tag;
    }
    if (r.next_is_context(3)) {
        has_type = r.context_enumerated(3, type_filter);
        if (!has_type) {
            return reject_tag;
        }
    }
    if (r.next_is_opening(4)) {
        if (!r.opening(4) || !r.context_unsigned(0, min_priority) || !r.context_unsigned(1, max_priority) ||
            !r.closing(4)) {
            return reject_tag;
        }
    }
    if (r.next_is_context(5)) {
        has_nc = r.context_unsigned(5, nc_filter);
        if (!has_nc) {
            return reject_tag;
        }
    }
    if (!r.done()) {
        return r.failed() ? reject_tag : Status::rejected(RejectReason::TooManyArguments);
    }
    if (ack_filter > 2 || state_filter > 4) {
        return Status::rejected(RejectReason::ParameterOutOfRange);
    }
    for (std::size_t i = 0; i < tables_.points.size(); ++i) {
        const PointDef& d = tables_.points[i];
        const EventRuntime& e = state(i).event;
        if (!d.alarm.enabled) {
            continue;
        }
        const bool all_acked = e.acked == transition::all;
        if ((ack_filter == 1 && !all_acked) || (ack_filter == 2 && all_acked)) {
            continue;
        }
        const bool state_ok = state_filter == 3 || (state_filter == 0 && offnormal(e.state)) ||
                              (state_filter == 1 && e.state == EventState::Fault) ||
                              (state_filter == 2 && e.state == EventState::Normal) ||
                              (state_filter == 4 && e.state != EventState::Normal);
        if (!state_ok) {
            continue;
        }
        const EventType type = e.state == EventState::Fault ? EventType::ChangeOfReliability
                                                             : event_type(i, EventState::Normal, EventState::Offnormal);
        if (has_type && type_filter != static_cast<std::uint32_t>(type)) {
            continue;
        }
        if (has_nc && nc_filter != e.notification_class) {
            continue;
        }
        const NotificationClassState* nc = notification_class(e.notification_class);
        const std::uint8_t priority = nc != nullptr ? nc->priority[transition_index(e.state)] : 255;
        if (priority < min_priority || priority > max_priority) {
            continue;
        }
        if (has_enrollment) {
            bool match = false;
            for (std::size_t k = 0; nc != nullptr && k < nc->recipient_count; ++k) {
                const Destination& rc = nc->recipients[k];
                match |= rc.process_id == enrollment.process_id && rc.by_device == enrollment.by_device &&
                         (rc.by_device ? rc.device_instance == enrollment.device_instance
                                       : rc.address.same_station(enrollment.address));
            }
            if (!match) {
                continue;
            }
        }
        w.object_id({d.type, d.instance});
        w.enumerated(static_cast<std::uint32_t>(type));
        w.enumerated(static_cast<std::uint32_t>(e.state));
        w.unsigned_(priority);
        w.unsigned_(e.notification_class);
    }
    return status_ok;
}

}  // namespace rtos::bacnet
