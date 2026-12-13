// SPDX-License-Identifier: EUPL-1.2
//
// A sink (rtos/trace.hpp) that keeps every operation with copies of its texts.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "rtos/trace.hpp"

namespace test {

struct TraceLog {
    struct Entry {
        rtos::trace::Operation op;
        std::string text, detail;
    };
    std::vector<Entry> entries;

    rtos::trace::Sink sink() {
        return {this, [](void* self, const rtos::trace::Operation& op) noexcept {
                    static_cast<TraceLog*>(self)->entries.push_back({op, std::string(op.text), std::string(op.detail)});
                }};
    }
    /// The entries since the last call.
    std::vector<Entry> take() { return std::exchange(entries, {}); }
};

}  // namespace test
