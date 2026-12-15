// SPDX-License-Identifier: MIT
// Update files for the tests (rtos/update/update_file.hpp): what the builder writes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

#include "rtos/update/sha256.hpp"
#include "rtos/update/update_file.hpp"

namespace test::update_file {

using namespace rtos::update;

inline CompatId compat(std::uint8_t v) {
    CompatId c{};
    c.fill(v);
    return c;
}

inline std::vector<std::byte> pattern(std::size_t n, std::uint8_t seed) {
    std::vector<std::byte> v(n);
    std::uint32_t x = seed * 2654435761u + 1;
    for (auto& b : v) {
        x = x * 1103515245u + 12345u;
        b = static_cast<std::byte>(x >> 16);
    }
    return v;
}

inline Digest sha(std::span<const std::byte> d) {
    Sha256 s;
    s.update(d);
    return s.finish().value();
}

struct Part {
    std::uint16_t type;
    std::vector<std::byte> data;
};

inline FirmwareInfo info(std::string_view product = "webmanager", std::string_view chip = "esp32s3", std::string_view version = "2.0") {
    FirmwareInfo i;
    set_text(i.product, product);
    set_text(i.chip, chip);
    set_text(i.version, version);
    set_text(i.date, "2026-12-15");
    return i;
}

inline Part info_part(const FirmwareInfo& i) {
    Part p{section::firmware_info, std::vector<std::byte>(sizeof i)};
    std::memcpy(p.data.data(), &i, sizeof i);
    return p;
}

/// An update file as the builder writes it.
inline std::vector<std::byte> make_file(const std::vector<Part>& parts, const CompatId& c, std::string_view target = "",
                                 Magic magic = rto5s_magic) {
    Header h{.magic = magic, .version = format_version, .section_count = static_cast<std::uint16_t>(parts.size()),
             .header_size = static_cast<std::uint32_t>(header_bytes + parts.size() * section_bytes), .compat = c,
             .created_unix = 1'765'800'000};
    set_text(h.target, target);
    set_text(h.label, "test");
    std::vector<std::byte> file(h.header_size);
    std::memcpy(file.data(), &h, sizeof h);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        Section s{.type = parts[i].type, .offset = static_cast<std::uint32_t>(file.size()),
                  .size = static_cast<std::uint32_t>(parts[i].data.size()), .sha256 = sha(parts[i].data)};
        std::memcpy(file.data() + header_bytes + i * section_bytes, &s, sizeof s);
        file.insert(file.end(), parts[i].data.begin(), parts[i].data.end());
    }
    return file;
}

}  // namespace test::update_file
