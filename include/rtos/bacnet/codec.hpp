// SPDX-License-Identifier: EUPL-1.2
//
// BACnet tag encoding (ANSI/ASHRAE 135-2020 Clause 20.2): application tags, context tags,
// opening/closing tags and the primitive values.
//
//   Writer  appends into a caller's buffer; an encoding that does not fit sets overflow()
//           and writes nothing more (the caller answers Abort buffer-overflow or
//           segmentation-not-supported). Never writes outside the buffer.
//   Reader  walks a received APDU; every read checks the remaining length, a malformed
//           encoding sets failed() and every later read fails (the caller answers Reject).
//
// Integers use the shortest encoding (20.2.4: no leading 0x00 octets for Unsigned, minimal
// two's complement for Signed). Character strings are written as UTF-8 (character set 0);
// the reader accepts UTF-8 only (ANSI X3.4 is its subset) and reports others.
#pragma once

#include <algorithm>
#include <bit>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/bacnet/types.hpp"

namespace rtos::bacnet {

/// Application tag numbers (20.2.1.4).
enum class AppTag : std::uint8_t {
    Null = 0,
    Boolean = 1,
    Unsigned = 2,
    Signed = 3,
    Real = 4,
    Double = 5,
    OctetString = 6,
    CharacterString = 7,
    BitString = 8,
    Enumerated = 9,
    Date = 10,
    Time = 11,
    ObjectId = 12,
};

/// A bit string of up to 64 bits; bit 0 is the first (leftmost) bit on the wire.
struct BitString {
    std::uint64_t bits = 0;
    std::uint8_t count = 0;

    [[nodiscard]] constexpr bool test(unsigned i) const noexcept { return i < count && ((bits >> i) & 1u) != 0; }
    constexpr void set(unsigned i, bool v = true) noexcept {
        if (i >= 64) {
            return;
        }
        if (v) {
            bits |= std::uint64_t{1} << i;
        } else {
            bits &= ~(std::uint64_t{1} << i);
        }
        count = static_cast<std::uint8_t>(std::max<unsigned>(count, i + 1));
    }
    friend constexpr bool operator==(BitString, BitString) noexcept = default;
};

/// A decoded application-tagged value. Strings and octet strings point into the received buffer.
struct Value {
    AppTag tag = AppTag::Null;
    bool boolean = false;
    std::uint32_t unsigned_value = 0;  ///< Unsigned, Enumerated
    std::int32_t signed_value = 0;
    float real = 0;
    double double_value = 0;
    ObjectId object_id{};
    Date date{};
    Time time{};
    BitString bit_string{};
    std::span<const std::byte> octets{};  ///< OctetString; CharacterString without the character set
    std::uint8_t charset = 0;

    [[nodiscard]] std::string_view text() const noexcept {
        return {reinterpret_cast<const char*>(octets.data()), octets.size()};
    }
};

/// A tag header (20.2.1).
struct Tag {
    std::uint8_t number = 0;
    bool context = false;
    bool opening = false;
    bool closing = false;
    std::uint32_t length = 0;  ///< content octets; for an application Boolean the value itself
    std::size_t header = 0;    ///< octets of the tag header
};

class Writer {
public:
    explicit Writer(std::span<std::byte> buffer) noexcept : buf_(buffer) {}

    [[nodiscard]] std::size_t size() const noexcept { return pos_; }
    [[nodiscard]] bool overflow() const noexcept { return overflow_; }
    [[nodiscard]] std::span<const std::byte> data() const noexcept { return buf_.first(pos_); }
    [[nodiscard]] std::size_t remaining() const noexcept { return buf_.size() - pos_; }
    /// Cut the output back to `size` (e.g. a property whose encoding failed): clears overflow.
    void rewind(std::size_t size) noexcept {
        contract_assert(size <= pos_);
        pos_ = size;
        overflow_ = false;
    }
    /// Limit the usable buffer (the peer's max APDU).
    void limit(std::size_t size) noexcept { buf_ = buf_.first(std::min(size, buf_.size())); }

    void u8(std::uint8_t v) noexcept {
        if (std::byte* p = reserve(1)) {
            *p = static_cast<std::byte>(v);
        }
    }
    void bytes(std::span<const std::byte> v) noexcept {
        if (std::byte* p = reserve(v.size()); p != nullptr && !v.empty()) {
            std::memcpy(p, v.data(), v.size());
        }
    }
    void be16(std::uint16_t v) noexcept {
        u8(static_cast<std::uint8_t>(v >> 8));
        u8(static_cast<std::uint8_t>(v));
    }
    void be32(std::uint32_t v) noexcept {
        be16(static_cast<std::uint16_t>(v >> 16));
        be16(static_cast<std::uint16_t>(v));
    }

    // ---- tags --------------------------------------------------------------------------
    void tag(std::uint8_t number, bool context, std::uint32_t length) noexcept {
        const std::uint8_t cls = context ? 0x08 : 0x00;
        const std::uint8_t lvt = length < 5 ? static_cast<std::uint8_t>(length) : 5;
        if (number <= 14) {
            u8(static_cast<std::uint8_t>(number << 4 | cls | lvt));
        } else {
            u8(static_cast<std::uint8_t>(0xF0 | cls | lvt));
            u8(number);
        }
        if (length >= 5) {
            if (length <= 253) {
                u8(static_cast<std::uint8_t>(length));
            } else if (length <= 0xFFFF) {
                u8(254);
                be16(static_cast<std::uint16_t>(length));
            } else {
                u8(255);
                be32(length);
            }
        }
    }
    void opening(std::uint8_t number) noexcept { tag_lvt(number, 6); }
    void closing(std::uint8_t number) noexcept { tag_lvt(number, 7); }

    // ---- application-tagged values -----------------------------------------------------------
    void null() noexcept { tag(0, false, 0); }
    void boolean(bool v) noexcept { tag(1, false, v ? 1 : 0); }
    void unsigned_(std::uint64_t v) noexcept { unsigned_body(2, false, v); }
    void signed_(std::int32_t v) noexcept { signed_body(3, false, v); }
    void real(float v) noexcept {
        tag(4, false, 4);
        be32(std::bit_cast<std::uint32_t>(v));
    }
    void double_(double v) noexcept {
        tag(5, false, 8);
        const auto b = std::bit_cast<std::uint64_t>(v);
        be32(static_cast<std::uint32_t>(b >> 32));
        be32(static_cast<std::uint32_t>(b));
    }
    void octet_string(std::span<const std::byte> v) noexcept {
        tag(6, false, static_cast<std::uint32_t>(v.size()));
        bytes(v);
    }
    void character_string(std::string_view v) noexcept { string_body(7, false, v); }
    void bit_string(BitString v) noexcept { bits_body(8, false, v); }
    void enumerated(std::uint32_t v) noexcept { unsigned_body(9, false, v); }
    void date(Date d) noexcept {
        tag(10, false, 4);
        date_body(d);
    }
    void time(Time t) noexcept {
        tag(11, false, 4);
        time_body(t);
    }
    void object_id(ObjectId id) noexcept {
        tag(12, false, 4);
        be32(id.encoded());
    }
    void date_time(const DateTime& t) noexcept {
        date(t.date);
        time(t.time);
    }

    // ---- context-tagged values ------------------------------------------------------------------
    void context_boolean(std::uint8_t n, bool v) noexcept {
        tag(n, true, 1);
        u8(v ? 1 : 0);
    }
    void context_unsigned(std::uint8_t n, std::uint64_t v) noexcept { unsigned_body(n, true, v); }
    void context_signed(std::uint8_t n, std::int32_t v) noexcept { signed_body(n, true, v); }
    void context_enumerated(std::uint8_t n, std::uint32_t v) noexcept { unsigned_body(n, true, v); }
    void context_real(std::uint8_t n, float v) noexcept {
        tag(n, true, 4);
        be32(std::bit_cast<std::uint32_t>(v));
    }
    void context_object_id(std::uint8_t n, ObjectId id) noexcept {
        tag(n, true, 4);
        be32(id.encoded());
    }
    void context_bit_string(std::uint8_t n, BitString v) noexcept { bits_body(n, true, v); }
    void context_character_string(std::uint8_t n, std::string_view v) noexcept { string_body(n, true, v); }
    void context_octet_string(std::uint8_t n, std::span<const std::byte> v) noexcept {
        tag(n, true, static_cast<std::uint32_t>(v.size()));
        bytes(v);
    }
    void context_date(std::uint8_t n, Date d) noexcept {
        tag(n, true, 4);
        date_body(d);
    }
    void context_time(std::uint8_t n, Time t) noexcept {
        tag(n, true, 4);
        time_body(t);
    }
    /// BACnetTimeStamp as the dateTime choice ([2]) inside context tag `n`.
    void context_timestamp(std::uint8_t n, const DateTime& t) noexcept {
        opening(n);
        opening(2);
        date_time(t);
        closing(2);
        closing(n);
    }

    /// Octets of the shortest Unsigned encoding of `v` (1..8).
    [[nodiscard]] static constexpr std::uint32_t unsigned_length(std::uint64_t v) noexcept {
        std::uint32_t n = 1;
        while (n < 8 && (v >> (8 * n)) != 0) {
            ++n;
        }
        return n;
    }

private:
    std::byte* reserve(std::size_t n) noexcept {
        if (overflow_ || n > buf_.size() - pos_) {
            overflow_ = true;
            return nullptr;
        }
        std::byte* p = buf_.data() + pos_;
        pos_ += n;
        return p;
    }
    void tag_lvt(std::uint8_t number, std::uint8_t lvt) noexcept {
        if (number <= 14) {
            u8(static_cast<std::uint8_t>(number << 4 | 0x08 | lvt));
        } else {
            u8(static_cast<std::uint8_t>(0xF8 | lvt));
            u8(number);
        }
    }
    void unsigned_body(std::uint8_t n, bool context, std::uint64_t v) noexcept {
        const std::uint32_t len = unsigned_length(v);
        tag(n, context, len);
        for (std::uint32_t i = len; i-- > 0;) {
            u8(static_cast<std::uint8_t>(v >> (8 * i)));
        }
    }
    void signed_body(std::uint8_t n, bool context, std::int32_t v) noexcept {
        std::uint32_t len = 4;
        while (len > 1) {
            const std::int32_t shift = static_cast<std::int32_t>(8 * (len - 1));
            const std::int32_t top = v >> (shift - 1);  // the dropped octet plus the next sign bit
            if (top != 0 && top != -1) {
                break;
            }
            --len;
        }
        tag(n, context, len);
        const auto u = static_cast<std::uint32_t>(v);
        for (std::uint32_t i = len; i-- > 0;) {
            u8(static_cast<std::uint8_t>(u >> (8 * i)));
        }
    }
    void string_body(std::uint8_t n, bool context, std::string_view v) noexcept {
        tag(n, context, static_cast<std::uint32_t>(v.size() + 1));
        u8(0);  // ISO 10646 (UTF-8)
        bytes(std::as_bytes(std::span(v.data(), v.size())));
    }
    void bits_body(std::uint8_t n, bool context, BitString v) noexcept {
        const unsigned octets = (v.count + 7u) / 8u;
        tag(n, context, octets + 1);
        u8(static_cast<std::uint8_t>(octets * 8 - v.count));
        for (unsigned o = 0; o < octets; ++o) {
            std::uint8_t b = 0;
            for (unsigned i = 0; i < 8; ++i) {
                if (v.test(o * 8 + i)) {
                    b |= static_cast<std::uint8_t>(0x80u >> i);
                }
            }
            u8(b);
        }
    }
    void date_body(Date d) noexcept {
        u8(d.year);
        u8(d.month);
        u8(d.day);
        u8(d.weekday);
    }
    void time_body(Time t) noexcept {
        u8(t.hour);
        u8(t.minute);
        u8(t.second);
        u8(t.hundredths);
    }

    std::span<std::byte> buf_;
    std::size_t pos_ = 0;
    bool overflow_ = false;
};

class Reader {
public:
    explicit Reader(std::span<const std::byte> data) noexcept : data_(data) {}

    [[nodiscard]] bool failed() const noexcept { return failed_; }
    [[nodiscard]] bool done() const noexcept { return !failed_ && pos_ == data_.size(); }
    [[nodiscard]] std::size_t position() const noexcept { return pos_; }
    [[nodiscard]] std::span<const std::byte> rest() const noexcept { return data_.subspan(pos_); }
    void fail() noexcept { failed_ = true; }

    /// The next tag header without consuming it.
    [[nodiscard]] std::optional<Tag> peek() const noexcept {
        if (failed_) {
            return std::nullopt;
        }
        return parse(pos_);
    }
    [[nodiscard]] bool next_is_context(std::uint8_t n) const noexcept {
        const auto t = peek();
        return t && t->context && !t->opening && !t->closing && t->number == n;
    }
    [[nodiscard]] bool next_is_opening(std::uint8_t n) const noexcept {
        const auto t = peek();
        return t && t->opening && t->number == n;
    }
    [[nodiscard]] bool next_is_closing(std::uint8_t n) const noexcept {
        const auto t = peek();
        return t && t->closing && t->number == n;
    }
    [[nodiscard]] bool next_is_application() const noexcept {
        const auto t = peek();
        return t && !t->context;
    }
    bool opening(std::uint8_t n) noexcept { return consume_marker(n, true); }
    bool closing(std::uint8_t n) noexcept { return consume_marker(n, false); }

    // ---- context-tagged values (fail if the next element is not context tag n) -----------------
    bool context_unsigned(std::uint8_t n, std::uint32_t& out) noexcept {
        std::uint64_t v = 0;
        if (!context_unsigned64(n, v) || v > 0xFFFF'FFFFu) {
            return fail_false();
        }
        out = static_cast<std::uint32_t>(v);
        return true;
    }
    bool context_unsigned64(std::uint8_t n, std::uint64_t& out) noexcept {
        const auto body = context_body(n);
        if (!body || body->empty() || body->size() > 8) {
            return fail_false();
        }
        out = be_unsigned(*body);
        return true;
    }
    bool context_enumerated(std::uint8_t n, std::uint32_t& out) noexcept { return context_unsigned(n, out); }
    bool context_signed(std::uint8_t n, std::int32_t& out) noexcept {
        const auto body = context_body(n);
        if (!body || body->empty() || body->size() > 4) {
            return fail_false();
        }
        out = be_signed(*body);
        return true;
    }
    bool context_boolean(std::uint8_t n, bool& out) noexcept {
        const auto body = context_body(n);
        if (!body || body->size() != 1) {
            return fail_false();
        }
        out = (*body)[0] != std::byte{0};
        return true;
    }
    bool context_real(std::uint8_t n, float& out) noexcept {
        const auto body = context_body(n);
        if (!body || body->size() != 4) {
            return fail_false();
        }
        out = std::bit_cast<float>(static_cast<std::uint32_t>(be_unsigned(*body)));
        return true;
    }
    bool context_object_id(std::uint8_t n, ObjectId& out) noexcept {
        const auto body = context_body(n);
        if (!body || body->size() != 4) {
            return fail_false();
        }
        out = ObjectId::decode(static_cast<std::uint32_t>(be_unsigned(*body)));
        return true;
    }
    bool context_bit_string(std::uint8_t n, BitString& out) noexcept {
        const auto body = context_body(n);
        return body && decode_bits(*body, out) ? true : fail_false();
    }
    bool context_octet_string(std::uint8_t n, std::span<const std::byte>& out) noexcept {
        const auto body = context_body(n);
        if (!body) {
            return fail_false();
        }
        out = *body;
        return true;
    }
    /// A UTF-8 character string; `charset_ok` false (and the read still succeeds) for another set.
    bool context_character_string(std::uint8_t n, std::string_view& out, bool& charset_ok) noexcept {
        const auto body = context_body(n);
        if (!body || body->empty()) {
            return fail_false();
        }
        charset_ok = (*body)[0] == std::byte{0};
        out = {reinterpret_cast<const char*>(body->data() + 1), body->size() - 1};
        return true;
    }
    bool context_date(std::uint8_t n, Date& out) noexcept {
        const auto body = context_body(n);
        if (!body || body->size() != 4) {
            return fail_false();
        }
        out = to_date(*body);
        return true;
    }
    bool context_time(std::uint8_t n, Time& out) noexcept {
        const auto body = context_body(n);
        if (!body || body->size() != 4) {
            return fail_false();
        }
        out = to_time(*body);
        return true;
    }
    /// BACnetTimeStamp inside context tag `n`: time [0], sequence number [1] or date-time [2].
    /// A time or sequence number is returned as `seconds_or_sequence` with an unspecified date.
    bool context_timestamp(std::uint8_t n, DateTime& out, std::uint32_t& sequence) noexcept {
        if (!opening(n)) {
            return false;
        }
        out = {};
        sequence = 0;
        if (next_is_context(0)) {
            if (!context_time(0, out.time)) {
                return false;
            }
        } else if (next_is_context(1)) {
            if (!context_unsigned(1, sequence)) {
                return false;
            }
        } else if (opening(2)) {
            Value d, t;
            if (!application(d) || d.tag != AppTag::Date || !application(t) || t.tag != AppTag::Time || !closing(2)) {
                return fail_false();
            }
            out = {d.date, t.time};
        } else {
            return fail_false();
        }
        return closing(n);
    }

    /// One application-tagged value.
    bool application(Value& v) noexcept {
        const auto t = peek();
        if (!t || t->context || t->opening || t->closing) {
            return fail_false();
        }
        v = Value{};
        v.tag = static_cast<AppTag>(t->number);
        if (v.tag == AppTag::Boolean) {
            if (t->length > 1) {
                return fail_false();
            }
            pos_ += t->header;
            v.boolean = t->length == 1;
            return true;
        }
        if (t->length > data_.size() - pos_ - t->header) {
            return fail_false();
        }
        const auto body = data_.subspan(pos_ + t->header, t->length);
        pos_ += t->header + t->length;
        switch (v.tag) {
            case AppTag::Null: return body.empty() ? true : fail_false();
            case AppTag::Unsigned:
            case AppTag::Enumerated:
                if (body.empty() || body.size() > 4) {
                    return fail_false();
                }
                v.unsigned_value = static_cast<std::uint32_t>(be_unsigned(body));
                return true;
            case AppTag::Signed:
                if (body.empty() || body.size() > 4) {
                    return fail_false();
                }
                v.signed_value = be_signed(body);
                return true;
            case AppTag::Real:
                if (body.size() != 4) {
                    return fail_false();
                }
                v.real = std::bit_cast<float>(static_cast<std::uint32_t>(be_unsigned(body)));
                return true;
            case AppTag::Double:
                if (body.size() != 8) {
                    return fail_false();
                }
                v.double_value = std::bit_cast<double>(be_unsigned(body));
                return true;
            case AppTag::OctetString: v.octets = body; return true;
            case AppTag::CharacterString:
                if (body.empty()) {
                    return fail_false();
                }
                v.charset = std::to_integer<std::uint8_t>(body[0]);
                v.octets = body.subspan(1);
                return true;
            case AppTag::BitString: return decode_bits(body, v.bit_string) ? true : fail_false();
            case AppTag::Date:
                if (body.size() != 4) {
                    return fail_false();
                }
                v.date = to_date(body);
                return true;
            case AppTag::Time:
                if (body.size() != 4) {
                    return fail_false();
                }
                v.time = to_time(body);
                return true;
            case AppTag::ObjectId:
                if (body.size() != 4) {
                    return fail_false();
                }
                v.object_id = ObjectId::decode(static_cast<std::uint32_t>(be_unsigned(body)));
                return true;
            default: return fail_false();  // reserved application tags 13..15
        }
    }

    /// Skip one element: a primitive, or an opening tag up to its matching closing tag.
    bool skip() noexcept {
        const auto t = peek();
        if (!t || t->closing) {
            return fail_false();
        }
        if (!t->opening) {
            const std::size_t body = (!t->context && t->number == 1) ? 0 : t->length;
            if (body > data_.size() - pos_ - t->header) {
                return fail_false();
            }
            pos_ += t->header + body;
            return true;
        }
        pos_ += t->header;
        unsigned depth = 1;
        while (depth > 0) {
            const auto u = peek();
            if (!u) {
                return fail_false();
            }
            if (u->opening) {
                ++depth;
                pos_ += u->header;
            } else if (u->closing) {
                --depth;
                pos_ += u->header;
            } else if (!skip()) {
                return false;
            }
        }
        return true;
    }

    /// The encoded elements between opening tag `n` and its closing tag (both consumed).
    bool enclosed(std::uint8_t n, std::span<const std::byte>& out) noexcept {
        if (!opening(n)) {
            return false;
        }
        const std::size_t start = pos_;
        while (!next_is_closing(n)) {
            if (!skip()) {
                return false;
            }
        }
        out = data_.subspan(start, pos_ - start);
        return closing(n);
    }

private:
    bool fail_false() noexcept {
        failed_ = true;
        return false;
    }
    [[nodiscard]] std::optional<Tag> parse(std::size_t at) const noexcept {
        if (at >= data_.size()) {
            return std::nullopt;
        }
        Tag t;
        const auto b = std::to_integer<std::uint8_t>(data_[at]);
        std::size_t p = at + 1;
        t.number = b >> 4;
        t.context = (b & 0x08) != 0;
        if (t.number == 15) {
            if (p >= data_.size()) {
                return std::nullopt;
            }
            t.number = std::to_integer<std::uint8_t>(data_[p++]);
            if (t.number == 0xFF) {
                return std::nullopt;  // reserved (20.2.1.2)
            }
        }
        const std::uint8_t lvt = b & 0x07;
        if (t.context && lvt == 6) {
            t.opening = true;
        } else if (t.context && lvt == 7) {
            t.closing = true;
        } else if (lvt == 5) {
            if (p >= data_.size()) {
                return std::nullopt;
            }
            const auto l = std::to_integer<std::uint8_t>(data_[p++]);
            if (l < 254) {
                t.length = l;
            } else if (l == 254) {
                if (p + 2 > data_.size()) {
                    return std::nullopt;
                }
                t.length = be_unsigned(data_.subspan(p, 2));
                p += 2;
            } else {
                if (p + 4 > data_.size()) {
                    return std::nullopt;
                }
                t.length = static_cast<std::uint32_t>(be_unsigned(data_.subspan(p, 4)));
                p += 4;
            }
        } else if (!t.context && lvt > 5) {
            return std::nullopt;  // application tags have no opening/closing form
        } else {
            t.length = lvt;
        }
        t.header = p - at;
        return t;
    }
    bool consume_marker(std::uint8_t n, bool open) noexcept {
        const auto t = peek();
        if (!t || t->number != n || (open ? !t->opening : !t->closing)) {
            return fail_false();
        }
        pos_ += t->header;
        return true;
    }
    std::optional<std::span<const std::byte>> context_body(std::uint8_t n) noexcept {
        const auto t = peek();
        if (!t || !t->context || t->opening || t->closing || t->number != n ||
            t->length > data_.size() - pos_ - t->header) {
            return std::nullopt;
        }
        const auto body = data_.subspan(pos_ + t->header, t->length);
        pos_ += t->header + t->length;
        return body;
    }
    static std::uint64_t be_unsigned(std::span<const std::byte> b) noexcept {
        std::uint64_t v = 0;
        for (const std::byte x : b) {
            v = v << 8 | std::to_integer<std::uint8_t>(x);
        }
        return v;
    }
    static std::int32_t be_signed(std::span<const std::byte> b) noexcept {
        auto v = static_cast<std::uint32_t>(be_unsigned(b));
        const unsigned bits = static_cast<unsigned>(b.size()) * 8;
        if (bits < 32 && ((v >> (bits - 1)) & 1u) != 0) {
            v |= ~0u << bits;
        }
        return static_cast<std::int32_t>(v);
    }
    static bool decode_bits(std::span<const std::byte> body, BitString& out) noexcept {
        if (body.empty()) {
            return false;
        }
        const auto unused = std::to_integer<std::uint8_t>(body[0]);
        const std::size_t total = (body.size() - 1) * 8;
        if (unused > 7 || (body.size() == 1 && unused != 0) || total - unused > 64) {
            return false;
        }
        out = {};
        out.count = static_cast<std::uint8_t>(total - unused);
        for (unsigned i = 0; i < out.count; ++i) {
            if ((std::to_integer<std::uint8_t>(body[1 + i / 8]) & (0x80u >> (i % 8))) != 0) {
                out.bits |= std::uint64_t{1} << i;
            }
        }
        return true;
    }
    static Date to_date(std::span<const std::byte> b) noexcept {
        return {std::to_integer<std::uint8_t>(b[0]), std::to_integer<std::uint8_t>(b[1]),
                std::to_integer<std::uint8_t>(b[2]), std::to_integer<std::uint8_t>(b[3])};
    }
    static Time to_time(std::span<const std::byte> b) noexcept {
        return {std::to_integer<std::uint8_t>(b[0]), std::to_integer<std::uint8_t>(b[1]),
                std::to_integer<std::uint8_t>(b[2]), std::to_integer<std::uint8_t>(b[3])};
    }

    std::span<const std::byte> data_;
    std::size_t pos_ = 0;
    bool failed_ = false;
};

}  // namespace rtos::bacnet
