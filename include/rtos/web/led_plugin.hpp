// SPDX-License-Identifier: MIT
//
// LED plugin (manager.hpp): the addressable LEDs of a device (rtos::led::Strip, or anything with its
// interface: concept LedTarget) from the web app - read and set a pixel's colour, brightness and
// pattern (web/protocol/led.cs).
//
//   rtos::led::Strip<Line, 1> strip;
//   rtos::web::LedPlugin<decltype(strip)> leds{strip, {&on_led_changed, nullptr}};
//   rtos::web::Manager<Server, WifiPlugin, SystemPlugin, decltype(leds)> manager{wifi, system, leds};
//
// Other ways to the same LEDs (OPC UA, Modbus, a button) set the strip themselves; the plugin's
// on_changed tells the application about a change from the web, so that it can mirror it (into
// its registers, for example). Runs in the network thread like every plugin: the strip must be
// owned by that thread.
#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/led/strip.hpp"
#include "rtos/web/manager.hpp"

namespace rtos::web {

template <class L>
concept LedTarget = requires(L& l, const L& cl, std::size_t i, const rtos::led::Pattern& p, std::uint8_t b) {
    { L::size() } -> std::convertible_to<std::size_t>;
    { l.animate(i, p, std::uint32_t{0}) } -> std::same_as<bool>;
    { cl.pattern(i) } -> std::convertible_to<const rtos::led::Pattern&>;
    { l.set_brightness(b) };
    { cl.brightness() } -> std::convertible_to<std::uint8_t>;
};

struct LedChanged {
    void (*fn)(void* context, std::size_t index) noexcept = nullptr;
    void* context = nullptr;
};

template <LedTarget Leds>
class LedPlugin {
public:
    static constexpr std::uint32_t flash_ms = 150;  ///< PatternKind.Flashes: one flash

    explicit LedPlugin(Leds& leds, LedChanged changed = {}) noexcept : leds_(leds), changed_(changed) {}

    bool on_message(Context&, WsProtocol::Responder& reply, std::span<const std::uint8_t> frame) noexcept {
        namespace lp = WsProtocol::led;
        const auto& h = reply.Request();
        if (h.namespaceId != lp::NAMESPACE_ID) {
            return false;
        }
        switch (h.messageTypeId) {
            case lp::RequestLed::TYPE_ID:
                WsProtocol::Dispatch(reply, frame.data(), frame.size(), lp::RequestLed::Decode,
                                     [&](WsProtocol::Responder& r, const lp::RequestLed::Payload& p) { answer(r, p.index); });
                return true;
            case lp::RequestSetLed::TYPE_ID:
                WsProtocol::Dispatch(reply, frame.data(), frame.size(), lp::RequestSetLed::Decode,
                                     [&](WsProtocol::Responder& r, const lp::RequestSetLed::Payload& p) { set(r, p); });
                return true;
            default: break;
        }
        reply.Error(WsProtocol::ErrorCode::UnknownMessage, "unknown led message");
        return true;
    }

    /// The pattern a RequestSetLed describes.
    [[nodiscard]] static rtos::led::Pattern pattern_of(const WsProtocol::led::RequestSetLed::Payload& p) noexcept {
        namespace lp = WsProtocol::led;
        const rtos::led::Rgb c{p.r, p.g, p.b};
        switch (p.pattern) {
            case lp::PatternKind::Blink: return rtos::led::Pattern::blink(c, p.periodMs, rtos::led::black, p.periodMs);
            case lp::PatternKind::Flashes: return rtos::led::Pattern::flashes(c, p.flashCount, p.periodMs, flash_ms);
            default: return rtos::led::Pattern::solid(c);
        }
    }

private:
    void set(WsProtocol::Responder& r, const WsProtocol::led::RequestSetLed::Payload& p) noexcept {
        if (p.index >= Leds::size()) {
            r.Error(WsProtocol::ErrorCode::Failed, "no such LED");
            return;
        }
        leds_.set_brightness(p.brightness);
        (void)leds_.animate(p.index, pattern_of(p), 0);
        if (changed_.fn != nullptr) {
            changed_.fn(changed_.context, p.index);
        }
        answer(r, p.index);
    }

    void answer(WsProtocol::Responder& r, std::uint8_t index) noexcept {
        namespace lp = WsProtocol::led;
        if (index >= Leds::size()) {
            r.Error(WsProtocol::ErrorCode::Failed, "no such LED");
            return;
        }
        const rtos::led::Pattern& p = leds_.pattern(index);
        lp::ResponseLed::Payload out{.index = index, .count = static_cast<std::uint8_t>(Leds::size()),
                                     .r = p.on.r, .g = p.on.g, .b = p.on.b, .brightness = leds_.brightness(),
                                     .pattern = lp::PatternKind::Solid, .periodMs = 0, .flashCount = 0};
        if (p.kind == rtos::led::Pattern::Kind::blink) {
            out.pattern = lp::PatternKind::Blink;
            out.periodMs = static_cast<std::uint16_t>(p.on_ms);
        } else if (p.kind == rtos::led::Pattern::Kind::flashes) {
            out.pattern = lp::PatternKind::Flashes;
            out.periodMs = static_cast<std::uint16_t>(p.off_ms);
            out.flashCount = p.count;
        }
        r.Send(lp::ResponseLed::Encode, out);
    }

    Leds& leds_;
    LedChanged changed_;
};

}  // namespace rtos::web
