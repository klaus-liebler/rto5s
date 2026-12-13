// SPDX-License-Identifier: EUPL-1.2
//
// The device's state at a glance: tiles with a symbol, a title and a few "label  value" lines, like the
// overview of the FCU web app. How many tiles one screen shows follows from the display: a large one
// (both sides 200 pixels or more) shows four in a 2 x 2 grid, a wide one two side by side, a small one
// (128 x 64 OLED) one tile per page. A short press turns the page; Ui (below) opens the menu on a long
// press and returns to the dashboard when the menu is left or after a time without a press.
//
//   struct CpuTile final : rtos::ui::Tile {
//       CpuTile() : Tile("CPU", G_CPU) {}
//       std::size_t rows() const override { return 2; }
//       void row(std::size_t i, Line& label, Line& value) const override {
//           if (i == 0) { label << "Temp."; value << fixed(temp_centi, 1) << " \xc2\xb0" "C"; }
//           else        { label << "Last";  value << load_percent << " %"; }
//       }
//   };
//   std::array<rtos::ui::Tile*, 4> tiles{&status, &cpu, &supply, &network};
//   rtos::ui::Dashboard dashboard{tiles};
//   rtos::ui::Ui ui{dashboard, menu};
//   if (ui.update(button.update(pressed, now), now)) { ui.draw(canvas, font); driver.flush(fb); }
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/display/canvas.hpp"
#include "rtos/ui/button.hpp"
#include "rtos/ui/menu.hpp"
#include "rtos/ui/text.hpp"
#include "rtos/ui/theme.hpp"

namespace rtos::ui {

class Tile {
public:
    constexpr Tile(std::string_view title, std::string_view symbol = {}) noexcept : title_(title), symbol_(symbol) {}
    [[nodiscard]] constexpr std::string_view title() const noexcept { return title_; }
    [[nodiscard]] constexpr std::string_view symbol() const noexcept { return symbol_; }

    [[nodiscard]] virtual std::size_t rows() const = 0;
    virtual void row(std::size_t i, Line& label, Line& value) const = 0;
    /// Something needs attention: the tile's title is drawn as an outline instead of filled.
    [[nodiscard]] virtual bool alert() const { return false; }

protected:
    ~Tile() = default;

private:
    std::string_view title_;
    std::string_view symbol_;
};

/// Tiles per screen for a display of w x h pixels: {columns, rows}.
struct Grid {
    int columns;
    int rows;
    [[nodiscard]] constexpr int per_screen() const noexcept { return columns * rows; }
};
[[nodiscard]] constexpr Grid grid_for(int w, int h) noexcept { return {w >= 200 ? 2 : 1, h >= 200 ? 2 : 1}; }

class Dashboard {
public:
    constexpr explicit Dashboard(std::span<Tile* const> tiles) noexcept : tiles_(tiles) {}

    [[nodiscard]] constexpr std::size_t page() const noexcept { return page_; }
    [[nodiscard]] constexpr std::size_t pages(Grid g) const noexcept {
        const auto per = static_cast<std::size_t>(g.per_screen());
        return std::max<std::size_t>(1, (tiles_.size() + per - 1) / per);
    }
    constexpr void next_page(Grid g) noexcept { page_ = (page_ + 1) % pages(g); }
    constexpr void first_page() noexcept { page_ = 0; }

    /// Colours on a colour canvas (theme.hpp).
    Theme theme{};

    /// Draws the current page, tiles laid out as `grid_for` the canvas suggests.
    template <class Canvas>
    void draw(Canvas& c, const display::Font& f) {
        draw(c, f, grid_for(c.width(), c.height()));
    }
    /// The same with the grid given (one tile per page with a large font on a 240 x 240 display).
    template <class Canvas>
    void draw(Canvas& c, const display::Font& f, Grid g) {
        page_ = std::min(page_, pages(g) - 1);
        c.clear();
        const int tw = c.width() / g.columns, th = c.height() / g.rows;
        const std::size_t first = page_ * static_cast<std::size_t>(g.per_screen());
        for (int i = 0; i < g.per_screen() && first + static_cast<std::size_t>(i) < tiles_.size(); ++i) {
            const display::Rect r{i % g.columns * tw, i / g.columns * th, tw, th};
            tile(c, f, *tiles_[first + static_cast<std::size_t>(i)], r, g.per_screen() > 1,
                 theme.accent(first + static_cast<std::size_t>(i)));
        }
        if (pages(g) > 1) {  // page number in the top right corner of the screen's first title bar
            Line p;
            p << page_ + 1 << '/' << pages(g);
            const int w = f.text_width(p);
            pen(c, theme.text);  // in colour: the paper colour on the bar (Invert would mix colours)
            c.text_in(f, {tw - w - 2, 0, w, f.line_height}, p, Canvas::Align::Right,
                      display::ColorTarget<std::remove_cvref_t<decltype(c.target())>> ? display::Ink::Off
                                                                                       : display::Ink::Invert);
        }
    }

private:
    template <class Canvas>
    void tile(Canvas& c, const display::Font& f, const Tile& t, display::Rect r, bool framed, std::uint32_t accent) {
        using display::Ink;
        using Align = typename Canvas::Align;
        const int lh = f.line_height;
        const int inset = framed ? 2 : 0;
        if (framed) {
            pen(c, theme.frame);
            c.frame_rect(r.x, r.y, r.w - 1, r.h - 1);
        }
        const display::Rect inner{r.x + inset, r.y + inset, r.w - 2 * inset - (framed ? 1 : 0), r.h - 2 * inset - (framed ? 1 : 0)};
        // title bar: filled, or outlined when the tile needs attention
        pen(c, t.alert() ? theme.alert : accent);
        if (t.alert()) {
            c.frame_rect(inner.x, inner.y, inner.w, lh);
        } else {
            c.fill_rect(inner.x, inner.y, inner.w, lh);
        }
        const Ink title_ink = t.alert() ? Ink::On : Ink::Off;
        Line title;
        if (!t.symbol().empty()) {
            title << t.symbol() << ' ';
        }
        title << t.title();
        c.text_in(f, {inner.x + 2, inner.y, inner.w - 4, lh}, title, Align::Left, title_ink);
        const std::size_t fit = static_cast<std::size_t>(std::max(0, (inner.h - lh) / lh));
        for (std::size_t i = 0; i < std::min(fit, t.rows()); ++i) {
            Line label, value;
            t.row(i, label, value);
            const int y = inner.y + lh * static_cast<int>(i + 1);
            const int vw = f.text_width(value);
            pen(c, theme.label);
            c.text_in(f, {inner.x + 1, y, inner.w - vw - 4, lh}, label, Align::Left);
            pen(c, theme.text);
            c.text_in(f, {inner.x + inner.w - vw - 1, y, vw, lh}, value, Align::Right);
        }
    }

    std::span<Tile* const> tiles_;
    std::size_t page_ = 0;
};

/// Dashboard and menu behind one button.
class Ui {
public:
    enum class Screen : std::uint8_t { Dashboard, Menu };

    constexpr Ui(Dashboard& d, Menu& m, Grid grid, std::uint32_t menu_timeout_ms = 60'000) noexcept
        : dashboard_(d), menu_(m), grid_(grid), timeout_ms_(menu_timeout_ms) {}

    /// Handles a button event at `now_ms`; true if the screen must be redrawn.
    bool update(ButtonEvent e, std::uint32_t now_ms) {
        if (e == ButtonEvent::Short || e == ButtonEvent::Long) {
            last_press_ = now_ms;
        }
        if (screen_ == Screen::Dashboard) {
            if (e == ButtonEvent::Short) {
                dashboard_.next_page(grid_);
                return true;
            }
            if (e == ButtonEvent::Long) {
                menu_.reset();
                screen_ = Screen::Menu;
                return true;
            }
            return false;
        }
        if (e == ButtonEvent::Short || e == ButtonEvent::Long) {
            if (menu_.press(e) == Menu::Result::Exit) {
                screen_ = Screen::Dashboard;
            }
            return true;
        }
        if (now_ms - last_press_ >= timeout_ms_) {  // nobody there: leave without taking an edit
            menu_.reset();
            screen_ = Screen::Dashboard;
            return true;
        }
        return false;
    }

    [[nodiscard]] constexpr Screen screen() const noexcept { return screen_; }

    template <class Canvas>
    void draw(Canvas& c, const display::Font& f) {
        if (screen_ == Screen::Menu) {
            menu_.draw(c, f);
        } else {
            dashboard_.draw(c, f, grid_);
        }
    }

private:
    Dashboard& dashboard_;
    Menu& menu_;
    Grid grid_;
    std::uint32_t timeout_ms_;
    Screen screen_ = Screen::Dashboard;
    std::uint32_t last_press_ = 0;
};

}  // namespace rtos::ui
