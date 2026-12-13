// SPDX-License-Identifier: EUPL-1.2
//
// Small 3D scenes: flat-shaded polygons, painter's algorithm. On a monochrome display brightness is
// ordered (4 x 4 Bayer) dithering; on a colour one (color.hpp) every polygon has its colour (`paint`
// when it was added), scaled by its brightness. Enough for a start-up animation; no depth buffer, no
// textures.
//
//   Scene<64> scene;
//   const View view{.yaw = 0.6f, .pitch = -0.4f, .distance = 5.f, .focal = 60.f, .cx = 64.f, .cy = 32.f};
//   scene.quad(view, {-1, -1, -1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1});  // shaded by its normal
//   scene.draw(canvas);                                                  // far to near
//
// World: x right, y up, z away from the viewer. The view turns the world by yaw (about y), then by pitch
// (about x), and looks at it from `distance` along -z.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "rtos/display/canvas.hpp"
#include "rtos/display/color.hpp"

namespace rtos::display {

struct Vec3 {
    float x = 0, y = 0, z = 0;
    constexpr Vec3 operator+(Vec3 o) const noexcept { return {x + o.x, y + o.y, z + o.z}; }
    constexpr Vec3 operator-(Vec3 o) const noexcept { return {x - o.x, y - o.y, z - o.z}; }
    constexpr Vec3 operator*(float s) const noexcept { return {x * s, y * s, z * s}; }
};
[[nodiscard]] constexpr float dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
[[nodiscard]] constexpr Vec3 cross(Vec3 a, Vec3 b) noexcept {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
[[nodiscard]] inline Vec3 normalize(Vec3 v) noexcept {
    const float l = std::sqrt(dot(v, v));
    return l > 0 ? v * (1.f / l) : v;
}
/// `v` turned by `a` radians about the axis through `pivot` parallel to x.
[[nodiscard]] inline Vec3 rotate_x(Vec3 v, float a, Vec3 pivot = {}) noexcept {
    const Vec3 r = v - pivot;
    const float c = std::cos(a), s = std::sin(a);
    return Vec3{r.x, r.y * c - r.z * s, r.y * s + r.z * c} + pivot;
}
/// `v` turned by `a` radians about the axis through `pivot` parallel to y.
[[nodiscard]] inline Vec3 rotate_y(Vec3 v, float a, Vec3 pivot = {}) noexcept {
    const Vec3 r = v - pivot;
    const float c = std::cos(a), s = std::sin(a);
    return Vec3{r.x * c + r.z * s, r.y, -r.x * s + r.z * c} + pivot;
}

/// Brightness 0 (dark) .. 16 (lit): pixel (x, y) is lit if the level exceeds its Bayer threshold.
[[nodiscard]] constexpr bool dither(int level, int x, int y) noexcept {
    constexpr std::array<std::uint8_t, 16> bayer{0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
    return level > bayer[static_cast<std::size_t>((y & 3) * 4 + (x & 3))];
}

/// A convex polygon in screen coordinates, filled with dithered brightness `level` (dark pixels are
/// drawn dark: later polygons cover earlier ones). Pixel centres inside the polygon are filled, in
/// rows `row_from` .. `row_to` only (a band of the display: draw_list.hpp). A canvas that keeps
/// elements (`c.convex()`, a DrawList) records the polygon instead.
template <class Canvas, std::size_t N>
constexpr void fill_convex(Canvas& c, const std::array<float, N>& xs, const std::array<float, N>& ys, std::size_t n,
                           int level, int row_from = 0, int row_to = 0x7FFF) noexcept {
    contract_assert(n >= 3 && n <= N);
    if constexpr (requires { c.convex(xs, ys, n, level); }) {
        c.convex(xs, ys, n, level);
        return;
    }
    float top = ys[0], bottom = ys[0];
    for (std::size_t i = 1; i < n; ++i) {
        top = std::min(top, ys[i]);
        bottom = std::max(bottom, ys[i]);
    }
    const int y0 = std::max({0, row_from, static_cast<int>(std::ceil(top - 0.5f))});
    const int y1 = std::min({c.height() - 1, row_to, static_cast<int>(std::floor(bottom - 0.5f))});
    for (int y = y0; y <= y1; ++y) {
        const float sy = static_cast<float>(y) + 0.5f;
        float left = 1e9f, right = -1e9f;
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t j = (i + 1) % n;
            const float ya = ys[i], yb = ys[j];
            if ((sy < ya) == (sy < yb)) {
                continue;  // the edge does not cross this row
            }
            const float x = xs[i] + (sy - ya) * (xs[j] - xs[i]) / (yb - ya);
            left = std::min(left, x);
            right = std::max(right, x);
        }
        const int x0 = std::max(0, static_cast<int>(std::ceil(left - 0.5f)));
        const int x1 = std::min(c.width() - 1, static_cast<int>(std::floor(right - 0.5f)));
        for (int x = x0; x <= x1; ++x) {
            c.pixel(x, y, dither(level, x, y) ? Ink::On : Ink::Off);
        }
    }
}

/// A line (Bresenham) between two screen points (recorded by a canvas that keeps elements).
template <class Canvas>
constexpr void line(Canvas& c, int x0, int y0, int x1, int y1, Ink ink = Ink::On) noexcept {
    if constexpr (requires { c.line(x0, y0, x1, y1, ink); }) {
        c.line(x0, y0, x1, y1, ink);
        return;
    }
    const int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    const int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        c.pixel(x0, y0, ink);
        if (x0 == x1 && y0 == y1) {
            return;
        }
        const int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

/// Camera and lighting of a scene.
struct View {
    float yaw = 0;          ///< turn of the world about y (radians)
    float pitch = 0;        ///< then about x; negative: looking down on it
    float distance = 5;     ///< from the viewer to the world's origin
    float focal = 60;       ///< pixels per unit at distance 1
    float cx = 64, cy = 32; ///< screen position of the world's origin
    Vec3 light = normalize(Vec3{-0.5f, 0.8f, -0.6f});  ///< towards the light, in view space
    float ambient = 0.15f;  ///< brightness of a face turned away from the light

    /// World point in view space (z: depth, away from the viewer).
    [[nodiscard]] Vec3 to_view(Vec3 p) const noexcept {
        const Vec3 v = rotate_x(rotate_y(p, yaw), pitch);
        return {v.x, v.y, v.z + distance};
    }
    /// Screen x/y of a view-space point.
    [[nodiscard]] float screen_x(Vec3 v) const noexcept { return cx + v.x * focal / v.z; }
    [[nodiscard]] float screen_y(Vec3 v) const noexcept { return cy - v.y * focal / v.z; }
};

/// Up to `Capacity` polygons of up to four corners, drawn far to near.
template <std::size_t Capacity>
class Scene {
public:
    /// How a polygon's back (seen from behind) is drawn: not at all, dark, or dark and its front not
    /// at all (to draw the inside of an open box before what is in it and its outside after).
    enum class Back : std::uint8_t { Hide, Dark, Only };

    void clear() noexcept { count_ = 0; }
    [[nodiscard]] std::size_t size() const noexcept { return count_; }

    /// A flat quad (corners in order); counter-clockwise as seen from its front. Lambert-shaded; seen
    /// from behind it is hidden or drawn dark (`back_level`), e.g. the inside of an open box.
    void quad(const View& v, Vec3 a, Vec3 b, Vec3 c, Vec3 d, Back back = Back::Hide, int back_level = 2,
              bool outline = true) noexcept {
        polygon(v, std::array{a, b, c, d}, 4, back, back_level, outline);
    }
    void triangle(const View& v, Vec3 a, Vec3 b, Vec3 c, Back back = Back::Hide, int back_level = 2,
                  bool outline = true) noexcept {
        polygon(v, std::array{a, b, c, c}, 3, back, back_level, outline);
    }

    /// The same with the corners in either order: `outward` (world space) says where its front looks.
    void quad_facing(const View& v, Vec3 outward, Vec3 a, Vec3 b, Vec3 c, Vec3 d, Back back = Back::Hide,
                     int back_level = 2, bool outline = true) noexcept {
        if (dot(cross(c - a, b - a), outward) < 0) {
            quad(v, d, c, b, a, back, back_level, outline);
        } else {
            quad(v, a, b, c, d, back, back_level, outline);
        }
    }
    void triangle_facing(const View& v, Vec3 outward, Vec3 a, Vec3 b, Vec3 c, Back back = Back::Hide,
                         int back_level = 2, bool outline = true) noexcept {
        if (dot(cross(c - a, b - a), outward) < 0) {
            triangle(v, c, b, a, back, back_level, outline);
        } else {
            triangle(v, a, b, c, back, back_level, outline);
        }
    }

    /// An axis-aligned box from `lo` to `hi`: its six faces, seen from outside.
    void box(const View& v, Vec3 lo, Vec3 hi) noexcept {
        const auto corner = [&](int i) { return Vec3{(i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y, (i & 4) ? hi.z : lo.z}; };
        quad_facing(v, {-1, 0, 0}, corner(0), corner(2), corner(6), corner(4));
        quad_facing(v, {1, 0, 0}, corner(1), corner(3), corner(7), corner(5));
        quad_facing(v, {0, -1, 0}, corner(0), corner(1), corner(5), corner(4));
        quad_facing(v, {0, 1, 0}, corner(2), corner(3), corner(7), corner(6));
        quad_facing(v, {0, 0, -1}, corner(0), corner(1), corner(3), corner(2));
        quad_facing(v, {0, 0, 1}, corner(4), corner(5), corner(7), corner(6));
    }

    /// Ink of the outlines (lit; dark separates bright faces better). In colour: the face's colour
    /// lighter (On) or darker (Off).
    Ink edges = Ink::On;
    /// Colour (0xRRGGBB) of the polygons added from now on; only a colour display shows it.
    std::uint32_t paint = 0xFFFFFF;

    /// Draws every polygon, the farthest first, each with an outline in `edges` if it asked for one.
    template <class Canvas>
    void draw(Canvas& c) noexcept {
        std::array<std::uint16_t, Capacity> order;
        for (std::size_t i = 0; i < count_; ++i) {
            order[i] = static_cast<std::uint16_t>(i);
        }
        std::sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(count_),
                  [&](std::uint16_t a, std::uint16_t b) { return polys_[a].depth > polys_[b].depth; });
        constexpr bool color = requires { requires ColorTarget<std::remove_cvref_t<decltype(c.target())>>; };
        std::uint16_t saved_pen = 0;
        if constexpr (color) {
            saved_pen = c.target().pen;
        }
        for (std::size_t k = 0; k < count_; ++k) {
            const Poly& p = polys_[order[k]];
            Ink edge_ink = edges;
            if constexpr (color) {
                c.target().pen = rgb565(p.rgb, p.bright);
                fill_convex(c, p.x, p.y, p.n, 16);
                c.target().pen = rgb565(p.rgb, edges == Ink::On ? std::min(1.f, p.bright + 0.35f) : 0.4f * p.bright);
                edge_ink = Ink::On;
            } else {
                fill_convex(c, p.x, p.y, p.n, p.level);
            }
            if (p.outline) {
                for (std::size_t i = 0; i < p.n; ++i) {
                    const std::size_t j = (i + 1) % p.n;
                    line(c, static_cast<int>(std::floor(p.x[i])), static_cast<int>(std::floor(p.y[i])),
                         static_cast<int>(std::floor(p.x[j])), static_cast<int>(std::floor(p.y[j])), edge_ink);
                }
            }
        }
        if constexpr (color) {
            c.target().pen = saved_pen;
        }
    }

private:
    struct Poly {
        std::array<float, 4> x, y;
        std::size_t n;
        float depth;
        int level;
        float bright;
        std::uint32_t rgb;
        bool outline;
    };

    void polygon(const View& v, const std::array<Vec3, 4>& w, std::size_t n, Back back, int back_level,
                 bool outline) noexcept {
        if (count_ == Capacity) {
            return;
        }
        std::array<Vec3, 4> p;
        float depth = 0;
        for (std::size_t i = 0; i < n; ++i) {
            p[i] = v.to_view(w[i]);
            if (p[i].z < 0.1f) {
                return;  // behind the viewer
            }
            depth += p[i].z;
        }
        // x right, y up, z away is left-handed: this cross product of a counter-clockwise polygon points
        // out of its front
        const Vec3 normal = normalize(cross(p[2] - p[0], p[1] - p[0]));
        const bool front = dot(normal, p[0]) < 0;  // facing the viewer (view looks along +z)
        float bright;
        if (front && back == Back::Only) {
            return;
        }
        if (front) {
            const float lit = std::max(0.f, dot(normal, v.light));
            bright = v.ambient + (1.f - v.ambient) * lit;
        } else if (back != Back::Hide) {
            bright = static_cast<float>(back_level) / 16.f;
        } else {
            return;
        }
        const int level = static_cast<int>(16.f * bright + 0.5f);
        Poly& q = polys_[count_++];
        for (std::size_t i = 0; i < n; ++i) {
            q.x[i] = v.screen_x(p[i]);
            q.y[i] = v.screen_y(p[i]);
        }
        q.n = n;
        q.depth = depth / static_cast<float>(n);
        q.level = std::clamp(level, 0, 16);
        q.bright = std::clamp(bright, 0.f, 1.f);
        q.rgb = paint;
        q.outline = outline;
    }

    std::array<Poly, Capacity> polys_{};
    std::size_t count_ = 0;
};

}  // namespace rtos::display
