// SPDX-License-Identifier: EUPL-1.2
//
// JSON (RFC 8259) without memory of its own: parse() checks a whole text once, the Values it
// returns are views into that text. No nodes, no heap, no recursion; a lookup scans the text, which
// is what short messages and configuration files want.
//
//   if (const auto v = json::parse(R"({"name":"Valve1","value":1})")) {
//       const auto value = v->find("value").and_then([](json::Value x) { return x.integer<int>(); });
//       const auto [name, unit] = v->find("name", "unit");  // several in one pass, nullopt: not there
//       for (const auto [name, member] : v->members()) { ... }
//   }
//
//   * strict: exactly one value, no comments, no trailing commas, no leading zeros; nesting up to
//     max_depth. After parse() succeeded nothing in the text can be malformed any more.
//   * Numbers: integer<T>() is exact and takes every spelling of an integer (1, 1.0, 1e3); number()
//     is a double (correctly rounded up to 15 digits and exponents of +-22, else a few ulp off).
//   * Strings: string() unescapes into a buffer, == compares without one. A lone surrogate becomes
//     U+FFFD; bytes above 0x7F are passed on unchecked.
//   * An object with a name twice: find() takes the first.
//
// Writer builds a text in a buffer and places the commas:
//
//   json::Writer w{buffer};
//   w.begin_object().member("name", "Valve1").member("value", 1).end_object();
//   if (w.ok()) send(w.text());
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace rtos::json {

enum class Kind : std::uint8_t { Object, Array, String, Number, Boolean, Null };

inline constexpr std::size_t max_depth = 32;

namespace detail {

[[nodiscard]] constexpr bool is_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
[[nodiscard]] constexpr bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
/// Value of a hexadecimal digit, -1: none.
[[nodiscard]] constexpr int hex_digit(char c) noexcept {
    return is_digit(c) ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/// The syntax check.
class Checker {
public:
    constexpr explicit Checker(std::string_view text) noexcept : rest_(text) {}

    [[nodiscard]] constexpr bool document() noexcept {
        std::uint32_t objects = 0;  // bit 0: the innermost open container is an object
        static_assert(max_depth <= 32);
        std::size_t depth = 0;
        for (;;) {  // a value starts here
            space();
            const bool object = take('{');
            if (object || take('[')) {
                if (depth++ == max_depth) {
                    return false;
                }
                objects = objects << 1 | object;
                space();
                if (!take(object ? '}' : ']')) {
                    if (object && !name()) {
                        return false;
                    }
                    continue;
                }
                objects >>= 1;
                --depth;
            } else if (!scalar()) {
                return false;
            }
            for (;;) {  // after a value
                space();
                if (depth == 0) {
                    return rest_.empty();
                }
                const bool in_object = (objects & 1) != 0;
                if (take(',')) {
                    if (in_object && !name()) {
                        return false;
                    }
                    break;
                }
                if (!take(in_object ? '}' : ']')) {
                    return false;
                }
                objects >>= 1;
                --depth;
            }
        }
    }

private:
    constexpr void space() noexcept {
        while (!rest_.empty() && is_space(rest_.front())) {
            rest_.remove_prefix(1);
        }
    }
    constexpr bool take(char c) noexcept {
        const bool there = rest_.starts_with(c);
        rest_.remove_prefix(there);
        return there;
    }
    constexpr bool take(std::string_view word) noexcept {
        const bool there = rest_.starts_with(word);
        rest_.remove_prefix(there ? word.size() : 0);
        return there;
    }
    constexpr bool digits() noexcept {
        const std::size_t before = rest_.size();
        while (!rest_.empty() && is_digit(rest_.front())) {
            rest_.remove_prefix(1);
        }
        return rest_.size() != before;
    }
    constexpr bool name() noexcept {
        space();
        if (!string()) {
            return false;
        }
        space();
        return take(':');
    }
    constexpr bool scalar() noexcept {
        return rest_.starts_with('"') ? string() : take("true") || take("false") || take("null") || number();
    }

    constexpr bool number() noexcept {
        take('-');
        if ((!take('0') && !digits()) || (take('.') && !digits())) {
            return false;
        }
        if (take('e') || take('E')) {
            if (!take('+')) {
                take('-');
            }
            return digits();
        }
        return true;
    }
    constexpr bool string() noexcept {
        if (!take('"')) {
            return false;
        }
        while (!rest_.empty()) {
            const char c = rest_.front();
            rest_.remove_prefix(1);
            if (c == '"') {
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20) {
                return false;
            }
            if (c != '\\') {
                continue;
            }
            if (take('u')) {
                for (int i = 0; i < 4; ++i) {
                    if (rest_.empty() || hex_digit(rest_.front()) < 0) {
                        return false;
                    }
                    rest_.remove_prefix(1);
                }
            } else if (rest_.empty() || !std::string_view("\"\\/bfnrt").contains(rest_.front())) {
                return false;
            } else {
                rest_.remove_prefix(1);
            }
        }
        return false;
    }

    std::string_view rest_;
};

/// Length of the value at the start of `s`, in checked text.
[[nodiscard]] constexpr std::size_t value_size(std::string_view s) noexcept {
    std::size_t i = 0;
    std::size_t depth = 0;
    do {
        const char c = s[i++];
        if (c == '"') {
            while (s[i] != '"') {
                i += s[i] == '\\' ? 2 : 1;
            }
            ++i;
        } else if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            --depth;
        } else if (depth == 0) {  // a number or a literal
            while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' && !is_space(s[i])) {
                ++i;
            }
        }
    } while (depth != 0);
    return i;
}

/// The surrogate or character of "\uXXXX" at the start of `s`; 0: no such escape there.
[[nodiscard]] constexpr std::uint32_t unicode_escape(std::string_view s) noexcept {
    if (!s.starts_with("\\u")) {
        return 0;
    }
    std::uint32_t v = 0;
    for (const char c : s.substr(2, 4)) {
        v = v << 4 | static_cast<std::uint32_t>(hex_digit(c));
    }
    return v;
}

/// Calls put(char) for every byte of a checked string (without its quotes) unescaped; stops and
/// returns false when put() does.
template <class Put>
constexpr bool unescape(std::string_view s, Put put) noexcept {
    while (!s.empty()) {
        const char c = s[0];
        if (c != '\\' || s[1] != 'u') {
            constexpr std::string_view from = "bfnrt";
            constexpr std::string_view to = "\b\f\n\r\t";
            const std::size_t k = c == '\\' ? from.find(s[1]) : from.npos;
            if (!put(c != '\\' ? c : k == from.npos ? s[1] : to[k])) {
                return false;
            }
            s.remove_prefix(c == '\\' ? 2 : 1);
            continue;
        }
        std::uint32_t code = unicode_escape(s);
        s.remove_prefix(6);
        if ((code & 0xF800) == 0xD800) {  // a surrogate: only a high one before a low one is a character
            const std::uint32_t low = unicode_escape(s);
            const bool pair = code < 0xDC00 && (low & 0xFC00) == 0xDC00;
            code = pair ? 0x10000 + ((code & 0x3FF) << 10) + (low & 0x3FF) : 0xFFFD;
            s.remove_prefix(pair ? 6 : 0);
        }
        // UTF-8: the lead byte, then 6 bits per byte
        const int more = code < 0x80 ? 0 : code < 0x800 ? 1 : code < 0x10000 ? 2 : 3;
        constexpr std::uint8_t lead[]{0x00, 0xC0, 0xE0, 0xF0};
        bool ok = put(static_cast<char>(lead[more] | code >> (6 * more)));
        for (int k = more; ok && k-- != 0;) {
            ok = put(static_cast<char>(0x80 | (code >> (6 * k) & 0x3F)));
        }
        if (!ok) {
            return false;
        }
    }
    return true;
}

/// A checked number as digits * 10^exponent.
struct Decimal {
    std::uint64_t digits = 0;
    int exponent = 0;
    bool negative = false;
    bool exact = true;  ///< false: digits beyond 64 bits were dropped

    constexpr explicit Decimal(std::string_view s) noexcept : negative(s[0] == '-') {
        std::size_t i = negative;
        bool fraction = false;
        for (; i < s.size() && (is_digit(s[i]) || s[i] == '.'); ++i) {
            if (s[i] == '.') {
                fraction = true;
                continue;
            }
            const auto d = static_cast<std::uint64_t>(s[i] - '0');
            if (digits <= (std::numeric_limits<std::uint64_t>::max() - d) / 10) {
                digits = digits * 10 + d;
                exponent -= fraction;
            } else {
                exact = exact && d == 0;
                exponent += !fraction;
            }
        }
        if (i < s.size()) {  // e or E
            ++i;
            const bool down = s[i] == '-';
            i += down || s[i] == '+';
            int e = 0;
            for (; i < s.size(); ++i) {
                e = e < 100'000'000 ? e * 10 + (s[i] - '0') : e;
            }
            exponent += down ? -e : e;
        }
        if (digits == 0) {
            exponent = 0;
        }
    }
};

}  // namespace detail

class Members;
class Elements;

/// A value in a text that parse() accepted: a view, valid as long as the text.
class Value {
public:
    [[nodiscard]] constexpr Kind kind() const noexcept {
        switch (text_[0]) {
            case '{': return Kind::Object;
            case '[': return Kind::Array;
            case '"': return Kind::String;
            case 't':
            case 'f': return Kind::Boolean;
            case 'n': return Kind::Null;
            default: return Kind::Number;
        }
    }

    /// The value as it stands in the text.
    [[nodiscard]] constexpr std::string_view text() const noexcept { return text_; }

    [[nodiscard]] constexpr std::optional<bool> boolean() const noexcept {
        return kind() == Kind::Boolean ? std::optional(text_[0] == 't') : std::nullopt;
    }

    /// A number that is an integer and fits T, exactly.
    template <std::integral T>
    [[nodiscard]] constexpr std::optional<T> integer() const noexcept {
        if (kind() != Kind::Number) {
            return std::nullopt;
        }
        detail::Decimal d{text_};
        for (; d.exponent < 0 && d.digits % 10 == 0; ++d.exponent) {
            d.digits /= 10;
        }
        for (; d.exponent > 0 && d.digits <= std::numeric_limits<std::uint64_t>::max() / 10; --d.exponent) {
            d.digits *= 10;
        }
        const bool below_zero = d.negative && d.digits != 0;
        const auto highest = static_cast<std::uint64_t>(std::numeric_limits<T>::max());
        if (!d.exact || d.exponent != 0 || d.digits > highest + (std::signed_integral<T> && below_zero) ||
            (std::unsigned_integral<T> && below_zero)) {
            return std::nullopt;
        }
        return static_cast<T>(d.negative ? 0 - d.digits : d.digits);
    }

    /// A number as double (nullopt: none, or beyond its range).
    [[nodiscard]] constexpr std::optional<double> number() const noexcept {
        if (kind() != Kind::Number) {
            return std::nullopt;
        }
        const detail::Decimal d{text_};
        constexpr double highest = std::numeric_limits<double>::max();
        auto v = static_cast<double>(d.digits);
        // one factor up to 10^22 is exact: the result is rounded once
        for (int e = d.exponent < 0 ? -d.exponent : d.exponent; e != 0 && v != 0 && v <= highest;) {
            double power = 1;
            for (int k = e < 22 ? e : 22; k != 0; --k, --e) {
                power *= 10;
            }
            v = d.exponent < 0 ? v / power : v > highest / power ? std::numeric_limits<double>::infinity() : v * power;
        }
        return v > highest ? std::nullopt : std::optional(d.negative ? -v : v);
    }

    /// A string, unescaped into `out` (nullopt: no string, or longer than `out`).
    [[nodiscard]] constexpr std::optional<std::string_view> string(std::span<char> out) const noexcept {
        std::size_t n = 0;
        const bool ok = kind() == Kind::String && detail::unescape(content(), [&](char c) {
            if (n == out.size()) {
                return false;
            }
            out[n++] = c;
            return true;
        });
        return ok ? std::optional(std::string_view(out.data(), n)) : std::nullopt;
    }

    /// Is this the string `s`?
    [[nodiscard]] friend constexpr bool operator==(const Value& v, std::string_view s) noexcept {
        std::size_t n = 0;
        return v.kind() == Kind::String &&
               detail::unescape(v.content(), [&](char c) { return n < s.size() && s[n++] == c; }) && n == s.size();
    }

    /// The members of an object, the elements of an array (none for other kinds).
    [[nodiscard]] constexpr Members members() const noexcept;
    [[nodiscard]] constexpr Elements elements() const noexcept;

    /// The member `name` of an object.
    [[nodiscard]] constexpr std::optional<Value> find(std::string_view name) const noexcept;

    /// Several members of an object in one pass over the text, in the order of `names`.
    template <std::convertible_to<std::string_view>... Names>
        requires(sizeof...(Names) > 1)
    [[nodiscard]] constexpr std::array<std::optional<Value>, sizeof...(Names)> find(const Names&... names) const noexcept;

private:
    friend constexpr std::optional<Value> parse(std::string_view) noexcept;
    friend class Cursor;
    constexpr explicit Value(std::string_view text) noexcept : text_(text) {}
    [[nodiscard]] constexpr std::string_view content() const noexcept { return text_.substr(1, text_.size() - 2); }
    std::string_view text_;
};

/// Checks `text` (one JSON value, white space around it allowed) and returns its value.
[[nodiscard]] constexpr std::optional<Value> parse(std::string_view text) noexcept {
    if (!detail::Checker(text).document()) {
        return std::nullopt;
    }
    while (detail::is_space(text.front())) {
        text.remove_prefix(1);
    }
    while (detail::is_space(text.back())) {
        text.remove_suffix(1);
    }
    return Value(text);
}

/// The position in a container: what is left of it, starting at a value or at its closing bracket.
class Cursor {
public:
    struct End {};
    [[nodiscard]] constexpr bool operator==(End) const noexcept { return rest_.size() <= 1; }

protected:
    constexpr explicit Cursor(std::string_view container) noexcept : rest_(container) { next(1); }
    [[nodiscard]] constexpr Value value() const noexcept { return Value(rest_.substr(0, detail::value_size(rest_))); }
    constexpr void skip() noexcept { next(detail::value_size(rest_)); }

private:
    /// Drops `n` characters and what separates values.
    constexpr void next(std::size_t n) noexcept {
        do {
            rest_.remove_prefix(n);
            n = 1;
        } while (detail::is_space(rest_.front()) || rest_.front() == ',' || rest_.front() == ':');
    }
    std::string_view rest_;
};

class Elements {
public:
    class Iterator : public Cursor {
    public:
        constexpr explicit Iterator(std::string_view container) noexcept : Cursor(container) {}
        [[nodiscard]] constexpr Value operator*() const noexcept { return value(); }
        constexpr Iterator& operator++() noexcept {
            skip();
            return *this;
        }
    };
    [[nodiscard]] constexpr Iterator begin() const noexcept { return Iterator(text_); }
    [[nodiscard]] static constexpr Cursor::End end() noexcept { return {}; }

private:
    friend class Value;
    constexpr explicit Elements(std::string_view container) noexcept : text_(container) {}
    std::string_view text_;
};

struct Member {
    Value name;  ///< a string: compare it with ==, or unescape it with string()
    Value value;
};

class Members {
public:
    class Iterator : public Cursor {
    public:
        constexpr explicit Iterator(std::string_view container) noexcept : Cursor(container) {}
        [[nodiscard]] constexpr Member operator*() const noexcept {
            Iterator member = *this;
            member.skip();
            return {value(), member.value()};
        }
        constexpr Iterator& operator++() noexcept {
            skip();
            skip();
            return *this;
        }
    };
    [[nodiscard]] constexpr Iterator begin() const noexcept { return Iterator(text_); }
    [[nodiscard]] static constexpr Cursor::End end() noexcept { return {}; }

private:
    friend class Value;
    constexpr explicit Members(std::string_view container) noexcept : text_(container) {}
    std::string_view text_;
};

constexpr Members Value::members() const noexcept { return Members(kind() == Kind::Object ? text_ : "{}"); }
constexpr Elements Value::elements() const noexcept { return Elements(kind() == Kind::Array ? text_ : "[]"); }

constexpr std::optional<Value> Value::find(std::string_view name) const noexcept {
    for (const Member m : members()) {
        if (m.name == name) {
            return m.value;
        }
    }
    return std::nullopt;
}

template <std::convertible_to<std::string_view>... Names>
    requires(sizeof...(Names) > 1)
constexpr std::array<std::optional<Value>, sizeof...(Names)> Value::find(const Names&... names) const noexcept {
    const std::array<std::string_view, sizeof...(Names)> wanted{names...};
    std::array<std::optional<Value>, sizeof...(Names)> found{};
    std::size_t missing = wanted.size();
    for (const Member m : members()) {
        for (std::size_t i = 0; i < wanted.size(); ++i) {
            if (!found[i] && m.name == wanted[i]) {
                found[i] = m.value;
                --missing;
            }
        }
        if (missing == 0) {
            break;
        }
    }
    return found;
}

/// Writes a JSON text into a buffer; if it does not fit, ok() is false and text() empty.
class Writer {
public:
    constexpr explicit Writer(std::span<char> out) noexcept : out_(out) {}

    constexpr Writer& begin_object() noexcept { return open('{'); }
    constexpr Writer& end_object() noexcept { return put('}'); }
    constexpr Writer& begin_array() noexcept { return open('['); }
    constexpr Writer& end_array() noexcept { return put(']'); }

    constexpr Writer& key(std::string_view name) noexcept { return value(name).put(':'); }

    constexpr Writer& value(std::string_view s) noexcept {
        open('"');
        for (const char c : s) {
            if (c == '"' || c == '\\') {
                put('\\').put(c);
            } else if (static_cast<unsigned char>(c) < 0x20) {
                put("\\u00").put(static_cast<char>('0' + (c >> 4))).put("0123456789abcdef"[c & 15]);
            } else {
                put(c);
            }
        }
        return put('"');
    }
    constexpr Writer& value(const char* s) noexcept { return value(std::string_view(s)); }
    constexpr Writer& value(std::nullptr_t) noexcept { return separate().put("null"); }
    constexpr Writer& value(std::same_as<bool> auto v) noexcept { return separate().put(v ? "true" : "false"); }
    template <std::integral T>
        requires(!std::same_as<T, bool> && !std::same_as<T, char>)
    constexpr Writer& value(T v) noexcept {
        separate();
        auto u = static_cast<std::uint64_t>(v);
        if (v < 0) {
            put('-');
            u = 0 - u;
        }
        char digits[20]{};
        std::size_t n = sizeof digits;
        do {
            digits[--n] = static_cast<char>('0' + u % 10);
            u /= 10;
        } while (u != 0);
        return put(std::string_view(digits, sizeof digits).substr(n));
    }

    /// key() and value().
    constexpr Writer& member(std::string_view name, const auto& v) noexcept { return key(name).value(v); }

    [[nodiscard]] constexpr bool ok() const noexcept { return ok_; }
    [[nodiscard]] constexpr std::string_view text() const noexcept {
        return ok_ ? std::string_view(out_.data(), size_) : std::string_view();
    }

private:
    constexpr Writer& put(char c) noexcept {
        if (size_ == out_.size()) {
            ok_ = false;
        } else {
            out_[size_++] = c;
        }
        return *this;
    }
    constexpr Writer& put(std::string_view s) noexcept {
        for (const char c : s) {
            put(c);
        }
        return *this;
    }
    /// The comma between two values: a finished value never ends with { [ or :
    constexpr Writer& separate() noexcept {
        if (size_ != 0 && !std::string_view("{[:").contains(out_[size_ - 1])) {
            put(',');
        }
        return *this;
    }
    constexpr Writer& open(char c) noexcept { return separate().put(c); }

    std::span<char> out_;
    std::size_t size_ = 0;
    bool ok_ = true;
};

}  // namespace rtos::json
