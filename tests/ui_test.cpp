// SPDX-License-Identifier: EUPL-1.2
//
// One-button UI: the button decoder, the menu with its editors, the dashboard's pages and grid, and the
// switching between them (rtos/ui).
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <span>
#include <vector>
#include <cstdint>
#include <string>
#include <string_view>

#include "rtos/display/canvas.hpp"
#include "rtos/display/fonts/display_symbols.hpp"
#include "rtos/display/fonts/font_sans_16.hpp"
#include "rtos/ui/button.hpp"
#include "rtos/ui/dashboard.hpp"
#include "rtos/ui/menu.hpp"
#include "rtos/ui/menu_lines.hpp"
#include "rtos/display/color.hpp"
#include "rtos/display/fonts/font_sans_30.hpp"
#include "rtos/ui/network_tile.hpp"
#include "rtos/ui/text.hpp"

namespace {

using namespace rtos::ui;
using rtos::display::Canvas;
using rtos::display::MonoFramebuffer;
using Fb = MonoFramebuffer<128, 64>;
const rtos::display::Font& font = rtos::display::fonts::sans_16::font;

// First test of the file: the basic one.
TEST(Ui, ButtonShortAndLong) {
    Button b;
    EXPECT_EQ(b.update(true, 0), ButtonEvent::None);
    EXPECT_EQ(b.update(true, 20), ButtonEvent::Pressed);
    EXPECT_EQ(b.update(true, 100), ButtonEvent::None);
    EXPECT_EQ(b.update(false, 150), ButtonEvent::None);  // bouncing: not yet stable
    EXPECT_EQ(b.update(false, 170), ButtonEvent::Short);
    EXPECT_EQ(b.update(true, 200), ButtonEvent::None);
    EXPECT_EQ(b.update(true, 220), ButtonEvent::Pressed);
    EXPECT_EQ(b.update(true, 619), ButtonEvent::None);
    EXPECT_EQ(b.update(true, 620), ButtonEvent::Long);  // while still held
    EXPECT_EQ(b.update(true, 900), ButtonEvent::None);  // once
    EXPECT_EQ(b.update(false, 950), ButtonEvent::None);
    EXPECT_EQ(b.update(false, 970), ButtonEvent::ReleasedLong);
}

TEST(Ui, ButtonIgnoresGlitches) {
    Button b;
    EXPECT_EQ(b.update(true, 0), ButtonEvent::None);
    EXPECT_EQ(b.update(false, 5), ButtonEvent::None);  // 5 ms spike
    for (std::uint32_t t = 10; t < 1000; t += 10) {
        EXPECT_EQ(b.update(false, t), ButtonEvent::None) << t;
    }
}

TEST(Ui, TextFormatsNumbers) {
    Text<32> t;
    t << "U " << fixed(12345, 3) << " V " << fixed(-5, 2) << ' ' << -42 << ' ' << fixed(7, 0);
    EXPECT_EQ(t.view(), "U 12.345 V -0.05 -42 7");
    Text<4> small{"ab\xc3\xa4x"};  // a 2-byte sequence does not fit after "ab" + 1 byte
    EXPECT_EQ(small.view(), "ab\xc3\xa4");
    Text<3> cut{"ab\xc3\xa4"};
    EXPECT_EQ(cut.view(), "ab");
}

struct Settings {
    bool dhcp = true;
    std::int32_t volume = 5;
    std::int32_t setpoint = 2150;  // 21.50
    std::uint8_t mode = 0;
    int restarts = 0;
    int changes = 0;
};

struct MenuFixture {
    Settings s;
    static constexpr std::array<std::string_view, 3> modes{"Auto", "Hand", "Aus"};
    BoolItem dhcp{"DHCP", s.dhcp, {[](void* c, bool) { ++static_cast<Settings*>(c)->changes; }, &s}};
    NumberItem volume{"Volume", s.volume, {.min = 0, .max = 6, .step = 2}};
    NumberItem setpoint{"Setpoint", s.setpoint, {.min = 1500, .max = 3000, .step = 50, .decimals = 2, .unit = "\xc2\xb0" "C"}};
    ChoiceItem mode{"Mode", s.mode, modes};
    ConfirmItem restart{"Restart", {[](void* c) { ++static_cast<Settings*>(c)->restarts; }, &s}};
    InfoItem ip{"IP", {[](void*, Line& l) { l << "192.168.1.7"; }, nullptr}};
    std::array<Item*, 2> net_items{&dhcp, &ip};
    Folder net{"Network", net_items};
    std::array<Item*, 5> top{&net, &volume, &setpoint, &mode, &restart};
    Folder root{"Settings", top};
    Menu menu{root};
};

TEST(Ui, MenuWalksWithOneButton) {
    MenuFixture m;
    Menu& menu = m.menu;
    EXPECT_EQ(menu.selected(), 0u);
    menu.short_press();
    menu.short_press();
    menu.short_press();
    menu.short_press();
    menu.short_press();  // the "Back" line after the five items
    EXPECT_EQ(menu.selected(), 5u);
    menu.short_press();
    EXPECT_EQ(menu.selected(), 0u);  // wraps
    menu.long_press();               // open "Network"
    EXPECT_EQ(menu.depth(), 1u);
    EXPECT_EQ(menu.folder().name(), "Network");
    menu.short_press();
    menu.short_press();
    EXPECT_EQ(menu.long_press(), Menu::Result::Stay);  // "Back" in a sub folder
    EXPECT_EQ(menu.depth(), 0u);
    EXPECT_EQ(menu.selected(), 5u);                     // back on the parent's "Back" line
    EXPECT_EQ(menu.long_press(), Menu::Result::Exit);  // "Back" in the top folder leaves
}

TEST(Ui, EditorsChangeOnlyWhenTaken) {
    MenuFixture m;
    Menu& menu = m.menu;
    menu.long_press();  // Network
    menu.long_press();  // DHCP: edit
    EXPECT_TRUE(menu.editing());
    menu.short_press();  // toggle
    EXPECT_TRUE(m.s.dhcp);  // not yet taken
    menu.long_press();
    EXPECT_FALSE(m.s.dhcp);
    EXPECT_EQ(m.s.changes, 1);
    menu.long_press();  // edit again, take unchanged: no hook
    menu.long_press();
    EXPECT_EQ(m.s.changes, 1);

    menu.reset();
    menu.short_press();  // Volume 5 -> clamped into range, steps of 2, wraps at max
    menu.long_press();
    menu.short_press();  // 5 -> 7? no: max 6, 5 + 2 > 6 wraps to 0
    menu.long_press();
    EXPECT_EQ(m.s.volume, 0);
    menu.long_press();
    menu.short_press();
    menu.short_press();
    menu.short_press();
    menu.long_press();
    EXPECT_EQ(m.s.volume, 6);

    menu.short_press();  // Setpoint 21.50
    Line v;
    m.setpoint.value(v, menu.style());
    EXPECT_EQ(v.view(), "21.50 \xc2\xb0" "C");
    menu.short_press();  // Mode
    menu.long_press();
    menu.short_press();
    menu.short_press();
    menu.short_press();  // Auto -> Hand -> Aus -> Auto -> ...
    menu.short_press();
    menu.long_press();
    EXPECT_EQ(m.s.mode, 1);
}

TEST(Ui, ConfirmRunsOnlyAfterYes) {
    MenuFixture m;
    Menu& menu = m.menu;
    for (int i = 0; i < 4; ++i) menu.short_press();
    menu.long_press();  // Restart: "Sure? No"
    menu.long_press();
    EXPECT_EQ(m.s.restarts, 0);
    menu.long_press();
    menu.short_press();  // Yes
    menu.long_press();
    EXPECT_EQ(m.s.restarts, 1);
}

// the picture as text, for failure messages
std::string dump(const Fb& fb) {
    std::string s = "\n";
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 128; ++x) s += fb.get(x, y) ? '#' : '.';
        s += '\n';
    }
    return s;
}

TEST(Ui, MenuDrawsTheSelectedLineInverted) {
    MenuFixture m;
    Fb fb;
    Canvas c{fb};
    m.menu.short_press();  // "Volume" selected: second list line, rows 32..47
    m.menu.draw(c, font);
    EXPECT_TRUE(fb.get(0, 32) && fb.get(0, 47) && fb.get(126, 40)) << dump(fb);  // lit bar
    EXPECT_FALSE(fb.get(0, 16)) << dump(fb);                                      // first list line not selected
    // scrolled: with the 6th line ("Back") selected, three list lines show lines 3..5
    for (int i = 0; i < 4; ++i) m.menu.short_press();
    m.menu.draw(c, font);
    EXPECT_TRUE(fb.get(1, 56)) << dump(fb);  // the selection is the last visible line
}

TEST(Ui, DashboardPagesFollowTheDisplay) {
    EXPECT_EQ(grid_for(128, 64).per_screen(), 1);
    EXPECT_EQ(grid_for(240, 240).per_screen(), 4);
    EXPECT_EQ(grid_for(240, 135).per_screen(), 2);
    struct T final : Tile {
        T() : Tile("CPU", G_CPU) {}
        std::size_t rows() const override { return 2; }
        void row(std::size_t i, Line& l, Line& v) const override {
            l << (i == 0 ? "Temp" : "Load");
            v << (i == 0 ? "41 \xc2\xb0" "C" : "12 %");
        }
    } a, b, c5, d, e;
    std::array<Tile*, 5> tiles{&a, &b, &c5, &d, &e};
    Dashboard dash{tiles};
    EXPECT_EQ(dash.pages(grid_for(128, 64)), 5u);
    EXPECT_EQ(dash.pages(grid_for(240, 240)), 2u);
    Fb fb;
    Canvas c{fb};
    dash.draw(c, font);
    EXPECT_TRUE(fb.get(0, 0)) << dump(fb);    // filled title bar
    EXPECT_FALSE(fb.get(0, 20)) << dump(fb);  // value lines on dark
    dash.next_page(grid_for(128, 64));
    EXPECT_EQ(dash.page(), 1u);
}

TEST(Ui, ShortTurnsPagesLongOpensTheMenuTimeoutCloses) {
    MenuFixture m;
    struct T final : Tile {
        T() : Tile("x") {}
        std::size_t rows() const override { return 0; }
        void row(std::size_t, Line&, Line&) const override {}
    } a, b;
    std::array<Tile*, 2> tiles{&a, &b};
    Dashboard dash{tiles};
    Ui ui{dash, m.menu, grid_for(128, 64), 1000};
    EXPECT_TRUE(ui.update(ButtonEvent::Short, 10));
    EXPECT_EQ(dash.page(), 1u);
    EXPECT_FALSE(ui.update(ButtonEvent::Pressed, 20));
    EXPECT_TRUE(ui.update(ButtonEvent::Long, 30));
    EXPECT_EQ(ui.screen(), Ui::Screen::Menu);
    EXPECT_TRUE(ui.update(ButtonEvent::Long, 40));  // open Network
    EXPECT_TRUE(ui.update(ButtonEvent::Long, 50));  // edit DHCP
    EXPECT_TRUE(ui.update(ButtonEvent::Short, 60)); // toggle, not taken
    EXPECT_FALSE(ui.update(ButtonEvent::None, 1059));
    EXPECT_TRUE(ui.update(ButtonEvent::None, 1060)); // a second without a press: back to the dashboard
    EXPECT_EQ(ui.screen(), Ui::Screen::Dashboard);
    EXPECT_TRUE(m.s.dhcp);  // the edit was dropped
    EXPECT_FALSE(m.menu.editing());
}

struct FakeStack {
    struct If {
        bool link = false, claiming = false;
        rtos::net::Ipv4Address address{};
    };
    std::array<If, 2> ifs{};
    std::size_t count = 1;
    std::size_t interface_count() const noexcept { return count; }
    bool link_up(rtos::net::InterfaceId i) const noexcept { return ifs[i].link; }
    bool claiming(rtos::net::InterfaceId i) const noexcept { return ifs[i].claiming; }
    bool configured(rtos::net::InterfaceId i) const noexcept { return ifs[i].address.value != 0; }
    rtos::net::Ipv4Address local_address(rtos::net::InterfaceId i) const noexcept { return ifs[i].address; }
};

TEST(Ui, NetworkTileShowsTheAddresses) {
    FakeStack s;
    // The name as MdnsResponder::name() gives it, ".local" included: the tile showed "fcu.local.local"
    // because it appended ".local" to a name that already ended in it (display demo on the FCU).
    NetworkTile<FakeStack> tile{s, []() noexcept { return std::string_view{"fcu.local"}; }};
    const auto line = [&](std::size_t i) {
        Line l, v;
        tile.row(i, l, v);
        return std::string(l.view()) + "=" + std::string(v.view());
    };
    ASSERT_EQ(tile.rows(), 2u);
    EXPECT_EQ(line(0), "IP=no link");
    EXPECT_TRUE(tile.alert());
    s.ifs[0].link = true;
    EXPECT_EQ(line(0), "IP=DHCP ...");
    s.ifs[0].claiming = true;
    EXPECT_EQ(line(0), "IP=checking");
    s.ifs[0].claiming = false;
    s.ifs[0].address = rtos::net::Ipv4Address::from(192, 168, 250, 2);
    EXPECT_EQ(line(0), "IP=192.168.250.2");
    EXPECT_EQ(line(1), "Name=fcu.local");
    EXPECT_FALSE(tile.alert());
    s.count = 2;
    ASSERT_EQ(tile.rows(), 3u);
    EXPECT_EQ(line(0), "IP 1=192.168.250.2");
    EXPECT_EQ(line(1), "IP 2=no link");
    NetworkTile<FakeStack> nameless{s};
    EXPECT_EQ(nameless.rows(), 2u);
}


// ---- the menu through a line backend (menu_lines.hpp) -------------------------------------------

/// Records what the menu writes: "T" title, "L<i>" a list line, "S<top>[g]" a scroll (g: gliding).
struct LineLog {
    std::vector<std::string> calls;
    std::vector<std::string> texts = std::vector<std::string>(64);
    int rows() const { return 8; }
    bool title(const MenuLineText&) { return calls.push_back("T"), true; }
    bool line(std::size_t i, const MenuLineText& t) {
        texts[i] = std::string{t.left};
        return calls.push_back("L" + std::to_string(i)), true;
    }
    bool show(std::size_t top, bool glide) { return calls.push_back("S" + std::to_string(top) + (glide ? "g" : "")), true; }
    std::string take() {
        std::string r;
        for (const auto& c : calls) r += c + " ";
        calls.clear();
        return r;
    }
};

struct LongList {
    std::array<bool, 20> v{};
    std::array<std::string, 20> names;
    std::vector<BoolItem> items;
    std::array<Item*, 20> ptrs{};
    Folder folder{"Relays", ptrs};
    std::array<Item*, 1> top_ptrs{&folder};
    Folder root{"Settings", top_ptrs};
    Menu menu{root};
    LongList() {
        items.reserve(20);
        for (std::size_t i = 0; i < 20; ++i) {
            names[i] = "Relay " + std::to_string(i + 1);
            items.emplace_back(names[i], v[i]);
            ptrs[i] = &items[i];
        }
        menu.long_press();  // into "Relays"
    }
};

TEST(Ui, MenuWritesOnlyTheLinesThatChanged) {
    LongList m;
    LineLog w;
    ASSERT_TRUE(m.menu.render(w));
    EXPECT_EQ(w.take(), "T L0 L1 L2 L3 L4 L5 L6 S0 ");  // a new folder: everything
    EXPECT_EQ(w.texts[3], "Relay 4");
    ASSERT_TRUE(m.menu.render(w));
    EXPECT_EQ(w.take(), "T ");  // nothing changed (the title: the position)
    m.menu.short_press();
    ASSERT_TRUE(m.menu.render(w));
    EXPECT_EQ(w.take(), "L0 L1 T ");  // the selection moved
    for (int i = 0; i < 6; ++i) {
        m.menu.short_press();
    }
    ASSERT_TRUE(m.menu.render(w));
    EXPECT_EQ(w.take(), "L7 L1 L7 T S1g ");  // past the bottom: line 7 into its slot, then glide
    m.menu.short_press();
    ASSERT_TRUE(m.menu.render(w));
    EXPECT_EQ(w.take(), "L8 L7 L8 T S2g ");  // the new line first, then the picture glides
    for (int i = 0; i < 12; ++i) {
        m.menu.short_press();  // to "Back" (line 20)
    }
    ASSERT_TRUE(m.menu.render(w));
    (void)w.take();
    m.menu.short_press();  // wraps to the first line: a jump, everything anew
    ASSERT_TRUE(m.menu.render(w));
    EXPECT_EQ(w.take(), "T L0 L1 L2 L3 L4 L5 L6 S0 ");
    m.menu.long_press();  // edit Relay 1
    ASSERT_TRUE(m.menu.render(w));
    EXPECT_EQ(w.take(), "T L0 L1 L2 L3 L4 L5 L6 S0 ");
    m.menu.short_press();  // the value changes: its line only
    ASSERT_TRUE(m.menu.render(w));
    EXPECT_EQ(w.take(), "L0 ");
    m.menu.invalidate();
    ASSERT_TRUE(m.menu.render(w));
    EXPECT_EQ(w.calls.size(), 9u);
}

/// A panel of 240 x 320 frame memory rows with hardware scrolling, showing rows as the ST7789 does.
struct ScrollPanel {
    static inline std::vector<std::uint16_t> memory = std::vector<std::uint16_t>(240 * 320, 0);
    static inline int tfa = 0, vsa = 320, vsp = 0;
    static bool write_rows(int row, int rows, std::span<const std::byte> px) {
        for (std::size_t i = 0; i < static_cast<std::size_t>(240 * rows); ++i) {
            memory[static_cast<std::size_t>(row * 240) + i] =
                static_cast<std::uint16_t>(std::to_integer<int>(px[2 * i]) << 8 | std::to_integer<int>(px[2 * i + 1]));
        }
        return true;
    }
    static bool wait() { return true; }
    static bool define_scroll(std::uint16_t top, std::uint16_t bottom) { return tfa = top, vsa = 320 - top - bottom, true; }
    static bool scroll_to(std::uint16_t line) { return vsp = line, true; }
    /// Panel row y as shown (9.1.25: rows below TFA come from VSP on, wrapping in the scrolling area).
    static std::uint16_t shown(int x, int y) {
        const int m = y < tfa ? y : tfa + (vsp - tfa + (y - tfa)) % vsa;
        return memory[static_cast<std::size_t>(m * 240 + x)];
    }
};

TEST(Ui, TftLinesShowWhatTheCanvasMenuShows) {
    using Lines = TftMenuLines<ScrollPanel, 240, 240, 10>;
    const auto& f30 = rtos::display::fonts::sans_30::font;
    static Lines::Strip a, b;
    Lines lines{a, b, f30, nullptr};
    ASSERT_TRUE(lines.init());
    EXPECT_EQ(ScrollPanel::tfa, 30);
    EXPECT_EQ(ScrollPanel::vsa, 270);  // nine whole lines
    MenuFixture m;  // a short top folder: no scroll bar
    m.menu.short_press();
    ASSERT_TRUE(m.menu.render(lines));
    static rtos::display::Rgb565Framebuffer<240, 240> fb;
    fb.paper = rtos::display::rgb565(m.menu.theme.background);
    Canvas c{fb};
    m.menu.draw(c, f30);
    int differ = 0;
    for (int y = 30; y < 240; ++y) {  // the list (the title differs: position instead of a rule)
        for (int x = 0; x < 240; ++x) {
            differ += ScrollPanel::shown(x, y) != fb.color(x, y);
        }
    }
    EXPECT_EQ(differ, 0);
}

TEST(Ui, TftLinesGoIntoTheirRingSlot) {
    using Lines = TftMenuLines<ScrollPanel, 240, 240, 10>;
    const auto& f30 = rtos::display::fonts::sans_30::font;
    static Lines::Strip a, b;
    Lines lines{a, b, f30, nullptr};
    ASSERT_TRUE(lines.init());
    LongList m;
    ASSERT_TRUE(m.menu.render(lines));
    for (int i = 0; i < 15; ++i) {  // selection on line 15: lines 9 .. 15 shown
        m.menu.short_press();
        ASSERT_TRUE(m.menu.render(lines));
    }
    EXPECT_EQ(ScrollPanel::vsp, 30 + (9 % 9) * 30);
    // the selected line (15) is the last one shown, in the highlight colour
    const auto hl = rtos::display::rgb565(m.menu.theme.highlight);
    EXPECT_EQ(ScrollPanel::shown(1, 7 * 30 + 1), hl);
    EXPECT_EQ(ScrollPanel::memory[static_cast<std::size_t>((30 + (15 % 9) * 30 + 1) * 240 + 1)], hl);
    EXPECT_NE(ScrollPanel::shown(1, 6 * 30 + 1), hl);
}

}  // namespace
