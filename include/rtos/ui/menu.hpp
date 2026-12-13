// SPDX-License-Identifier: EUPL-1.2
//
// A settings menu for one button (rtos/ui/button.hpp): in a list a short press moves to the next line, a
// long press opens a folder, starts editing a value or runs an action; while editing a short press changes
// the value and a long press takes it. Every list ends in a "Back" line. Each kind of setting has its own
// editor: on/off (BoolItem), number with limits, step and decimal places (NumberItem), one of several
// (ChoiceItem), "are you sure?" (ConfirmItem); plus actions and live values (InfoItem).
//
//   bool dhcp = true;  std::int32_t volume = 5;  std::uint8_t mode = 0;
//   constexpr std::array<std::string_view, 3> modes{"Auto", "Hand", "Aus"};
//   rtos::ui::BoolItem    i_dhcp{"DHCP", dhcp};
//   rtos::ui::NumberItem  i_vol{"Lautstärke", volume, {.min = 0, .max = 10}};
//   rtos::ui::ChoiceItem  i_mode{"Betrieb", mode, modes};
//   std::array<rtos::ui::Item*, 3> top{&i_dhcp, &i_vol, &i_mode};
//   rtos::ui::Folder root{"Einstellungen", top};
//   rtos::ui::Menu menu{root};
//   menu.press(event);                      // ButtonEvent::Short / Long
//   menu.draw(canvas, font);                // the whole menu on a canvas (OLED)
//   menu.render(lines);                     // or: only the lines that changed (TFT: menu_lines.hpp)
//
// Values live in the application's variables; `changed` hooks tell it about a new value, e.g. to store it
// with rtos::storage::Nvs (NvsSave below). Nothing allocates; items are usually static objects.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/display/canvas.hpp"
#include "rtos/display/fonts/display_symbols.hpp"
#include "rtos/ui/button.hpp"
#include "rtos/ui/text.hpp"
#include "rtos/ui/theme.hpp"

namespace rtos::ui {

/// A callback without heap: a function and its context.
template <class... Args>
struct Hook {
    void (*fn)(void* ctx, Args...) = nullptr;
    void* ctx = nullptr;
    constexpr void operator()(Args... a) const {
        if (fn != nullptr) {
            fn(ctx, a...);
        }
    }
};

/// Stores a changed value with rtos::storage::Nvs (or anything with set(key, value)):
///   inline constexpr rtos::storage::NvsKey<std::int32_t> volume_key{"ui.volume", 5};
///   NvsSave save_volume{nvs, volume_key};
///   NumberItem i_vol{"Lautstärke", volume, {.min = 0, .max = 10}, save_volume.hook()};
template <class Store, template <class> class Key, class T>
struct NvsSave {
    Store& store;
    const Key<T>& key;
    [[nodiscard]] Hook<T> hook() noexcept {
        return {[](void* self, T v) {
                    auto* s = static_cast<NvsSave*>(self);
                    (void)s->store.set(s->key, v);
                },
                this};
    }
};

/// Texts and symbols of the menu (English by default; the symbols are those of the default font).
struct MenuStyle {
    std::string_view back = "Back";
    std::string_view yes = "Yes";
    std::string_view no = "No";
    std::string_view hint_change = "short: change";  ///< the hints have a line each
    std::string_view hint_take = "long: OK";
    std::string_view sure = "Sure?";
    std::string_view sym_back = G_ARROW_LEFT;
    std::string_view sym_folder = G_CHEVRON_RIGHT;
    std::string_view sym_on = G_CHECKBOX_ON;
    std::string_view sym_off = G_CHECKBOX;
    std::string_view sym_run = G_PLAY;
};

class Folder;

/// What a long press on a list line does.
enum class Activation : std::uint8_t { Nothing, Edit, Open };

class Item {
public:
    constexpr explicit Item(std::string_view name) noexcept : name_(name) {}
    [[nodiscard]] constexpr std::string_view name() const noexcept { return name_; }

    /// Right-hand side of the list line (current value, a symbol).
    virtual void value(Line& out, const MenuStyle& s) const { (void)out, (void)s; }
    virtual Activation activate() { return Activation::Nothing; }
    virtual Folder* folder() { return nullptr; }

    // editing (after Activation::Edit)
    virtual void begin_edit() {}
    virtual void step() {}
    virtual void edit_value(Line& out, const MenuStyle& s) const { value(out, s); }
    virtual void commit() {}

protected:
    ~Item() = default;

private:
    std::string_view name_;
};

class Folder final : public Item {
public:
    constexpr Folder(std::string_view name, std::span<Item* const> items) noexcept : Item(name), items_(items) {}
    void value(Line& out, const MenuStyle& s) const override { out << s.sym_folder; }
    Activation activate() override { return Activation::Open; }
    Folder* folder() override { return this; }
    [[nodiscard]] constexpr std::span<Item* const> items() const noexcept { return items_; }

private:
    std::span<Item* const> items_;
};

class BoolItem final : public Item {
public:
    constexpr BoolItem(std::string_view name, bool& v, Hook<bool> changed = {}) noexcept : Item(name), v_(v), changed_(changed) {}
    void value(Line& out, const MenuStyle& s) const override { out << (v_ ? s.sym_on : s.sym_off); }
    Activation activate() override { return Activation::Edit; }
    void begin_edit() override { tmp_ = v_; }
    void step() override { tmp_ = !tmp_; }
    void edit_value(Line& out, const MenuStyle& s) const override { out << (tmp_ ? s.sym_on : s.sym_off) << ' ' << (tmp_ ? s.yes : s.no); }
    void commit() override {
        if (tmp_ != v_) {
            v_ = tmp_;
            changed_(v_);
        }
    }

private:
    bool& v_;
    Hook<bool> changed_;
    bool tmp_ = false;
};

struct NumberRange {
    std::int32_t min = 0;
    std::int32_t max = 100;
    std::int32_t step = 1;
    std::uint8_t decimals = 0;  ///< fixed point: 2315 with 2 decimals is 23.15
    std::string_view unit = {};
};

/// A number; one button counts up by `step` and wraps from max to min.
class NumberItem final : public Item {
public:
    constexpr NumberItem(std::string_view name, std::int32_t& v, NumberRange r, Hook<std::int32_t> changed = {}) noexcept
        : Item(name), v_(v), r_(r), changed_(changed) {}
    void value(Line& out, const MenuStyle&) const override { show(out, v_); }
    Activation activate() override { return Activation::Edit; }
    void begin_edit() override { tmp_ = std::clamp(v_, r_.min, r_.max); }
    void step() override { tmp_ = tmp_ > r_.max - r_.step ? r_.min : tmp_ + r_.step; }
    void edit_value(Line& out, const MenuStyle&) const override { show(out, tmp_); }
    void commit() override {
        if (tmp_ != v_) {
            v_ = tmp_;
            changed_(v_);
        }
    }

private:
    void show(Line& out, std::int32_t v) const {
        out << fixed(v, r_.decimals);
        if (!r_.unit.empty()) {
            out << ' ' << r_.unit;
        }
    }
    std::int32_t& v_;
    NumberRange r_;
    Hook<std::int32_t> changed_;
    std::int32_t tmp_ = 0;
};

/// One of several named options (an enumeration): the index into `options`.
class ChoiceItem final : public Item {
public:
    constexpr ChoiceItem(std::string_view name, std::uint8_t& index, std::span<const std::string_view> options,
                         Hook<std::uint8_t> changed = {}) noexcept
        : Item(name), v_(index), options_(options), changed_(changed) {}
    void value(Line& out, const MenuStyle&) const override { out << label(v_); }
    Activation activate() override { return Activation::Edit; }
    void begin_edit() override { tmp_ = v_ < options_.size() ? v_ : 0; }
    void step() override { tmp_ = static_cast<std::uint8_t>((tmp_ + 1) % options_.size()); }
    void edit_value(Line& out, const MenuStyle&) const override { out << label(tmp_); }
    void commit() override {
        if (tmp_ != v_) {
            v_ = tmp_;
            changed_(v_);
        }
    }

private:
    [[nodiscard]] std::string_view label(std::uint8_t i) const { return i < options_.size() ? options_[i] : "?"; }
    std::uint8_t& v_;
    std::span<const std::string_view> options_;
    Hook<std::uint8_t> changed_;
    std::uint8_t tmp_ = 0;
};

/// Runs `run` on a long press.
class ActionItem final : public Item {
public:
    constexpr ActionItem(std::string_view name, Hook<> run) noexcept : Item(name), run_(run) {}
    void value(Line& out, const MenuStyle& s) const override { out << s.sym_run; }
    Activation activate() override {
        run_();
        return Activation::Nothing;
    }

private:
    Hook<> run_;
};

/// Runs `run` after "Sure? Yes" (restart, factory reset).
class ConfirmItem final : public Item {
public:
    constexpr ConfirmItem(std::string_view name, Hook<> run) noexcept : Item(name), run_(run) {}
    void value(Line& out, const MenuStyle& s) const override { out << s.sym_run; }
    Activation activate() override { return Activation::Edit; }
    void begin_edit() override { yes_ = false; }
    void step() override { yes_ = !yes_; }
    void edit_value(Line& out, const MenuStyle& s) const override { out << s.sure << ' ' << (yes_ ? s.yes : s.no); }
    void commit() override {
        if (yes_) {
            run_();
        }
    }

private:
    Hook<> run_;
    bool yes_ = false;
};

/// A value to look at (IP address, firmware version, a measurement), formatted when drawn.
class InfoItem final : public Item {
public:
    constexpr InfoItem(std::string_view name, Hook<Line&> format) noexcept : Item(name), format_(format) {}
    void value(Line& out, const MenuStyle&) const override { format_(out); }

private:
    Hook<Line&> format_;
};

/// One line of the menu as a line backend writes it (menu_lines.hpp): the name on the left, the value
/// or a symbol on the right (or one centred text), in colours 0xRRGGBB.
struct MenuLineText {
    std::string_view left;
    std::string_view right;
    bool center = false;
    std::uint32_t text = 0;        ///< left (and centred) text
    std::uint32_t value = 0;       ///< right text
    std::uint32_t background = 0;
};

/// A backend that keeps the menu's lines on the display itself (the frame memory of a TFT) and is told
/// exactly which line changed: `title()` the fixed top line, `line(i)` list line i (lines past the end:
/// empty), `show(top, glide)` scrolls the list so that line `top` comes first.
template <class W>
concept MenuLineWriter = requires(W& w, std::size_t i, const MenuLineText& t, bool b) {
    { w.rows() } -> std::convertible_to<int>;
    { w.title(t) } -> std::convertible_to<bool>;
    { w.line(i, t) } -> std::convertible_to<bool>;
    { w.show(i, b) } -> std::convertible_to<bool>;
};

class Menu {
public:
    static constexpr std::size_t max_depth = 6;

    enum class Result : std::uint8_t {
        Stay,  ///< still in the menu (redraw)
        Exit,  ///< "Back" in the top folder: leave the menu
    };

    constexpr explicit Menu(Folder& root, MenuStyle style = {}) noexcept : style_(style) { stack_[0] = {&root, 0, 0}; }

    /// Back to the top folder, first line, nothing being edited.
    constexpr void reset() noexcept {
        depth_ = 0;
        stack_[0].selected = stack_[0].top = 0;
        editing_ = nullptr;
    }

    Result press(ButtonEvent e) {
        if (e == ButtonEvent::Short) {
            return short_press();
        }
        if (e == ButtonEvent::Long) {
            return long_press();
        }
        return Result::Stay;
    }

    Result short_press() {
        if (editing_ != nullptr) {
            editing_->step();
            return Result::Stay;
        }
        Level& l = stack_[depth_];
        l.selected = (l.selected + 1) % lines(l);
        return Result::Stay;
    }

    Result long_press() {
        if (editing_ != nullptr) {
            editing_->commit();
            editing_ = nullptr;
            return Result::Stay;
        }
        Level& l = stack_[depth_];
        if (l.selected == l.folder->items().size()) {  // the "Back" line
            if (depth_ == 0) {
                reset();
                return Result::Exit;
            }
            --depth_;
            // back in the parent on its own "Back" line: one more long press leaves it too
            stack_[depth_].selected = lines(stack_[depth_]) - 1;
            return Result::Stay;
        }
        Item* item = l.folder->items()[l.selected];
        switch (item->activate()) {
        case Activation::Open:
            if (depth_ + 1 < max_depth) {
                stack_[++depth_] = {item->folder(), 0, 0};
            }
            break;
        case Activation::Edit:
            item->begin_edit();
            editing_ = item;
            break;
        case Activation::Nothing: break;
        }
        return Result::Stay;
    }

    [[nodiscard]] constexpr bool editing() const noexcept { return editing_ != nullptr; }
    [[nodiscard]] constexpr std::size_t depth() const noexcept { return depth_; }
    [[nodiscard]] constexpr std::size_t selected() const noexcept { return stack_[depth_].selected; }
    [[nodiscard]] constexpr const Folder& folder() const noexcept { return *stack_[depth_].folder; }
    [[nodiscard]] constexpr const MenuStyle& style() const noexcept { return style_; }

    /// Colours on a colour canvas (theme.hpp).
    Theme theme{};

    /// The list line shown first on a screen of `rows` lines (the title takes one), scrolled by whole
    /// lines so that the selection is visible - what draw() shows. A display that scrolls in hardware
    /// asks before drawing (a frame buffer ring: color.hpp). 0 while editing.
    constexpr std::size_t first_line(int rows) noexcept {
        if (editing_ != nullptr) {
            return 0;
        }
        Level& l = stack_[depth_];
        const std::size_t visible = static_cast<std::size_t>(std::max(1, rows - 1));
        if (l.selected < l.top) {
            l.top = l.selected;
        } else if (l.selected >= l.top + visible) {
            l.top = l.selected + 1 - visible;
        }
        return l.top;
    }

    /// The menu on the whole canvas: a title line, then the list (the selected line inverted), or the
    /// editor of the value being edited with a hint for the button.
    template <class Canvas>
    void draw(Canvas& c, const display::Font& f) {
        using display::Ink;
        using Align = typename Canvas::Align;
        const int lh = f.line_height;
        const int rows = c.height() / lh;
        c.clear();
        pen(c, theme.highlight);
        c.text_in(f, {0, 0, c.width(), lh}, editing_ != nullptr ? editing_->name() : folder().name(), Align::Left);
        c.fill_rect(0, lh - 1, c.width(), 1);
        if (editing_ != nullptr) {
            Line v;
            editing_->edit_value(v, style_);
            const int y = lh;
            c.fill_rect(0, y, c.width(), lh);
            c.text_in(f, {0, y, c.width(), lh}, v, Align::Center, Ink::Off);
            if (rows >= 4) {  // what the button does, one line each
                pen(c, theme.label);
                c.text_in(f, {0, (rows - 2) * lh, c.width(), lh}, style_.hint_change, Align::Left);
                c.text_in(f, {0, (rows - 1) * lh, c.width(), lh}, style_.hint_take, Align::Left);
            }
            return;
        }
        Level& l = stack_[depth_];
        const std::size_t visible = static_cast<std::size_t>(std::max(1, rows - 1));
        (void)first_line(rows);
        for (std::size_t i = 0; i < visible && l.top + i < lines(l); ++i) {
            const std::size_t line = l.top + i;
            const int y = lh * static_cast<int>(i + 1);
            const bool sel = line == l.selected;
            const Ink ink = sel ? Ink::Off : Ink::On;
            if (sel) {
                pen(c, theme.highlight);
                c.fill_rect(0, y, c.width(), lh);
            }
            pen(c, theme.text);
            const int pad = 2;
            if (line == l.folder->items().size()) {
                Line b;
                b << style_.sym_back << ' ' << style_.back;
                c.text_in(f, {pad, y, c.width() - 2 * pad, lh}, b, Align::Left, ink);
                continue;
            }
            const Item& item = *l.folder->items()[line];
            Line v;
            item.value(v, style_);
            const int vw = f.text_width(v);
            c.text_in(f, {pad, y, c.width() - 3 * pad - vw, lh}, item.name(), Align::Left, ink);
            pen(c, theme.value);
            c.text_in(f, {c.width() - pad - vw, y, vw, lh}, v, Align::Right, ink);
        }
        // scroll bar when the list is longer than the screen
        if (lines(l) > visible) {
            const int track = lh * static_cast<int>(visible);
            const int bar = std::max(3, track * static_cast<int>(visible) / static_cast<int>(lines(l)));
            const int pos = (track - bar) * static_cast<int>(l.top) / static_cast<int>(lines(l) - visible);
            pen(c, theme.label);
            c.fill_rect(c.width() - 1, lh + pos, 1, bar,
                        display::ColorTarget<std::remove_cvref_t<decltype(c.target())>> ? Ink::On : Ink::Invert);
        }
    }

    /// The menu through a line backend: only what changed is written - after a short press the line
    /// that loses the selection and the one that gets it, and when the list moves the line that comes
    /// into view (then the backend scrolls); everything only on a new folder or editor, or after
    /// invalidate(). False if the backend failed (all is written again next time).
    template <MenuLineWriter W>
    bool render(W& w) {
        const int rows = w.rows();
        const std::size_t visible = static_cast<std::size_t>(std::max(1, rows - 1));
        const std::size_t top = first_line(rows);
        const Level& l = stack_[depth_];
        const Shown now{l.folder, editing_, l.selected, top};
        bool ok = true;
        if (!shown_valid_ || now.folder != shown_.folder || now.editing != shown_.editing) {
            ok = full(w, now, visible);
        } else if (editing_ != nullptr) {
            ok = write_editor_value(w);  // a short press changed the value
        } else {
            const std::size_t old_top = shown_.top;
            const std::size_t moved = top > old_top ? top - old_top : old_top - top;
            if (moved > 1) {  // a jump (from "Back" to the first line): all lines anew
                ok = full(w, now, visible);
            } else {
                // the lines that come into view, into their place outside the picture
                const std::size_t from = top > old_top ? old_top + visible : top;
                const std::size_t to = top > old_top ? top + visible : old_top;
                for (std::size_t i = from; i < to; ++i) {
                    ok = write_list_line(w, i) && ok;
                }
                if (shown_.selected != l.selected) {
                    ok = write_list_line(w, shown_.selected) && write_list_line(w, l.selected) && ok;
                }
                ok = write_title(w) && ok;
                if (top != old_top) {
                    ok = w.show(top, moved == 1) && ok;
                }
            }
        }
        shown_ = now;
        shown_valid_ = ok;
        return ok;
    }
    /// The backend's display was drawn over (another screen): render() writes everything next time.
    constexpr void invalidate() noexcept { shown_valid_ = false; }

private:
    struct Shown {
        const Folder* folder = nullptr;
        const Item* editing = nullptr;
        std::size_t selected = 0;
        std::size_t top = 0;
    };

    template <class W>
    bool full(W& w, const Shown& now, std::size_t visible) {
        bool ok = write_title(w);
        if (editing_ != nullptr) {
            ok = write_editor_value(w) && ok;
            const int rows = w.rows();
            for (std::size_t i = 1; i < visible; ++i) {
                MenuLineText t = plain();
                if (rows >= 4 && i == visible - 2) {
                    t.left = style_.hint_change, t.text = theme.label;
                } else if (rows >= 4 && i == visible - 1) {
                    t.left = style_.hint_take, t.text = theme.label;
                }
                ok = w.line(i, t) && ok;
            }
            return w.show(0, false) && ok;
        }
        for (std::size_t i = now.top; i < now.top + visible; ++i) {
            ok = write_list_line(w, i) && ok;
        }
        return w.show(now.top, false) && ok;
    }

    [[nodiscard]] constexpr MenuLineText plain() const noexcept {
        MenuLineText t;
        t.text = theme.text, t.value = theme.value, t.background = theme.background;
        return t;
    }

    template <class W>
    bool write_title(W& w) {
        MenuLineText t = plain();
        t.text = t.value = theme.highlight;
        Line pos;
        if (editing_ != nullptr) {
            t.left = editing_->name();
        } else {
            t.left = folder().name();
            pos << (selected() + 1) << '/' << lines(stack_[depth_]);
            t.right = pos;
        }
        return w.title(t);
    }

    template <class W>
    bool write_editor_value(W& w) {
        Line v;
        editing_->edit_value(v, style_);
        MenuLineText t;
        t.left = v, t.center = true, t.text = t.value = theme.background, t.background = theme.highlight;
        return w.line(0, t);
    }

    template <class W>
    bool write_list_line(W& w, std::size_t i) {
        const Level& l = stack_[depth_];
        MenuLineText t = plain();
        Line back, v;
        if (i < lines(l)) {
            if (i == l.selected) {
                t.background = theme.highlight;
                t.text = t.value = theme.background;
            }
            if (i == l.folder->items().size()) {
                back << style_.sym_back << ' ' << style_.back;
                t.left = back;
            } else {
                const Item& item = *l.folder->items()[i];
                item.value(v, style_);
                t.left = item.name();
                t.right = v;
            }
        }
        return w.line(i, t);
    }

    struct Level {
        Folder* folder = nullptr;
        std::size_t selected = 0;
        std::size_t top = 0;
    };
    [[nodiscard]] static constexpr std::size_t lines(const Level& l) noexcept { return l.folder->items().size() + 1; }

    MenuStyle style_;
    std::array<Level, max_depth> stack_{};
    std::size_t depth_ = 0;
    Item* editing_ = nullptr;
    Shown shown_{};
    bool shown_valid_ = false;
};

}  // namespace rtos::ui
