// SPDX-License-Identifier: EUPL-1.2
//
// One button is enough to operate a device: a short press steps on, a long press (held 400 ms) selects.
// Boards nearly always have one (the user/boot button of the Nucleo and ESP32 boards). The decoder is
// pure logic, fed with the pin level and the time:
//
//   rtos::ui::Button button;
//   ... every 10 ms or on the pin's EXTI interrupt and a timer:
//   switch (button.update(!Pin::read() /* active low */, now_ms)) {
//   case ButtonEvent::Short: ...  // released before 400 ms
//   case ButtonEvent::Long: ...   // reached 400 ms while still held (reacts without waiting for release)
//   default: break;
//   }
#pragma once

#include <cstdint>

namespace rtos::ui {

enum class ButtonEvent : std::uint8_t {
    None,
    Pressed,      ///< went down (debounced)
    Short,        ///< released before the long-press time
    Long,         ///< held for the long-press time: sent once while still held
    ReleasedLong, ///< released after a Long
};

struct ButtonTiming {
    std::uint32_t debounce_ms = 20;
    std::uint32_t long_ms = 400;
};

template <ButtonTiming T = {}>
class BasicButton {
public:
    /// `pressed`: the debounced input level, true while held. Returns at most one event per call.
    constexpr ButtonEvent update(bool pressed, std::uint32_t now_ms) noexcept {
        if (pressed != raw_) {
            raw_ = pressed;
            raw_since_ = now_ms;
        }
        if (raw_ != stable_ && now_ms - raw_since_ >= T.debounce_ms) {
            stable_ = raw_;
            if (stable_) {
                down_since_ = now_ms;
                long_sent_ = false;
                return ButtonEvent::Pressed;
            }
            return long_sent_ ? ButtonEvent::ReleasedLong : ButtonEvent::Short;
        }
        if (stable_ && !long_sent_ && now_ms - down_since_ >= T.long_ms) {
            long_sent_ = true;
            return ButtonEvent::Long;
        }
        return ButtonEvent::None;
    }

    [[nodiscard]] constexpr bool held() const noexcept { return stable_; }

private:
    bool raw_ = false;
    bool stable_ = false;
    bool long_sent_ = false;
    std::uint32_t raw_since_ = 0;
    std::uint32_t down_since_ = 0;
};

using Button = BasicButton<>;

}  // namespace rtos::ui
