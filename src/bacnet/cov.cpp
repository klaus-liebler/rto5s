// SPDX-License-Identifier: EUPL-1.2
//
// Change of value reporting of rtos::bacnet::Device (ANSI/ASHRAE 135-2020 13.1, 13.14,
// 13.15): SubscribeCOV and SubscribeCOVProperty with UnconfirmedCOVNotification.
//
//   * a notification goes out when Status_Flags change, an analog Present_Value moved by the
//     COV increment (the subscription's own for SubscribeCOVProperty, else COV_Increment)
//     since the last notification, or a binary/multi-state value changed; and once right
//     after every successful (re)subscription (13.14.2)
//   * subscriptions expire after their lifetime (0: never); confirmed notifications are refused
#include <cmath>

#include "internal.hpp"
#include "rtos/bacnet/device.hpp"
#include "rtos/time.hpp"

namespace rtos::bacnet {

namespace {
constexpr Status reject_tag = Status::rejected(RejectReason::InvalidTag);
}

Status Device::service_subscribe_cov(Reader& r, const Address& source, bool by_property, std::uint32_t now_ms) noexcept {
    std::uint32_t pid = 0, lifetime = 0, prop = static_cast<std::uint32_t>(PropertyId::PresentValue), index = array_all;
    ObjectId oid;
    bool confirmed = false, has_confirmed = false, has_lifetime = false, has_increment = false;
    float increment = 0;
    if (!r.context_unsigned(0, pid) || !r.context_object_id(1, oid)) {
        return reject_tag;
    }
    if (r.next_is_context(2)) {
        has_confirmed = r.context_boolean(2, confirmed);
        if (!has_confirmed) {
            return reject_tag;
        }
    }
    if (r.next_is_context(3)) {
        has_lifetime = r.context_unsigned(3, lifetime);
        if (!has_lifetime) {
            return reject_tag;
        }
    }
    if (by_property) {
        if (!r.opening(4) || !r.context_enumerated(0, prop) || (r.next_is_context(1) && !r.context_unsigned(1, index)) ||
            !r.closing(4)) {
            return reject_tag;
        }
        if (r.next_is_context(5)) {
            has_increment = r.context_real(5, increment);
            if (!has_increment) {
                return reject_tag;
            }
        }
    }
    if (r.failed()) {
        return reject_tag;
    }
    if (!r.done()) {
        return Status::rejected(RejectReason::TooManyArguments);
    }
    const auto property = static_cast<PropertyId>(prop);
    const auto same = [&](const CovSubscription& s) {
        return s.active && s.subscriber.same_station(source) && s.process_id == pid && s.object == oid &&
               s.by_property == by_property && s.property == property;
    };
    // both optional parameters absent: a cancellation (13.14.1.1.2); unknown ones are no error
    if (!has_confirmed && !has_lifetime) {
        for (CovSubscription& s : storage_.cov) {
            if (same(s)) {
                s.active = false;
            }
        }
        return status_ok;
    }
    const Object o = find(oid);
    if (o.kind == Kind::None) {
        return Status::error(ErrorClass::Object, ErrorCode::UnknownObject);
    }
    if (o.kind != Kind::Point) {
        return Status::error(ErrorClass::Object, ErrorCode::OptionalFunctionalityNotSupported);
    }
    if (by_property) {
        if (property != PropertyId::PresentValue && property != PropertyId::StatusFlags) {
            return Status::error(ErrorClass::Property, ErrorCode::NotCovProperty);
        }
        if (index != array_all) {
            return Status::error(ErrorClass::Property, ErrorCode::PropertyIsNotAnArray);
        }
        if (has_increment && (!std::isfinite(increment) || increment < 0)) {
            return Status::error(ErrorClass::Property, ErrorCode::ValueOutOfRange);
        }
    }
    if (confirmed) {
        return Status::error(ErrorClass::Services, ErrorCode::OptionalFunctionalityNotSupported);
    }
    CovSubscription* slot = nullptr;
    for (CovSubscription& s : storage_.cov) {
        if (same(s)) {
            slot = &s;
            break;
        }
    }
    if (slot == nullptr) {
        for (CovSubscription& s : storage_.cov) {
            if (!s.active) {
                slot = &s;
                break;
            }
        }
    }
    if (slot == nullptr) {
        return Status::error(ErrorClass::Resources, ErrorCode::NoSpaceToAddListElement);
    }
    *slot = CovSubscription{};
    slot->active = true;
    slot->subscriber = source;
    slot->process_id = pid;
    slot->object = oid;
    slot->by_property = by_property;
    slot->property = property;
    slot->has_increment = has_increment;
    slot->increment = increment;
    slot->lifetime_s = lifetime;
    slot->expires_ms = now_ms + lifetime * 1000;
    slot->initial = true;
    next_eval_ms_ = now_ms;  // the initial notification at the next service() pass
    return status_ok;
}

float Device::cov_value(const CovSubscription& s) noexcept {
    const Object o = find(s.object);
    return o.kind == Kind::Point ? present_value(o.index) : 0.0f;
}

void Device::service_cov(std::uint32_t now_ms) noexcept {
    for (CovSubscription& s : storage_.cov) {
        if (!s.active) {
            continue;
        }
        if (s.lifetime_s != 0 && rtos::reached(now_ms, s.expires_ms)) {
            s.active = false;
            continue;
        }
        const Object o = find(s.object);
        if (o.kind != Kind::Point) {
            s.active = false;
            continue;
        }
        const PointDef& d = tables_.points[o.index];
        const float v = present_value(o.index);
        const std::uint8_t flags = status_flags(o.index);
        bool due = s.initial || flags != s.last_flags;
        if (!due && !(s.by_property && s.property == PropertyId::StatusFlags)) {
            if (is_analog(d.type)) {
                const float increment = s.has_increment ? s.increment : state(o.index).cov_increment;
                due = std::fabs(v - s.last_value) >= increment && v != s.last_value;
            } else {
                due = v != s.last_value;
            }
        }
        if (due) {
            s.last_value = v;
            s.last_flags = flags;
            s.initial = false;
            send_cov(s, now_ms);
        }
    }
}

void Device::send_cov(CovSubscription& s, std::uint32_t now_ms) noexcept {
    const Object o = find(s.object);
    Writer w(tx_);
    encode_unconfirmed_header(w, UnconfirmedService::CovNotification);
    w.context_unsigned(0, s.process_id);
    w.context_object_id(1, id());
    w.context_object_id(2, s.object);
    w.context_unsigned(3, s.lifetime_s == 0 || rtos::reached(now_ms, s.expires_ms) ? 0
                                                                                    : (s.expires_ms - now_ms + 999) / 1000);
    w.opening(4);
    if (!(s.by_property && s.property == PropertyId::StatusFlags)) {
        w.context_enumerated(0, static_cast<std::uint32_t>(PropertyId::PresentValue));
        w.opening(2);
        encode_present_value(o.index, s.last_value, w);
        w.closing(2);
    }
    w.context_enumerated(0, static_cast<std::uint32_t>(PropertyId::StatusFlags));
    w.opening(2);
    w.bit_string(detail::bits(s.last_flags, 4));
    w.closing(2);
    w.closing(4);
    if (!w.overflow() && initiate(s.subscriber, w.data())) {
        ++stats_.cov_notifications;
    }
}

}  // namespace rtos::bacnet
