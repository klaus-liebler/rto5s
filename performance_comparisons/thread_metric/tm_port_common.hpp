// SPDX-License-Identifier: MIT
//
// What both Thread-Metric porting layers share: console output of the suite's printf, the
// software-pended test interrupt and the end of a run for emulation/run.py.
//
// A run stops after the first reporting period: the console then shows "TM RESULT: PASS", or
// "TM RESULT: FAIL" when the suite printed an ERROR line.
#pragma once

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "board/fcu.hpp"
#include "rtos/port/cortex_m/registers.hpp"
#include "board/chip.hpp"

extern "C" {
// the interrupt handlers of the two interrupt tests (only one is linked into an image)
[[gnu::weak]] void tm_interrupt_handler(void);
[[gnu::weak]] void tm_interrupt_preemption_handler(void);
}

namespace tm_port {

namespace cortex_m = rtos::port::cortex_m;
constexpr unsigned test_irq = static_cast<unsigned>(board::chip::Irq::TIM2);
constexpr unsigned test_irq_level = 6;  // below the kernel mask (5) of both kernels

inline void enable_test_irq(std::uint8_t nvic_priority) {
    cortex_m::nvic::ipr(test_irq) = nvic_priority;
    cortex_m::nvic::enable(test_irq);
}

inline void cause_interrupt() {
    cortex_m::nvic::pend(test_irq);
    __asm volatile("dsb \n isb" ::: "memory");  // taken here, like the SVC of the original
}

inline void run_test_interrupt() {
    if (tm_interrupt_handler != nullptr) {
        tm_interrupt_handler();
    } else if (tm_interrupt_preemption_handler != nullptr) {
        tm_interrupt_preemption_handler();
    }
}

/// The suite's report text (tm_printf), result lines are recognized line by line.
inline int write(const char* data, int length) {
    static bool failed = false;
    static bool done = false;
    static char line[160];
    static std::size_t used = 0;
    board::print(std::string_view{data, static_cast<std::size_t>(length)});
    for (int i = 0; i < length; ++i) {
        if (data[i] != '\n') {
            if (used < sizeof line) {
                line[used++] = data[i];
            }
            continue;
        }
        const std::string_view text{line, used};
        used = 0;
        if (text.find("ERROR") != std::string_view::npos) {
            failed = true;
        }
        if (!done && text.find("Time Period Total") != std::string_view::npos) {
            done = true;
            board::print(failed ? "TM RESULT: FAIL\n" : "TM RESULT: PASS\n");
        }
    }
    board::flush();
    return length;
}

/// printf of the suite: formatted on the caller's stack, no heap.
inline int vprint(const char* format, std::va_list args) {
    char text[160];
    const int length = std::vsnprintf(text, sizeof text, format, args);
    return length <= 0 ? length : write(text, length < static_cast<int>(sizeof text) ? length : static_cast<int>(sizeof text) - 1);
}

}  // namespace tm_port
