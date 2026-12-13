// SPDX-License-Identifier: EUPL-1.2
//
// The register-backed points of rtos::bacnet::Device (Analog/Binary/Multi-state
// Input/Output/Value, ANSI/ASHRAE 135-2020 Clauses 12.2-12.8, 12.18-12.20): the mapping of
// Present_Value to the register map, the priority array (19.2), out of service, reliability
// and the properties of the objects.
#include <algorithm>
#include <cmath>

#include "internal.hpp"
#include "rtos/bacnet/device.hpp"

namespace rtos::bacnet {

namespace {

using detail::bits;
using detail::timestamp;

constexpr Status denied = Status::error(ErrorClass::Property, ErrorCode::WriteAccessDenied);
constexpr Status out_of_range = Status::error(ErrorClass::Property, ErrorCode::ValueOutOfRange);
constexpr Status bad_type = Status::error(ErrorClass::Property, ErrorCode::InvalidDataType);

/// One application value, and nothing after it.
bool single(Reader& r, Value& v) noexcept { return r.application(v) && r.done(); }

}  // namespace

std::optional<std::int32_t> Device::read_raw(const RegisterRef& r) noexcept {
    if (r.address + r.words > registers_.size(r.table)) {
        return std::nullopt;
    }
    std::array<std::uint16_t, 2> w{};
    if (registers_.read(r.table, r.address, std::span(w).first(r.words)) != modbus::Exception::None) {
        return std::nullopt;
    }
    if (r.words == 1) {
        return r.is_signed ? std::int32_t{static_cast<std::int16_t>(w[0])} : std::int32_t{w[0]};
    }
    const std::uint32_t v = std::uint32_t{w[0]} << 16 | w[1];
    // an unsigned 32-bit value above INT32_MAX keeps its bits (to_engineering reinterprets)
    return static_cast<std::int32_t>(v);
}

float Device::to_engineering(const PointDef& d, std::int32_t raw) const noexcept {
    const float base = (d.value.words == 2 && !d.value.is_signed) ? static_cast<float>(static_cast<std::uint32_t>(raw))
                                                                  : static_cast<float>(raw);
    // A decimal grid (scale 0.1, 0.01 ...): divide by 10, 100 ... instead. 0.1f is not 0.1, and
    // 9 * 0.1f rounds to 0.90000004 - not the 0.9 a client wrote. The quotient is correctly
    // rounded: the float nearest to raw/10, which is the float of the decimal.
    if (std::fabs(d.scale) < 1.0f) {
        const float divisor = std::nearbyint(1.0f / d.scale);
        if (std::fabs(divisor * d.scale - 1.0f) < 1e-6f) {
            return base / divisor + d.offset;
        }
    }
    return base * d.scale + d.offset;
}

float Device::physical_value(std::size_t i) noexcept {
    const PointDef& d = tables_.points[i];
    const std::optional<std::int32_t> raw = read_raw(d.value);
    if (!raw) {
        return is_multistate(d.type) ? 1.0f : 0.0f;
    }
    if (is_analog(d.type)) {
        return to_engineering(d, *raw);
    }
    if (is_binary(d.type)) {
        return *raw != 0 ? 1.0f : 0.0f;
    }
    if (d.state_values.empty()) {
        return static_cast<float>(std::clamp<std::int32_t>(*raw + 1, 1, static_cast<std::int32_t>(d.states.size())));
    }
    for (std::size_t s = 0; s < d.state_values.size(); ++s) {
        if (d.state_values[s] == static_cast<std::uint16_t>(*raw)) {
            return static_cast<float>(s + 1);
        }
    }
    return 1.0f;  // Reliability reports MULTI_STATE_FAULT
}

std::optional<float> Device::arbitrated(std::size_t i, unsigned* level) const noexcept {
    const PointState& s = state(i);
    for (unsigned p = 0; p < 16; ++p) {
        if (!std::isnan(s.priority[p])) {
            if (level != nullptr) {
                *level = p + 1;
            }
            return s.priority[p];
        }
    }
    return std::nullopt;
}

float Device::present_value(std::size_t i) noexcept {
    contract_assert(i < tables_.points.size());
    const PointDef& d = tables_.points[i];
    const PointState& s = state(i);
    if (s.out_of_service) {
        if (is_commandable(d.type)) {
            return arbitrated(i).value_or(s.relinquish_default);
        }
        return s.oos_value;
    }
    return physical_value(i);
}

Reliability Device::reliability(std::size_t i) noexcept {
    const PointDef& d = tables_.points[i];
    const PointState& s = state(i);
    if (s.out_of_service) {
        return s.oos_reliability;  // decoupled from the physical point (12.2.14)
    }
    if (d.has_fault) {
        if (const auto f = read_raw(d.fault); f && *f != 0) {
            return d.fault_reliability;
        }
    }
    const std::optional<std::int32_t> raw = read_raw(d.value);
    if (!raw) {
        return Reliability::CommunicationFailure;
    }
    if (is_multistate(d.type)) {
        if (d.state_values.empty()) {
            if (*raw < 0 || static_cast<std::size_t>(*raw) >= d.states.size()) {
                return Reliability::MultiStateFault;
            }
        } else if (std::ranges::find(d.state_values, static_cast<std::uint16_t>(*raw)) == d.state_values.end()) {
            return Reliability::MultiStateFault;
        }
    }
    return Reliability::NoFaultDetected;
}

std::uint8_t Device::status_flags(std::size_t i) noexcept {
    const PointState& s = state(i);
    std::uint8_t f = 0;
    if (s.event.state != EventState::Normal) {
        f |= status_flag::in_alarm;
    }
    if (reliability(i) != Reliability::NoFaultDetected) {
        f |= status_flag::fault;
    }
    if (s.out_of_service) {
        f |= status_flag::out_of_service;
    }
    return f;
}

Status Device::write_physical(std::size_t i, float value) noexcept {
    const PointDef& d = tables_.points[i];
    if (d.value.table != modbus::Table::Holding) {
        return denied;
    }
    std::int64_t raw = 0;
    if (is_analog(d.type)) {
        if (!std::isfinite(value) || value < d.min_value || value > d.max_value) {
            return out_of_range;
        }
        raw = std::llround((value - d.offset) / d.scale);
    } else if (is_binary(d.type)) {
        raw = value != 0 ? 1 : 0;
    } else {
        const auto n = static_cast<std::size_t>(value);
        if (n < 1 || n > d.states.size()) {
            return out_of_range;
        }
        raw = d.state_values.empty() ? static_cast<std::int64_t>(n - 1) : d.state_values[n - 1];
    }
    const std::int64_t lo = d.value.is_signed ? (d.value.words == 2 ? INT32_MIN : INT16_MIN) : 0;
    const std::int64_t hi = d.value.is_signed ? (d.value.words == 2 ? INT32_MAX : INT16_MAX)
                                              : (d.value.words == 2 ? std::int64_t{UINT32_MAX} : UINT16_MAX);
    if (raw < lo || raw > hi) {
        return out_of_range;
    }
    const auto u = static_cast<std::uint32_t>(raw);
    std::array<std::uint16_t, 2> words{};
    if (d.value.words == 1) {
        words[0] = static_cast<std::uint16_t>(u);
    } else {
        words = {static_cast<std::uint16_t>(u >> 16), static_cast<std::uint16_t>(u)};
    }
    if (d.value.address + d.value.words > registers_.size(modbus::Table::Holding)) {
        return denied;
    }
    switch (registers_.write(d.value.address, std::span<const std::uint16_t>(words).first(d.value.words))) {
        case modbus::Exception::None: return status_ok;
        case modbus::Exception::IllegalDataAddress: return denied;  // e.g. a PLC program owns the output
        default: return out_of_range;
    }
}

Status Device::command(std::size_t i, std::optional<float> value, std::uint8_t priority) noexcept {
    contract_assert(priority >= 1 && priority <= 16);
    if (priority == 6) {
        return denied;  // reserved for minimum on/off (19.2.3)
    }
    PointState& s = state(i);
    const float before = s.priority[priority - 1];
    s.priority[priority - 1] = value.value_or(null_priority);
    if (s.out_of_service) {
        return status_ok;  // the physical output stays as it is (12.7.9)
    }
    const Status st = write_physical(i, arbitrated(i).value_or(s.relinquish_default));
    if (!st.ok) {
        s.priority[priority - 1] = before;
    }
    return st;
}

void Device::encode_present_value(std::size_t i, float v, Writer& w) const noexcept {
    const ObjectType t = tables_.points[i].type;
    if (is_analog(t)) {
        w.real(v);
    } else if (is_binary(t)) {
        w.enumerated(v != 0 ? 1 : 0);
    } else {
        w.unsigned_(static_cast<std::uint32_t>(v));
    }
}

Status Device::decode_present_value(std::size_t i, const Value& v, std::optional<float>& out) const noexcept {
    const PointDef& d = tables_.points[i];
    out.reset();
    if (v.tag == AppTag::Null) {
        return status_ok;
    }
    if (is_analog(d.type)) {
        if (v.tag != AppTag::Real) {
            return bad_type;
        }
        if (!std::isfinite(v.real)) {
            return out_of_range;
        }
        out = v.real;
    } else if (is_binary(d.type)) {
        if (v.tag != AppTag::Enumerated) {
            return bad_type;
        }
        if (v.unsigned_value > 1) {
            return out_of_range;
        }
        out = static_cast<float>(v.unsigned_value);
    } else {
        if (v.tag != AppTag::Unsigned) {
            return bad_type;
        }
        if (v.unsigned_value < 1 || v.unsigned_value > d.states.size()) {
            return out_of_range;
        }
        out = static_cast<float>(v.unsigned_value);
    }
    return status_ok;
}

// ---- properties -------------------------------------------------------------------------------------

Status Device::read_point(std::size_t i, PropertyId p, std::uint32_t index, Writer& w) noexcept {
    const PointDef& d = tables_.points[i];
    PointState& s = state(i);
    const EventRuntime& e = s.event;
    switch (p) {
        case PropertyId::PresentValue: encode_present_value(i, present_value(i), w); return status_ok;
        case PropertyId::Description: w.character_string(d.description); return status_ok;
        case PropertyId::StatusFlags: w.bit_string(bits(status_flags(i), 4)); return status_ok;
        case PropertyId::EventState: w.enumerated(static_cast<std::uint32_t>(e.state)); return status_ok;
        case PropertyId::Reliability: w.enumerated(static_cast<std::uint32_t>(reliability(i))); return status_ok;
        case PropertyId::OutOfService: w.boolean(s.out_of_service); return status_ok;
        case PropertyId::Units: w.enumerated(static_cast<std::uint32_t>(d.units)); return status_ok;
        case PropertyId::MinPresValue: w.real(d.min_value); return status_ok;
        case PropertyId::MaxPresValue: w.real(d.max_value); return status_ok;
        case PropertyId::Resolution: w.real(std::fabs(d.scale)); return status_ok;
        case PropertyId::CovIncrement: w.real(s.cov_increment); return status_ok;
        case PropertyId::Polarity: w.enumerated(static_cast<std::uint32_t>(Polarity::Normal)); return status_ok;
        case PropertyId::InactiveText: w.character_string(d.inactive_text); return status_ok;
        case PropertyId::ActiveText: w.character_string(d.active_text); return status_ok;
        case PropertyId::NumberOfStates: w.unsigned_(number_of_states(d)); return status_ok;
        case PropertyId::StateText:
            if (index == 0) {
                w.unsigned_(d.states.size());
            } else if (index == array_all) {
                for (const std::string_view t : d.states) {
                    w.character_string(t);
                }
            } else if (index <= d.states.size()) {
                w.character_string(d.states[index - 1]);
            } else {
                return Status::error(ErrorClass::Property, ErrorCode::InvalidArrayIndex);
            }
            return status_ok;
        case PropertyId::PriorityArray: {
            const auto element = [&](std::size_t k) {
                if (std::isnan(s.priority[k])) {
                    w.null();
                } else {
                    encode_present_value(i, s.priority[k], w);
                }
            };
            if (index == 0) {
                w.unsigned_(16);
            } else if (index == array_all) {
                for (std::size_t k = 0; k < 16; ++k) {
                    element(k);
                }
            } else if (index <= 16) {
                element(index - 1);
            } else {
                return Status::error(ErrorClass::Property, ErrorCode::InvalidArrayIndex);
            }
            return status_ok;
        }
        case PropertyId::RelinquishDefault: encode_present_value(i, s.relinquish_default, w); return status_ok;
        case PropertyId::CurrentCommandPriority: {
            unsigned level = 0;
            if (arbitrated(i, &level)) {
                w.unsigned_(level);
            } else {
                w.null();
            }
            return status_ok;
        }
        // intrinsic reporting (13.3)
        case PropertyId::TimeDelay: w.unsigned_(e.time_delay_s); return status_ok;
        case PropertyId::NotificationClass: w.unsigned_(e.notification_class); return status_ok;
        case PropertyId::HighLimit: w.real(e.high_limit); return status_ok;
        case PropertyId::LowLimit: w.real(e.low_limit); return status_ok;
        case PropertyId::Deadband: w.real(e.deadband); return status_ok;
        case PropertyId::LimitEnable: w.bit_string(bits(e.limit_enable, 2)); return status_ok;
        case PropertyId::EventEnable: w.bit_string(bits(e.event_enable, 3)); return status_ok;
        case PropertyId::AckedTransitions: w.bit_string(bits(e.acked, 3)); return status_ok;
        case PropertyId::NotifyType: w.enumerated(static_cast<std::uint32_t>(e.notify_type)); return status_ok;
        case PropertyId::EventDetectionEnable: w.boolean(e.detection_enable); return status_ok;
        case PropertyId::EventTimeStamps:
            if (index == 0) {
                w.unsigned_(3);
            } else if (index == array_all) {
                for (const DateTime& t : e.stamps) {
                    timestamp(w, t);
                }
            } else if (index <= 3) {
                timestamp(w, e.stamps[index - 1]);
            } else {
                return Status::error(ErrorClass::Property, ErrorCode::InvalidArrayIndex);
            }
            return status_ok;
        case PropertyId::AlarmValue: w.enumerated(e.alarm_values != 0 ? 1 : 0); return status_ok;
        case PropertyId::AlarmValues:
            for (unsigned n = 0; n < 32; ++n) {
                if ((e.alarm_values >> n) & 1u) {
                    w.unsigned_(n + 1);
                }
            }
            return status_ok;
        default: return Status::error(ErrorClass::Property, ErrorCode::UnknownProperty);
    }
}

Status Device::write_point(std::size_t i, PropertyId p, std::uint32_t index, Reader& r, std::uint8_t priority) noexcept {
    const PointDef& d = tables_.points[i];
    PointState& s = state(i);
    EventRuntime& e = s.event;
    Value v;
    // AlarmValues is a list (any number of values); every other property is a single value
    if (p == PropertyId::AlarmValues) {
        std::uint32_t mask = 0;
        while (!r.done()) {
            if (!r.application(v) || v.tag != AppTag::Unsigned) {
                return bad_type;
            }
            if (v.unsigned_value < 1 || v.unsigned_value > d.states.size()) {
                return out_of_range;
            }
            mask |= 1u << (v.unsigned_value - 1);
        }
        e.alarm_values = mask;
        return status_ok;
    }
    if (!single(r, v)) {
        return bad_type;
    }
    const auto real = [&](float& out, bool non_negative) -> Status {
        if (v.tag != AppTag::Real) {
            return bad_type;
        }
        if (!std::isfinite(v.real) || (non_negative && v.real < 0)) {
            return out_of_range;
        }
        out = v.real;
        return status_ok;
    };
    switch (p) {
        case PropertyId::PresentValue: {
            if (index != array_all) {
                return denied;
            }
            std::optional<float> value;
            if (const Status st = decode_present_value(i, v, value); !st.ok) {
                return st;
            }
            if (is_commandable(d.type)) {
                return command(i, value, priority);
            }
            if (!value) {
                return bad_type;  // NULL relinquishes only a commandable value
            }
            if (s.out_of_service) {
                s.oos_value = *value;
                return status_ok;
            }
            return is_input(d.type) ? denied : write_physical(i, *value);
        }
        case PropertyId::OutOfService: {
            if (v.tag != AppTag::Boolean) {
                return bad_type;
            }
            const bool was = s.out_of_service;
            if (v.boolean && !was) {
                s.oos_value = physical_value(i);  // starts from the last physical value
            }
            s.out_of_service = v.boolean;
            if (was && !v.boolean && is_commandable(d.type) && arbitrated(i)) {
                (void)write_physical(i, *arbitrated(i));  // the output follows the commands again
            }
            return status_ok;
        }
        case PropertyId::Reliability:
            if (!s.out_of_service) {
                return denied;
            }
            if (v.tag != AppTag::Enumerated) {
                return bad_type;
            }
            s.oos_reliability = static_cast<Reliability>(v.unsigned_value);
            return status_ok;
        case PropertyId::CovIncrement: return real(s.cov_increment, true);
        case PropertyId::RelinquishDefault: {
            std::optional<float> value;
            if (const Status st = decode_present_value(i, v, value); !st.ok) {
                return st;
            }
            if (!value) {
                return bad_type;
            }
            s.relinquish_default = *value;
            if (!s.out_of_service && !arbitrated(i)) {
                return write_physical(i, *value);
            }
            return status_ok;
        }
        case PropertyId::HighLimit: return real(e.high_limit, false);
        case PropertyId::LowLimit: return real(e.low_limit, false);
        case PropertyId::Deadband: return real(e.deadband, true);
        case PropertyId::LimitEnable:
            if (v.tag != AppTag::BitString) {
                return bad_type;
            }
            e.limit_enable = static_cast<std::uint8_t>(v.bit_string.bits & 0x3);
            return status_ok;
        case PropertyId::EventEnable:
            if (v.tag != AppTag::BitString) {
                return bad_type;
            }
            e.event_enable = static_cast<std::uint8_t>(v.bit_string.bits & transition::all);
            return status_ok;
        case PropertyId::NotifyType:
            if (v.tag != AppTag::Enumerated) {
                return bad_type;
            }
            if (v.unsigned_value > 1) {
                return out_of_range;
            }
            e.notify_type = static_cast<NotifyType>(v.unsigned_value);
            return status_ok;
        case PropertyId::TimeDelay:
            if (v.tag != AppTag::Unsigned) {
                return bad_type;
            }
            if (v.unsigned_value > 0xFFFF) {
                return out_of_range;
            }
            e.time_delay_s = static_cast<std::uint16_t>(v.unsigned_value);
            return status_ok;
        case PropertyId::NotificationClass:
            if (v.tag != AppTag::Unsigned) {
                return bad_type;
            }
            e.notification_class = v.unsigned_value;
            return status_ok;
        case PropertyId::EventDetectionEnable:
            if (v.tag != AppTag::Boolean) {
                return bad_type;
            }
            e.detection_enable = v.boolean;
            if (!v.boolean) {
                e.state = EventState::Normal;  // 13.2.2.1.1: detection off -> NORMAL, all acknowledged
                e.acked = transition::all;
            }
            return status_ok;
        case PropertyId::AlarmValue:
            if (v.tag != AppTag::Enumerated) {
                return bad_type;
            }
            if (v.unsigned_value > 1) {
                return out_of_range;
            }
            e.alarm_values = v.unsigned_value;
            return status_ok;
        default: return denied;
    }
}

}  // namespace rtos::bacnet
