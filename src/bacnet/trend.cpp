// SPDX-License-Identifier: EUPL-1.2
//
// Trend Log objects of rtos::bacnet::Device (ANSI/ASHRAE 135-2020 12.25) and ReadRange (15.8).
//
//   * polled logging (Logging_Type POLLED) of a point's Present_Value every Log_Interval, into a
//     ring buffer of Buffer_Size records (Stop_When_Full: stop instead of overwrite)
//   * log-status records: log-disabled when Enable changes, buffer-purged after Record_Count := 0,
//     log-interrupted when the clock was lost (no records are taken without a wall clock)
//   * Total_Record_Count is the sequence number of the newest record (1, 2, ... wrapping to 1)
//   * ReadRange by position, by sequence number and by time, or the whole buffer; as many records
//     as fit into the response, MORE_ITEMS flags the rest
#include <algorithm>

#include "internal.hpp"
#include "rtos/bacnet/device.hpp"
#include "rtos/time.hpp"

namespace rtos::bacnet {

namespace {

constexpr Status reject_tag = Status::rejected(RejectReason::InvalidTag);
constexpr Status denied = Status::error(ErrorClass::Property, ErrorCode::WriteAccessDenied);
constexpr Status bad_type = Status::error(ErrorClass::Property, ErrorCode::InvalidDataType);
constexpr Status out_of_range = Status::error(ErrorClass::Property, ErrorCode::ValueOutOfRange);

namespace log_status {
constexpr std::uint8_t disabled = 1u << 0, purged = 1u << 1, interrupted = 1u << 2;
}

namespace datum {
constexpr std::uint8_t status = 0, real = 2, enumerated = 3, unsigned_value = 4;
}

}  // namespace

std::span<LogRecord> Device::buffer(std::size_t t) noexcept {
    std::size_t offset = 0;
    for (std::size_t k = 0; k < t; ++k) {
        offset += tables_.trend_logs[k].records;
    }
    return storage_.records.subspan(offset, tables_.trend_logs[t].records);
}

const LogRecord& Device::record(std::size_t t, std::uint32_t position) noexcept {
    const TrendState& s = storage_.trends[t];
    const std::span<LogRecord> b = buffer(t);
    contract_assert(position >= 1 && position <= s.count);
    // the oldest record sits `count` places behind the write position
    const std::size_t oldest = (s.head + b.size() - s.count) % b.size();
    return b[(oldest + position - 1) % b.size()];
}

void Device::log(std::size_t t, const LogRecord& r) noexcept {
    TrendState& s = storage_.trends[t];
    const std::span<LogRecord> b = buffer(t);
    if (b.empty() || (s.stop_when_full && s.count == b.size())) {
        return;
    }
    b[s.head] = r;
    s.head = static_cast<std::uint32_t>((s.head + 1) % b.size());
    s.count = std::min<std::uint32_t>(s.count + 1, static_cast<std::uint32_t>(b.size()));
    s.total = s.total == 0xFFFF'FFFFu ? 1 : s.total + 1;  // 12.25.17: wraps to 1
}

void Device::log_status(std::size_t t, std::uint8_t bits) noexcept {
    const std::uint64_t utc = utc_ms();
    if (utc == 0) {
        return;  // a record needs a time stamp
    }
    LogRecord r;
    r.unix_s = static_cast<std::uint32_t>(utc / 1000);
    r.hundredths = static_cast<std::uint8_t>(utc % 1000 / 10);
    r.datum = datum::status;
    r.flags = bits;
    log(t, r);
}

void Device::service_trends(std::uint32_t now_ms) noexcept {
    const std::uint64_t utc = utc_ms();
    for (std::size_t t = 0; t < tables_.trend_logs.size(); ++t) {
        TrendState& s = storage_.trends[t];
        if (!s.enable || !rtos::reached(now_ms, s.next_ms)) {
            continue;
        }
        s.next_ms = now_ms + std::max<std::uint32_t>(s.interval_cs * 10, 100);
        if (utc == 0) {
            s.clock_was_valid = false;
            continue;
        }
        if (!s.clock_was_valid && s.total != 0) {
            log_status(t, log_status::interrupted);
        }
        s.clock_was_valid = true;
        const Object o = find(tables_.trend_logs[t].monitored);
        if (o.kind != Kind::Point) {
            continue;
        }
        const ObjectType type = tables_.points[o.index].type;
        LogRecord r;
        r.unix_s = static_cast<std::uint32_t>(utc / 1000);
        r.hundredths = static_cast<std::uint8_t>(utc % 1000 / 10);
        r.value = present_value(o.index);
        r.datum = is_analog(type) ? datum::real : is_binary(type) ? datum::enumerated : datum::unsigned_value;
        r.flags = status_flags(o.index);
        r.has_flags = 1;
        log(t, r);
    }
}

void Device::encode_record(const LogRecord& r, Writer& w) const noexcept {
    // BACnetLogRecord: timestamp [0] BACnetDateTime, logDatum [1] CHOICE, statusFlags [2] OPTIONAL
    w.opening(0);
    w.date_time(local_time_of(std::uint64_t{r.unix_s} * 1000 + r.hundredths * 10u));
    w.closing(0);
    w.opening(1);
    switch (r.datum) {
        case datum::status: w.context_bit_string(0, detail::bits(r.flags, 3)); break;
        case datum::real: w.context_real(2, r.value); break;
        case datum::enumerated: w.context_enumerated(3, static_cast<std::uint32_t>(r.value)); break;
        default: w.context_unsigned(4, static_cast<std::uint32_t>(r.value)); break;
    }
    w.closing(1);
    if (r.has_flags != 0) {
        w.context_bit_string(2, detail::bits(r.flags, 4));
    }
}

// ---- properties ---------------------------------------------------------------------------------------

Status Device::read_trend_log(std::size_t i, PropertyId p, std::uint32_t, Writer& w) noexcept {
    const TrendLogDef& d = tables_.trend_logs[i];
    const TrendState& s = storage_.trends[i];
    switch (p) {
        case PropertyId::Description: w.character_string(d.description); return status_ok;
        case PropertyId::Enable: w.boolean(s.enable); return status_ok;
        case PropertyId::StopWhenFull: w.boolean(s.stop_when_full); return status_ok;
        case PropertyId::BufferSize: w.unsigned_(d.records); return status_ok;
        case PropertyId::LogBuffer:
            return Status::error(ErrorClass::Property, ErrorCode::ReadAccessDenied);  // ReadRange only (12.25.14)
        case PropertyId::RecordCount: w.unsigned_(s.count); return status_ok;
        case PropertyId::TotalRecordCount: w.unsigned_(s.total); return status_ok;
        case PropertyId::EventState: w.enumerated(static_cast<std::uint32_t>(EventState::Normal)); return status_ok;
        case PropertyId::LoggingType: w.enumerated(static_cast<std::uint32_t>(LoggingType::Polled)); return status_ok;
        case PropertyId::StatusFlags: w.bit_string(detail::bits(0, 4)); return status_ok;
        case PropertyId::LogInterval: w.unsigned_(s.interval_cs); return status_ok;
        case PropertyId::LogDeviceObjectProperty:
            // BACnetDeviceObjectPropertyReference: objectIdentifier [0], propertyIdentifier [1]
            w.context_object_id(0, d.monitored);
            w.context_enumerated(1, static_cast<std::uint32_t>(PropertyId::PresentValue));
            return status_ok;
        default: return Status::error(ErrorClass::Property, ErrorCode::UnknownProperty);
    }
}

Status Device::write_trend_log(std::size_t i, PropertyId p, Reader& r) noexcept {
    TrendState& s = storage_.trends[i];
    Value v;
    if (!r.application(v) || !r.done()) {
        return bad_type;
    }
    switch (p) {
        case PropertyId::Enable:
            if (v.tag != AppTag::Boolean) {
                return bad_type;
            }
            if (v.boolean != s.enable) {
                if (!v.boolean) {
                    log_status(i, log_status::disabled);
                }
                s.enable = v.boolean;
                if (v.boolean) {
                    log_status(i, 0);  // log-disabled FALSE: logging resumes
                    s.next_ms = now_ms_;
                }
            }
            return status_ok;
        case PropertyId::StopWhenFull:
            if (v.tag != AppTag::Boolean) {
                return bad_type;
            }
            s.stop_when_full = v.boolean;
            return status_ok;
        case PropertyId::LogInterval:
            if (v.tag != AppTag::Unsigned) {
                return bad_type;
            }
            if (v.unsigned_value < 10) {
                return out_of_range;  // at least 0.1 s
            }
            s.interval_cs = v.unsigned_value;
            s.next_ms = now_ms_;
            return status_ok;
        case PropertyId::RecordCount:
            if (v.tag != AppTag::Unsigned) {
                return bad_type;
            }
            if (v.unsigned_value != 0) {
                return out_of_range;  // only 0 (purge) may be written (12.25.16)
            }
            s.count = 0;
            s.head = 0;
            log_status(i, log_status::purged);
            return status_ok;
        default: return denied;
    }
}

// ---- ReadRange (15.8) -----------------------------------------------------------------------------------

Status Device::service_read_range(Reader& r, Writer& w) noexcept {
    ObjectId oid;
    std::uint32_t prop = 0, index = array_all;
    if (!r.context_object_id(0, oid) || !r.context_enumerated(1, prop) ||
        (r.next_is_context(2) && !r.context_unsigned(2, index))) {
        return reject_tag;
    }
    enum class Range { All, Position, Sequence, Time } range = Range::All;
    std::uint32_t reference = 0;
    std::int32_t count = 0;
    DateTime ref_time;
    if (r.next_is_opening(3)) {
        range = Range::Position;
        if (!r.opening(3)) {
            return reject_tag;
        }
        Value ref, n;
        if (!r.application(ref) || ref.tag != AppTag::Unsigned || !r.application(n) || n.tag != AppTag::Signed ||
            !r.closing(3)) {
            return reject_tag;
        }
        reference = ref.unsigned_value;
        count = n.signed_value;
    } else if (r.next_is_opening(6)) {
        range = Range::Sequence;
        if (!r.opening(6)) {
            return reject_tag;
        }
        Value ref, n;
        if (!r.application(ref) || ref.tag != AppTag::Unsigned || !r.application(n) || n.tag != AppTag::Signed ||
            !r.closing(6)) {
            return reject_tag;
        }
        reference = ref.unsigned_value;
        count = n.signed_value;
    } else if (r.next_is_opening(7)) {
        range = Range::Time;
        if (!r.opening(7)) {
            return reject_tag;
        }
        Value d, t, n;
        if (!r.application(d) || d.tag != AppTag::Date || !r.application(t) || t.tag != AppTag::Time ||
            !r.application(n) || n.tag != AppTag::Signed || !r.closing(7)) {
            return reject_tag;
        }
        ref_time = {d.date, t.time};
        count = n.signed_value;
    }
    if (!r.done()) {
        return r.failed() ? reject_tag : Status::rejected(RejectReason::TooManyArguments);
    }
    const Object o = find(oid);
    if (o.kind == Kind::None) {
        return Status::error(ErrorClass::Object, ErrorCode::UnknownObject);
    }
    const auto p = static_cast<PropertyId>(prop);
    if (!has_property(o, p)) {
        return Status::error(ErrorClass::Property, ErrorCode::UnknownProperty);
    }
    if (o.kind != Kind::TrendLog || p != PropertyId::LogBuffer) {
        return Status::error(ErrorClass::Services, ErrorCode::PropertyIsNotAList);
    }
    if (index != array_all) {
        return Status::error(ErrorClass::Property, ErrorCode::PropertyIsNotAnArray);
    }
    if (range != Range::All && count == 0) {
        return Status::rejected(RejectReason::ParameterOutOfRange);  // 15.8.1.1.4.1.2
    }
    const std::size_t t = o.index;
    const TrendState& s = storage_.trends[t];
    const std::uint32_t n = s.count;
    const std::uint32_t first_seq = s.total - n + 1;  // the oldest record's sequence number (wrap-around)

    // the requested positions [lo, hi] (1-based, inclusive) in the buffer; empty if lo > hi
    std::int64_t lo = 1, hi = n;
    const auto window = [&](std::int64_t ref) {
        if (count > 0) {
            lo = ref;
            hi = ref + count - 1;
        } else {
            lo = ref + count + 1;
            hi = ref;
        }
    };
    switch (range) {
        case Range::All: break;
        case Range::Position:
            window(reference);
            if (reference < 1 || reference > n) {
                lo = 1;
                hi = 0;
            }
            break;
        case Range::Sequence: {
            const std::uint32_t offset = reference - first_seq;  // position - 1, wrap-around safe
            if (n == 0 || offset >= n) {
                lo = 1;
                hi = 0;
            } else {
                window(std::int64_t{offset} + 1);
            }
            break;
        }
        case Range::Time: {
            const std::int64_t ref_ms = to_unix_ms(ref_time) - local_offset_ms(utc_ms());
            const auto ms_of = [&](std::uint32_t pos) {
                const LogRecord& rec = record(t, pos);
                return std::int64_t{rec.unix_s} * 1000 + rec.hundredths * 10;
            };
            if (count > 0) {
                std::uint32_t pos = 1;  // the first record newer than the reference time
                while (pos <= n && ms_of(pos) <= ref_ms) {
                    ++pos;
                }
                lo = pos;
                hi = std::int64_t{pos} + count - 1;
            } else {
                std::int64_t pos = n;  // the last record older than the reference time
                while (pos >= 1 && ms_of(static_cast<std::uint32_t>(pos)) >= ref_ms) {
                    --pos;
                }
                hi = pos;
                lo = pos + count + 1;
            }
            break;
        }
    }
    lo = std::max<std::int64_t>(lo, 1);
    hi = std::min<std::int64_t>(hi, n);

    // how many records fit: the head (flags <= 4, count <= 6 octets), the item list's tags and
    // the first sequence number (<= 6 octets) stay free
    w.context_object_id(0, oid);
    w.context_enumerated(1, prop);
    const std::size_t reserve = 4 + 6 + 2 + 6;
    std::size_t room = w.remaining() > reserve ? w.remaining() - reserve : 0;
    std::uint32_t items = 0;
    for (std::int64_t pos = lo; pos <= hi; ++pos) {
        std::array<std::byte, 48> scratch [[indeterminate]];
        Writer m(scratch);
        encode_record(record(t, static_cast<std::uint32_t>(pos)), m);
        if (m.size() > room) {
            break;
        }
        room -= m.size();
        ++items;
    }
    const bool more = lo + items - 1 < hi;
    // result flags: FIRST_ITEM, LAST_ITEM, MORE_ITEMS
    std::uint8_t result = 0;
    if (items > 0 && lo == 1) {
        result |= 1u << 0;
    }
    if (items > 0 && lo + items - 1 == n) {
        result |= 1u << 1;
    }
    if (more) {
        result |= 1u << 2;
    }
    w.context_bit_string(3, detail::bits(result, 3));
    w.context_unsigned(4, items);
    w.opening(5);
    for (std::uint32_t k = 0; k < items; ++k) {
        encode_record(record(t, static_cast<std::uint32_t>(lo + k)), w);
    }
    w.closing(5);
    if ((range == Range::Sequence || range == Range::Time) && items > 0) {
        w.context_unsigned(6, first_seq + static_cast<std::uint32_t>(lo) - 1);
    }
    return status_ok;
}

}  // namespace rtos::bacnet
