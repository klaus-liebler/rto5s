// SPDX-License-Identifier: MIT
//
// Start-up animation "Factory in a box" (128 x 64 and larger, monochrome), computed frame by frame with
// rtos/display/render3d.hpp, so it costs a few KB of code instead of stored frames:
//
//   0.0 - 1.4 s  a box tumbles in from afar and settles
//   1.4 - 2.3 s  its lid swings open
//   2.1 - 3.2 s  a factory hall with a sawtooth roof and a chimney grows out of it
//   3.0 - 4.3 s  the box moves left, "Factory" / "in a box" slide in, the chimney smokes
//   until 6.0 s  held, the box turning slowly
//
//   for (t = 0; t < intro::seconds; t = elapsed) { canvas.clear(); intro::draw(canvas, font, t); flush; }
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <string_view>

#include "rtos/display/canvas.hpp"
#include "rtos/display/render3d.hpp"

namespace intro {

using namespace rtos::display;

inline constexpr float seconds = 6.0f;
inline constexpr float chimney_height = 3.1f;

namespace detail {

/// 0 before `t0`, 1 after `t1`, eased in between.
[[nodiscard]] inline float phase(float t, float t0, float t1) noexcept {
    return std::clamp((t - t0) / (t1 - t0), 0.f, 1.f);
}
[[nodiscard]] inline float ease_out(float x) noexcept { return 1.f - (1.f - x) * (1.f - x) * (1.f - x); }
/// Overshoots a little before settling (a lid that swings past and falls back).
[[nodiscard]] inline float ease_out_back(float x) noexcept {
    constexpr float c = 1.7f;
    const float y = x - 1.f;
    return 1.f + (c + 1.f) * y * y * y + c * y * y;
}

template <class Canvas>
void circle(Canvas& c, int cx, int cy, int r) noexcept {
    int x = r, y = 0, err = 1 - r;
    while (x >= y) {
        for (const auto [dx, dy] : std::array<std::array<int, 2>, 8>{
                 {{x, y}, {y, x}, {-y, x}, {-x, y}, {-x, -y}, {-y, -x}, {y, -x}, {x, -y}}}) {
            c.pixel(cx + dx, cy + dy);
        }
        ++y;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            --x;
            err += 2 * (y - x) + 1;
        }
    }
}

}  // namespace detail

/// Draws the frame at `t` seconds (the canvas cleared by the caller).
template <class Canvas>
void draw(Canvas& c, const Font& font, float t) noexcept {
    using namespace detail;
    constexpr float pi = std::numbers::pi_v<float>;
    const float w = static_cast<float>(c.width()), h = static_cast<float>(c.height());
    const float unit = std::min(w / 2.f, h) / 64.f;  // 1 on a 128 x 64 display

    // camera: from afar to close, spinning down to a three-quarter view, then aside for the title
    const float arrive = ease_out(phase(t, 0.f, 1.4f));
    const float aside = ease_out(phase(t, 3.0f, 3.7f));
    View v;
    v.distance = 40.f - 33.f * arrive;
    v.focal = 100.f * unit;
    v.yaw = 0.6f + 3.f * pi * (1.f - arrive) * (1.f - arrive) + 0.08f * std::sin(1.2f * std::max(0.f, t - 3.7f));
    v.pitch = -0.38f - 0.6f * (1.f - arrive);
    v.cx = w / 2.f + (w * 0.26f - w / 2.f) * aside;
    v.cy = h / 2.f + (8.f + 3.f * aside) * unit;  // the box low, room above for the lid

    // Three layers instead of one depth sort: the inside of the box (walls seen from inside, floor,
    // lid), what grows in it, then the outside of the box. The box is convex and the factory stands in
    // it, so this order is right from every view that looks down into it.
    using S = Scene<24>;
    S inner, factory, outer;
    factory.edges = Ink::Off;  // bright faces, dark edges: reads better than more lines
    View fv = v;
    fv.ambient = 0.45f;
    constexpr float rim = 0.4f;
    const Vec3 b000{-1, -1, -1}, b100{1, -1, -1}, b010{-1, rim, -1}, b110{1, rim, -1};
    const Vec3 b001{-1, -1, 1}, b101{1, -1, 1}, b011{-1, rim, 1}, b111{1, rim, 1};
    const auto wall = [&](Vec3 out, Vec3 a, Vec3 b, Vec3 c2, Vec3 d, int dark) {
        inner.quad_facing(v, out, a, b, c2, d, S::Back::Only, dark);
        outer.quad_facing(v, out, a, b, c2, d);
    };
    wall({0, 0, -1}, b000, b100, b110, b010, 3);
    wall({0, 0, 1}, b001, b101, b111, b011, 2);
    wall({-1, 0, 0}, b000, b001, b011, b010, 3);
    wall({1, 0, 0}, b100, b101, b111, b110, 3);
    wall({0, -1, 0}, b000, b100, b101, b001, 1);
    // the lid, hinged at the back edge of the rim
    const float lid = 2.9f * ease_out_back(phase(t, 1.4f, 2.3f));
    const Vec3 hinge{0, rim, 1};
    const auto open = [&](Vec3 p) { return rotate_x(p, lid, hinge); };
    (lid < 1.2f ? outer : inner)
        .quad_facing(v, rotate_x({0, 1, 0}, lid), open(b010), open(b110), open(b111), open(b011), S::Back::Dark, 4);

    // the factory grows out of the floor
    if (const float grow = ease_out(phase(t, 2.1f, 3.2f)); grow > 0.f) {
        const float floor = -0.98f;
        const auto up = [&](float y) { return floor + y * grow; };
        const float hall = 2.1f;
        factory.box(fv, {-0.8f, floor, -0.6f}, {0.45f, up(hall), 0.6f});
        // sawtooth roof: three teeth, the steep side to the right
        constexpr int teeth = 3;
        const float x0 = -0.8f, tooth = 1.25f / teeth, rise = 0.45f;
        for (int i = 0; i < teeth; ++i) {
            const float a = x0 + tooth * static_cast<float>(i), b = a + tooth;
            const Vec3 fl{a, up(hall), -0.6f}, fr{b, up(hall), -0.6f}, ft{b, up(hall + rise), -0.6f};
            const Vec3 bl{a, up(hall), 0.6f}, br{b, up(hall), 0.6f}, bt{b, up(hall + rise), 0.6f};
            factory.quad_facing(fv, {-rise, tooth, 0}, fl, ft, bt, bl);  // sloped glazing
            factory.quad_facing(fv, {1, 0, 0}, fr, ft, bt, br);          // steep side
            factory.triangle_facing(fv, {0, 0, -1}, fl, fr, ft);
            factory.triangle_facing(fv, {0, 0, 1}, bl, br, bt);
        }
        factory.box(fv, {0.55f, floor, -0.15f}, {0.8f, up(chimney_height), 0.1f});
    }
    inner.draw(c);
    factory.draw(c);
    outer.draw(c);

    // smoke from the chimney: rings that rise, drift and grow
    if (t > 3.1f) {
        const Vec3 chimney = v.to_view({0.675f, -0.98f + chimney_height, -0.025f});
        for (int i = 0; i < 4; ++i) {
            const float since = t - 3.1f - 0.45f * static_cast<float>(i);  // ring i leaves 0.45 s after ring i-1
            if (since < 0.f) {
                continue;
            }
            const float age = std::fmod(since, 1.8f);
            const Vec3 p = chimney + Vec3{0.3f * age, 0.35f * age, 0} * (1.f + 0.3f * age);
            circle(c, static_cast<int>(v.screen_x(p)), static_cast<int>(v.screen_y(p)),
                   std::max(1, static_cast<int>((1.f + 1.6f * age) * unit)));
        }
    }

    // the title slides in from the right
    const int text_x = std::min(static_cast<int>(w * 0.52f),
                                c.width() - 1 - std::max(font.text_width("Factory"), font.text_width("in a box")));
    const float in1 = ease_out(phase(t, 3.3f, 4.0f)), in2 = ease_out(phase(t, 3.6f, 4.3f));
    const int line = font.line_height;
    const int top = static_cast<int>(h / 2.f) - line;
    if (in1 > 0.f) {
        c.fill_rect(static_cast<int>(w + (text_x - 3 - w) * in1), top - 2, c.width(), 2 * line + 4, Ink::Off);
        c.text(font, static_cast<int>(w + (text_x - w) * in1), top, "Factory");
    }
    if (in2 > 0.f) {
        c.text(font, static_cast<int>(w + (text_x - w) * in2), top + line, "in a box");
    }
}

}  // namespace intro
