// SPDX-License-Identifier: EUPL-1.2
//
// Settings in the MCU's flash: "namespace.name" = value, after the NVS library of the ESP-IDF, with
// the type and the default in the key:
//
//   inline constexpr NvsKey<std::uint16_t>    mqtt_port{"mqtt.port", 1883};
//   inline constexpr NvsKey<std::string_view> mqtt_host{"mqtt.host"};
//
//   Nvs<Flash> nvs{flash};                          // any FlashMemory, two blocks or more
//   nvs.mount();
//   const std::uint16_t port = nvs.get(mqtt_port);  // 1883 until something else was stored
//   if (nvs.set(mqtt_port, 8883) != NvsStatus::Ok) { ... }   // another type does not compile
//
//   * Values: integers, bool, enumerations, floating point, strings, and trivially copyable structs
//     without padding (several settings that change together).
//   * A value stored with another type or size (by an older firmware) counts as not there: get()
//     returns the default.
//   * Names are checked by the compiler: two parts of 1..15 letters, digits, '_' or '-'.
//   * set() is atomic: after a power loss the old or the new value is there. An unchanged value is
//     not written again.
//
// Flash: the memory is split into two areas. Records are appended to the active one; when it is
// full, the newest record of every key moves to the other area, whose header - written last - makes
// it the active one. Nothing is kept in RAM: get() searches the flash, so keep values needed often
// in a variable.
//
// One thread uses an Nvs. set() and erase() block while the flash programs, sometimes erases (an
// STM32H7 sector: up to seconds): not from the network thread.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

#include "rtos/storage/crc32.hpp"
#include "rtos/storage/flash_memory.hpp"

namespace rtos::storage {

template <class T>
concept NvsValue = std::same_as<T, std::string_view> || std::floating_point<T> ||
                   (std::is_trivially_copyable_v<T> && std::has_unique_object_representations_v<T> && !std::is_pointer_v<T>);

namespace detail {

inline constexpr std::size_t nvs_part = 15;  // of a name, as in the ESP-IDF

[[nodiscard]] constexpr bool valid_nvs_part(std::string_view s) noexcept {
    return !s.empty() && s.size() <= nvs_part && std::ranges::all_of(s, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

void nvs_key_must_be_namespace_dot_name() noexcept;  // not constexpr: the call is the error message

/// The kind of value a record holds.
enum class NvsType : std::uint8_t { Deleted, Bytes, String, Bool, Unsigned, Signed, Float };

template <NvsValue T>
consteval NvsType nvs_type() noexcept {
    if constexpr (std::is_enum_v<T>) {
        return nvs_type<std::underlying_type_t<T>>();
    } else {
        return std::same_as<T, std::string_view> ? NvsType::String
               : std::same_as<T, bool>           ? NvsType::Bool
               : std::unsigned_integral<T>       ? NvsType::Unsigned
               : std::signed_integral<T>         ? NvsType::Signed
               : std::floating_point<T>          ? NvsType::Float
                                                 : NvsType::Bytes;
    }
}

}  // namespace detail

/// The name of a setting with its type and its default.
template <NvsValue T>
struct NvsKey {
    std::string_view name;
    T fallback;

    consteval NvsKey(std::string_view n, T value = {}) noexcept : name(n), fallback(value) {
        const std::size_t dot = n.find('.');
        if (dot == n.npos || !detail::valid_nvs_part(n.substr(0, dot)) || !detail::valid_nvs_part(n.substr(dot + 1))) {
            detail::nvs_key_must_be_namespace_dot_name();
        }
    }
};

enum class NvsStatus : std::uint8_t {
    Ok,
    Full,   ///< does not fit; nothing changed
    Flash,  ///< the flash refused to erase or program; the old value is still there
};

template <FlashMemory Flash>
class Nvs {
    static constexpr std::uint32_t round_up(std::uint32_t n) noexcept {
        return (n + Flash::program_bytes - 1) / Flash::program_bytes * Flash::program_bytes;
    }

public:
    static constexpr std::uint32_t area_blocks = Flash::block_count / 2;
    static constexpr std::uint32_t area_bytes = area_blocks * Flash::block_bytes;
    static_assert(area_blocks >= 1, "two areas");

    explicit Nvs(Flash& flash) noexcept : flash_(flash) {}

    Nvs(const Nvs&) = delete;
    Nvs& operator=(const Nvs&) = delete;

    /// Finds the settings. Call once before anything else.
    void mount() noexcept {
        active_ = none;
        end_ = 0;
        for (std::uint32_t a = 0; a < 2; ++a) {
            AreaHeader h{};
            if (read(a, 0, std::as_writable_bytes(std::span(&h, 1))) && h == AreaHeader::with(h.sequence) &&
                (active_ == none || static_cast<std::int32_t>(h.sequence - sequence_) > 0)) {
                active_ = a;
                sequence_ = h.sequence;
            }
        }
        if (active_ == none) {
            return;
        }
        // A broken record is where the power failed: what follows it cannot be used any more.
        end_ = first_record;
        while (const auto r = record(end_)) {
            if (!intact(active_, end_, *r)) {
                break;
            }
            end_ += r->size();
        }
        std::array<std::byte, sizeof(Header)> next{};
        closed_ = end_ + sizeof next > area_bytes || !read(active_, end_, next) ||
                  std::ranges::any_of(next, [](std::byte b) { return b != std::byte{0xFF}; });
    }

    /// The stored value, else the default.
    template <NvsValue T>
        requires(!std::same_as<T, std::string_view>)
    [[nodiscard]] T get(const NvsKey<T>& key) noexcept {
        std::array<std::byte, sizeof(T)> bytes{};
        const auto r = find(key.name);
        return r && r->header.type == detail::nvs_type<T>() && r->header.value_size == sizeof(T) && read(active_, r->value_at(), bytes)
                   ? std::bit_cast<T>(bytes)
                   : key.fallback;
    }
    /// A string, copied into `out`; the default also if it is longer than `out`.
    [[nodiscard]] std::string_view get(const NvsKey<std::string_view>& key, std::span<char> out) noexcept {
        const auto r = find(key.name);
        if (!r || r->header.type != detail::NvsType::String || r->header.value_size > out.size()) {
            return key.fallback;
        }
        const auto text = out.first(r->header.value_size);
        return read(active_, r->value_at(), std::as_writable_bytes(text)) ? std::string_view(text.data(), text.size()) : key.fallback;
    }

    template <NvsValue T>
    [[nodiscard]] NvsStatus set(const NvsKey<T>& key, const std::type_identity_t<T>& value) noexcept {
        if constexpr (std::same_as<T, std::string_view>) {
            return write(key.name, detail::NvsType::String, std::as_bytes(std::span(value)));
        } else {
            return write(key.name, detail::nvs_type<T>(), std::bit_cast<std::array<std::byte, sizeof(T)>>(value));
        }
    }

    /// Back to the default.
    template <NvsValue T>
    [[nodiscard]] NvsStatus erase(const NvsKey<T>& key) noexcept {
        return write(key.name, detail::NvsType::Deleted, {});
    }

    /// All settings "name_space.*" back to their defaults.
    [[nodiscard]] NvsStatus erase_namespace(std::string_view name_space) noexcept {
        for (;;) {
            std::optional<Record> found;
            for_each_record([&](const Record& r) {
                const std::string_view name = r.name_view();
                if (!found && name.starts_with(name_space) && name.substr(name_space.size()).starts_with('.')) {
                    found = r;
                }
            });
            if (!found) {
                return NvsStatus::Ok;
            }
            if (const NvsStatus s = write(found->name_view(), detail::NvsType::Deleted, {}); s != NvsStatus::Ok) {
                return s;
            }
        }
    }

    /// Calls f(std::string_view name, std::size_t value_size) for everything stored.
    template <class F>
    void for_each(F f) noexcept {
        for_each_record([&](const Record& r) { f(r.name_view(), std::size_t{r.header.value_size}); });
    }

private:
    static constexpr std::uint32_t none = 2;

    /// At the start of an area.
    struct AreaHeader {
        std::uint32_t magic;
        std::uint32_t sequence;
        std::uint32_t crc;
        static AreaHeader with(std::uint32_t sequence) noexcept {
            AreaHeader h{0x3153'564E, sequence, 0};  // "NVS1"
            h.crc = crc32(std::as_bytes(std::span(&h, 1)).first(offsetof(AreaHeader, crc)));
            return h;
        }
        friend bool operator==(const AreaHeader&, const AreaHeader&) = default;
    };
    static constexpr std::uint32_t first_record = round_up(sizeof(AreaHeader));

    /// A record: header, name, value, filled up to whole program units. Free flash reads as 0xFF.
    struct Header {
        std::uint32_t crc;  ///< of everything behind it
        std::uint16_t value_size;
        detail::NvsType type;
        std::uint8_t name_size;
    };
    static_assert(sizeof(Header) == 8 && 2 * detail::nvs_part + 1 < 0xFF);

    struct Record {
        Header header{};
        std::uint32_t at = 0;
        std::array<char, 2 * detail::nvs_part + 1> name{};

        [[nodiscard]] std::string_view name_view() const noexcept { return {name.data(), header.name_size}; }
        [[nodiscard]] std::uint32_t value_at() const noexcept { return at + static_cast<std::uint32_t>(sizeof(Header)) + header.name_size; }
        [[nodiscard]] std::uint32_t size() const noexcept { return round_up(value_at() - at + header.value_size); }
    };

    // ---- flash ---------------------------------------------------------------------------------------

    /// Calls f(block, offset in it, first byte, bytes) for the parts of a range in different blocks.
    template <class F>
    static bool for_blocks(std::uint32_t area, std::uint32_t at, std::size_t size, F f) noexcept {
        for (std::size_t done = 0; done < size;) {
            const std::uint32_t pos = at + static_cast<std::uint32_t>(done);
            const std::size_t n = std::min<std::size_t>(size - done, Flash::block_bytes - pos % Flash::block_bytes);
            if (!f(area * area_blocks + pos / Flash::block_bytes, pos % Flash::block_bytes, done, n)) {
                return false;
            }
            done += n;
        }
        return true;
    }
    bool read(std::uint32_t area, std::uint32_t at, std::span<std::byte> out) noexcept {
        return for_blocks(area, at, out.size(), [&](std::uint32_t block, std::uint32_t offset, std::size_t first, std::size_t n) {
            return flash_.read(block, offset, out.subspan(first, n));
        });
    }

    using Unit = std::array<std::byte, Flash::program_bytes>;

    /// Programs parts of any size one behind the other, in whole units.
    class Programmer {
    public:
        Programmer(Nvs& nvs, std::uint32_t area, std::uint32_t at) noexcept : nvs_(nvs), area_(area), at_(at) {}
        void put(std::span<const std::byte> data) noexcept {
            for (const std::byte b : data) {
                unit_[fill_++] = b;
                if (fill_ == unit_.size()) {
                    flush();
                }
            }
        }
        bool finish() noexcept {
            if (fill_ != 0) {
                std::ranges::fill(std::span(unit_).subspan(fill_), std::byte{0xFF});
                flush();
            }
            return ok_;
        }

    private:
        void flush() noexcept {
            ok_ = ok_ && nvs_.flash_.program(area_ * area_blocks + at_ / Flash::block_bytes, at_ % Flash::block_bytes, unit_);
            at_ += Flash::program_bytes;
            fill_ = 0;
        }
        Nvs& nvs_;
        std::uint32_t area_;
        std::uint32_t at_;
        std::size_t fill_ = 0;
        bool ok_ = true;
        alignas(8) Unit unit_{};
    };

    // ---- records -------------------------------------------------------------------------------------

    /// What stands at `at` in the active area; nullopt: no record.
    std::optional<Record> record(std::uint32_t at) noexcept {
        Record r{.header = {}, .at = at, .name = {}};
        if (at + sizeof(Header) > area_bytes || !read(active_, at, std::as_writable_bytes(std::span(&r.header, 1))) ||
            r.header.name_size > r.name.size() || at + r.size() > area_bytes ||
            !read(active_, at + sizeof(Header), std::as_writable_bytes(std::span(r.name).first(r.header.name_size)))) {
            return std::nullopt;
        }
        return r;
    }

    /// Is the CRC of the record at `at` in `area` right?
    bool intact(std::uint32_t area, std::uint32_t at, const Record& r) noexcept {
        std::uint32_t crc = 0;
        std::uint32_t left = r.value_at() - r.at + r.header.value_size - sizeof r.header.crc;
        at += sizeof r.header.crc;
        while (left != 0) {
            std::array<std::byte, 64> part{};
            const std::uint32_t n = std::min<std::uint32_t>(left, part.size());
            if (!read(area, at, std::span(part).first(n))) {
                return false;
            }
            crc = crc32(std::span(part).first(n), crc);
            at += n;
            left -= n;
        }
        return crc == r.header.crc;
    }

    /// The newest record `name` behind `from`.
    std::optional<Record> newest(std::string_view name, std::uint32_t from) noexcept {
        std::optional<Record> found;
        while (from < end_) {
            const auto r = record(from);
            if (!r) {
                break;
            }
            if (r->name_view() == name) {
                found = r;
            }
            from += r->size();
        }
        return found;
    }
    std::optional<Record> find(std::string_view name) noexcept {
        const auto r = newest(name, first_record);
        return r && r->header.type != detail::NvsType::Deleted ? r : std::nullopt;
    }

    /// Calls f for the newest record of every key that is not deleted.
    template <class F>
    void for_each_record(F f) noexcept {
        for (std::uint32_t at = first_record; at < end_;) {
            const auto r = record(at);
            if (!r) {
                return;
            }
            at += r->size();
            if (r->header.type != detail::NvsType::Deleted && !newest(r->name_view(), at)) {
                f(*r);
            }
        }
    }

    bool same_value(const Record& r, std::span<const std::byte> value) noexcept {
        if (r.header.value_size != value.size()) {
            return false;
        }
        for (std::uint32_t done = 0; done < value.size();) {
            std::array<std::byte, 64> part{};
            const std::size_t n = std::min<std::size_t>(part.size(), value.size() - done);
            if (!read(active_, r.value_at() + done, std::span(part).first(n)) ||
                !std::ranges::equal(std::span(part).first(n), value.subspan(done, n))) {
                return false;
            }
            done += static_cast<std::uint32_t>(n);
        }
        return true;
    }

    // ---- writing -------------------------------------------------------------------------------------

    NvsStatus write(std::string_view name, detail::NvsType type, std::span<const std::byte> value) noexcept {
        const auto old = find(name);
        if (old ? old->header.type == type && same_value(*old, value) : type == detail::NvsType::Deleted) {
            return NvsStatus::Ok;
        }
        if (value.size() > std::numeric_limits<std::uint16_t>::max()) {
            return NvsStatus::Full;
        }
        Record r{.header = {0, static_cast<std::uint16_t>(value.size()), type, static_cast<std::uint8_t>(name.size())}, .at = end_, .name = {}};
        std::ranges::copy(name, r.name.begin());
        const auto header = std::as_bytes(std::span(&r.header, 1));
        r.header.crc = crc32(value, crc32(std::as_bytes(std::span(name)), crc32(header.subspan(sizeof r.header.crc))));

        if (active_ != none && !closed_ && end_ + r.size() <= area_bytes) {
            if (program(active_, end_, r, value)) {
                end_ += r.size();
                return NvsStatus::Ok;
            }
            closed_ = true;
        }
        return move(r, value);
    }

    bool program(std::uint32_t area, std::uint32_t at, const Record& r, std::span<const std::byte> value) noexcept {
        Programmer p{*this, area, at};
        p.put(std::as_bytes(std::span(&r.header, 1)));
        p.put(std::as_bytes(std::span(r.name)).first(r.header.name_size));
        p.put(value);
        return p.finish() && intact(area, at, r);
    }

    /// The settings with `changed` into the other area.
    NvsStatus move(const Record& changed, std::span<const std::byte> value) noexcept {
        const bool keep = changed.header.type != detail::NvsType::Deleted;
        std::uint32_t needed = first_record + (keep ? changed.size() : 0);
        for_each_record([&](const Record& r) { needed += r.name_view() == changed.name_view() ? 0 : r.size(); });
        if (needed > area_bytes) {
            return NvsStatus::Full;
        }
        const std::uint32_t target = active_ == 0 ? 1 : 0;
        bool ok = true;
        for (std::uint32_t b = 0; b < area_blocks; ++b) {
            ok = ok && flash_.erase(target * area_blocks + b);
        }
        std::uint32_t at = first_record;
        for_each_record([&](const Record& r) {
            if (!ok || r.name_view() == changed.name_view()) {
                return;
            }
            Programmer p{*this, target, at};
            for (std::uint32_t done = 0; ok && done < r.size(); done += Flash::program_bytes) {
                Unit unit{};
                ok = read(active_, r.at + done, unit);
                p.put(unit);
            }
            ok = ok && p.finish() && intact(target, at, r);
            at += r.size();
        });
        if (ok && keep) {
            ok = program(target, at, changed, value);
            at += changed.size();
        }
        const AreaHeader header = AreaHeader::with(active_ == none ? 1 : sequence_ + 1);
        Programmer p{*this, target, 0};
        if (ok) {
            p.put(std::as_bytes(std::span(&header, 1)));
        }
        if (!ok || !p.finish()) {
            return NvsStatus::Flash;
        }
        active_ = target;
        sequence_ = header.sequence;
        end_ = at;
        closed_ = false;
        return NvsStatus::Ok;
    }

    Flash& flash_;
    std::uint32_t active_ = none;
    std::uint32_t sequence_ = 0;
    std::uint32_t end_ = 0;  ///< behind the last record
    bool closed_ = false;    ///< nothing more can be appended
};

}  // namespace rtos::storage
