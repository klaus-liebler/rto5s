// SPDX-License-Identifier: EUPL-1.2
// AFL++ harness: the JSON parser (rtos/json/json.hpp). Input: the text. An accepted text is walked
// completely, every value is read in every way, and each part must be accepted on its own.
#include <array>
#include <vector>

#include "fuzz_main.hpp"
#include "rtos/json/json.hpp"

namespace json = rtos::json;

namespace {

void walk(const json::Value v) {
    std::array<char, 16> text{};
    (void)v.string(text);
    (void)v.boolean();
    (void)v.integer<std::int16_t>();
    (void)v.integer<std::uint64_t>();
    (void)v.number();
    for (const json::Member m : v.members()) {
        if (m.name.kind() != json::Kind::String) __builtin_trap();
        (void)m.name.string(text);
        walk(m.value);
    }
    for (const json::Value e : v.elements()) {
        walk(e);
    }
}

}  // namespace

void fuzz_one(std::span<const std::uint8_t> input) {
    const std::vector<char> exact(input.begin(), input.end());  // its end is the end of the buffer (ASan)
    const auto v = json::parse({exact.data(), exact.size()});
    if (!v) return;
    walk(*v);
    const auto again = json::parse(v->text());
    if (!again || again->text() != v->text()) __builtin_trap();
}
