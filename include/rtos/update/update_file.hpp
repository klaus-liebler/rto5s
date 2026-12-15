// SPDX-License-Identifier: MIT
//
// The update file of rto5s: one container for a firmware image, data packages, or both - the
// generalisation of sensact's station package (espidf-component-webmanager station_package.hh,
// same layout; only the magic differs, and it is a parameter):
//
//   Header (128 bytes) | Section[section_count] (48 bytes each) | section data (offset/size from
//   the start of the file, in ascending order, no overlap)
//
//   * target: the device the file is for (a node id; empty: any device of the product).
//   * compat_id: 32 bytes that bind packages to a firmware. A firmware provides one (the builder
//     hashes what firmware and packages share: protocol, configuration schema); a package carries
//     the one of the firmware it was built for. A file with a firmware section carries the new
//     firmware's id, and its other sections were built with it.
//   * Sections: firmware (the image for the firmware slots), firmware_info (name, version, date,
//     product, chip: what the device shows and checks), and section types from `app_section`
//     on that the application defines (sensact: web UI, station configuration).
//   * Every section carries its SHA-256; the header is not hashed (it is checked field by field).
//
// Constexpr checks only (host tests); the receiver (receiver.hpp) streams a file into the slots.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

namespace rtos::update {

using Magic = std::array<char, 8>;
inline constexpr Magic rto5s_magic{'R', 'T', 'O', '5', 'S', 'U', 'P', 'D'};
inline constexpr Magic sensact_magic{'S', 'N', 'S', 'C', 'T', 'P', 'K', 'G'};
inline constexpr std::uint16_t format_version = 1;
inline constexpr std::size_t max_sections = 8;
inline constexpr std::size_t header_bytes = 128;
inline constexpr std::size_t section_bytes = 48;
inline constexpr std::size_t max_table_bytes = header_bytes + max_sections * section_bytes;

using CompatId = std::array<std::uint8_t, 32>;
using Digest = std::array<std::uint8_t, 32>;

namespace section {
inline constexpr std::uint16_t firmware = 0x00F0;       ///< the image for the firmware slots
inline constexpr std::uint16_t firmware_info = 0x00F1;  ///< FirmwareInfo
inline constexpr std::uint16_t app_section = 0x0001;    ///< application types: 0x0001..0x00EF
// sensact's types (station_package.hh): 1 = web UI (index.html, Brotli), 2 = station configuration
}  // namespace section

/// The header as it is in the file (little endian, packed by layout: no padding).
struct Header {
    Magic magic{};
    std::uint16_t version = 0;
    std::uint16_t section_count = 0;
    std::uint32_t header_size = 0;  ///< 128 + section_count * 48
    std::array<char, 32> target{};  ///< node id, zero padded; empty: any device
    CompatId compat{};
    std::uint64_t created_unix = 0;
    std::array<char, 40> label{};  ///< readable description, zero padded
};
static_assert(sizeof(Header) == header_bytes);

struct Section {
    std::uint16_t type = 0;
    std::uint16_t reserved = 0;
    std::uint32_t offset = 0;
    std::uint32_t size = 0;
    std::uint32_t reserved2 = 0;
    Digest sha256{};
};
static_assert(sizeof(Section) == section_bytes);

/// Section firmware_info: what a firmware image is (shown in the web app, checked before writing).
struct FirmwareInfo {
    std::array<char, 32> product{};  ///< must equal the running firmware's product
    std::array<char, 32> version{};
    std::array<char, 24> date{};
    std::array<char, 16> chip{};  ///< must equal the running chip ("esp32s3", "stm32h743")
};
static_assert(sizeof(FirmwareInfo) == 104);

enum class Check : std::uint8_t {
    ok,
    bad_magic,
    bad_version,
    bad_layout,
    wrong_target,
    wrong_compat,   ///< a package for another firmware
    wrong_product,  ///< a firmware for another product or chip
    too_large,      ///< a section does not fit its slot
    bad_digest,     ///< a section's SHA-256
    flash_error,
    no_firmware_slots,
    no_package_slots,
    aborted,
};

[[nodiscard]] constexpr std::string_view message(Check c) noexcept {
    switch (c) {
        case Check::ok: return "ok";
        case Check::bad_magic: return "not an update file";
        case Check::bad_version: return "update file format not supported by this firmware";
        case Check::bad_layout: return "update file damaged (header or section table)";
        case Check::wrong_target: return "update file is for another device";
        case Check::wrong_compat: return "package does not fit this firmware: build package and firmware together";
        case Check::wrong_product: return "firmware is for another product or chip";
        case Check::too_large: return "a section is larger than its slot";
        case Check::bad_digest: return "checksum wrong: file damaged in transfer";
        case Check::flash_error: return "flash write failed";
        case Check::no_firmware_slots: return "this device takes no firmware updates";
        case Check::no_package_slots: return "this device takes no packages";
        case Check::aborted: return "upload aborted";
    }
    return "?";
}

/// A fixed-size, zero-padded text field as a string_view (up to the first zero).
template <std::size_t N>
[[nodiscard]] constexpr std::string_view text(const std::array<char, N>& a) noexcept {
    return {a.data(), static_cast<std::size_t>(std::find(a.begin(), a.end(), '\0') - a.begin())};
}
template <std::size_t N>
constexpr void set_text(std::array<char, N>& a, std::string_view s) noexcept {
    a.fill('\0');
    std::copy_n(s.begin(), std::min(s.size(), N), a.begin());
}

/// What the device expects of a file.
struct Expectation {
    Magic magic = rto5s_magic;
    std::string_view target;  ///< this device's node id (a file with an empty target fits too)
    CompatId compat{};        ///< the running firmware's
    std::uint32_t max_firmware = 0;  ///< bytes of a firmware slot (0: no firmware slots)
    std::uint32_t max_package = 0;   ///< bytes of a package slot's section data (0: no package slots)
};

struct Table {
    Header header{};
    std::array<Section, max_sections> sections{};
    [[nodiscard]] std::span<const Section> list() const noexcept { return {sections.data(), header.section_count}; }
    [[nodiscard]] const Section* find(std::uint16_t type) const noexcept {
        const auto l = list();
        const auto it = std::ranges::find(l, type, &Section::type);
        return it == l.end() ? nullptr : &*it;
    }
    [[nodiscard]] bool has_firmware() const noexcept { return find(section::firmware) != nullptr; }
    /// A section that goes into a package slot (everything but the firmware and its info).
    [[nodiscard]] static constexpr bool in_package(std::uint16_t type) noexcept {
        return type != section::firmware && type != section::firmware_info;
    }
    /// Bytes of the sections that go into a package slot.
    [[nodiscard]] std::uint32_t package_bytes() const noexcept {
        std::uint32_t n = 0;
        for (const Section& s : list()) {
            n += in_package(s.type) ? s.size : 0;
        }
        return n;
    }
    [[nodiscard]] bool has_package() const noexcept {
        return std::ranges::any_of(list(), [](const Section& s) { return in_package(s.type); });
    }
};

/// Reads the header from the first bytes of a file: the section count and the table's size, or
/// nothing if they are not plausible. `first` needs header_bytes.
[[nodiscard]] inline std::optional<Header> read_header(std::span<const std::byte> first) noexcept {
    if (first.size() < header_bytes) {
        return std::nullopt;
    }
    Header h;
    std::memcpy(&h, first.data(), sizeof h);
    return h;
}

/// Checks header and section table (not the digests: those come while the data streams).
[[nodiscard]] constexpr Check check(const Table& t, std::uint64_t file_size, const Expectation& e) noexcept {
    const Header& h = t.header;
    if (h.magic != e.magic) {
        return Check::bad_magic;
    }
    if (h.version != format_version) {
        return Check::bad_version;
    }
    if (h.section_count == 0 || h.section_count > max_sections ||
        h.header_size != header_bytes + h.section_count * section_bytes || h.header_size > file_size) {
        return Check::bad_layout;
    }
    std::uint64_t end = h.header_size;
    int firmware = 0, info = 0;
    for (const Section& s : t.list()) {
        if (s.offset < end || s.size == 0 || std::uint64_t{s.offset} + s.size > file_size) {
            return Check::bad_layout;  // ascending, no overlap, inside the file
        }
        end = std::uint64_t{s.offset} + s.size;
        firmware += s.type == section::firmware;
        info += s.type == section::firmware_info;
        if (s.type == 0 || (s.type > 0x00F1 && s.type < 0x0100) ||
            (s.type == section::firmware_info && s.size != sizeof(FirmwareInfo))) {
            return Check::bad_layout;
        }
    }
    if (firmware > 1 || info > 1 || (firmware == 1) != (info == 1)) {
        return Check::bad_layout;  // a firmware always with its info, and the other way round
    }
    const std::string_view target = text(h.target);
    if (!target.empty() && target != e.target) {
        return Check::wrong_target;
    }
    if (firmware == 0 && h.compat != e.compat) {
        return Check::wrong_compat;  // a package alone must fit the running firmware
    }
    if (firmware == 1 && e.max_firmware == 0) {
        return Check::no_firmware_slots;
    }
    if (t.has_package() && e.max_package == 0) {
        return Check::no_package_slots;
    }
    if (const Section* f = t.find(section::firmware); f != nullptr && f->size > e.max_firmware) {
        return Check::too_large;
    }
    if (t.has_package() && t.package_bytes() > e.max_package) {
        return Check::too_large;
    }
    return Check::ok;
}

}  // namespace rtos::update
