// SPDX-License-Identifier: MIT
//
// Display demo for a NUCLEO-H743ZI(2) (preset nucleo-h743, h743_display_demo) or a NUCLEO-H563ZI
// (preset nucleo-h563, fcu_display_demo): an SSD1306 OLED (128 x 64, I2C) or, when none answers, an
// ST7789 TFT (240 x 240, SPI) with the one-button UI of rtos/ui - dashboard pages, settings menu - on
// the user button B1. The chip's part (I2C instance,
// pins) is target.hpp in stm32h743/ or stm32h563/; both Nucleo-144 boards wire the same pins.
// On the Factory Control Unit revision 3 (preset fcu-rev3, h743_fcu_display_demo) target.hpp in
// fcu_rev3/: only the ST7789 on the UEXT jack J15 (SPI4), no SSD1306 and no I2C (pins there).
//
//   OLED   VCC 3V3, GND, SCL -> PB8 (Arduino D15), SDA -> PB9 (Arduino D14): I2C1, 400 kHz.
//          Address 0x3C or 0x3D, whichever answers. The internal pull-ups are on as a fallback;
//          the usual modules bring their own.
//   TFT    ST7789 240 x 240 without CS pin, in colour, the menu list scrolled in hardware (used when no SSD1306 answers): VCC 3V3, GND, SCL -> PA5
//          (D13), SDA -> PB5 (D11), DC -> PD15 (D9), RES -> PD14 (D10), BLK open or 3V3. SPI1, mode 3,
//          12.5 MHz (st7789.hpp: why mode 3 without CS).
//   Button B1 USER on PC13 (UM2407; the board's default solder bridges). The level at start is taken
//          as "released", so the demo works whichever way round the board wires it.
//   Console USART3 on the ST-LINK VCP, 115200 Bd: start, the found display, every button event, the
//          network address.
//   Network the board's Ethernet: DHCP, after 10 s without a server the static fallback of the preset
//          (RTOS_NET_STATIC_FALLBACK), mDNS name "fcu" (fcu.local). The first dashboard page shows the
//          addresses.
//
// At start a 3D animation "Factory in a box" (intro.hpp, computed per frame; in colour on the TFT); a
// press skips it.
// Short press: next dashboard page, in the menu the next line or value. Long press (400 ms): menu,
// in the menu open / edit / take. The menu leaves by its "Back" line or after 60 s without a press.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>
#include <utility>

#include "board/chip.hpp"
#include "board/fcu.hpp"
#include "fcu_net_config.hpp"
#include "intro.hpp"
#include "rtos/devices/ssd1306.hpp"
#include "rtos/devices/st7789.hpp"
#include "rtos/display/canvas.hpp"
#include "rtos/display/color.hpp"
#include "rtos/display/draw_list.hpp"
#include "rtos/display/fonts/display_symbols.hpp"
#include "rtos/display/fonts/font_sans_16.hpp"
#include "rtos/display/fonts/font_sans_30.hpp"
#include "rtos/display/fonts/font_title_48.hpp"
#include "rtos/net/dhcp.hpp"
#include "rtos/net/mdns.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/rtos.hpp"
#include "rtos/ui/button.hpp"
#include "rtos/ui/dashboard.hpp"
#include "rtos/ui/menu.hpp"
#include "rtos/ui/menu_lines.hpp"
#include "rtos/ui/network_tile.hpp"
#include "target.hpp"

// A target without an SSD1306 (fcu_rev3) sets these in its target.hpp.
#ifndef DISPLAY_DEMO_OLED
#define DISPLAY_DEMO_OLED 1
#endif
#ifndef DISPLAY_DEMO_LCD_SPI_IRQ_HANDLER
#define DISPLAY_DEMO_LCD_SPI_IRQ_HANDLER SPI1_IRQHandler
#endif

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 2;
    static constexpr std::size_t notify_slots = 2;  // net: wake; ui: a band sent
};
using Kernel = rtos::Kernel<board::Port, Config>;

}  // namespace

Kernel kernel;
RTOS_BOARD_BIND_KERNEL(kernel)

namespace {

namespace ui = rtos::ui;
using rtos::display::Canvas;
#if DISPLAY_DEMO_OLED
using target::Bus;
using OledA = rtos::devices::Ssd1306<Bus, {.address = 0x3C}>;
using OledB = rtos::devices::Ssd1306<Bus, {.address = 0x3D}>;
static_assert(sizeof(OledA::Framebuffer) == sizeof(OledB::Framebuffer));
#endif


// ---- network: Ethernet, DHCP (static fallback), mDNS ----------------------------------------
namespace net = rtos::net;
using Pool = net::PacketPool<16>;
constexpr std::size_t eth_rx_descriptors = 6;
using Ethernet = board::Ethernet<Pool, eth_rx_descriptors>;
struct NetConfig : net::DefaultStackConfig {
    static constexpr std::size_t udp_sockets = 2;  // DHCP, mDNS
    static constexpr std::size_t tcp_connections = 1;
    static constexpr std::size_t tcp_listeners = 1;
};
using Stack = net::Stack<Pool, NetConfig>;
static_assert(Pool::capacity() >= eth_rx_descriptors + NetConfig::rx_reserve + NetConfig::tcp_connections);
constexpr net::InterfaceId eth_if = 0;
constexpr std::uint32_t dhcp_fallback_ms = 10'000;
constexpr std::size_t slot_wake = 0;
constexpr std::size_t slot_lcd = 1;  ///< the UI thread: LCD DMA transfer ended

RTOS_DMA_BUFFER Pool packet_pool;
RTOS_DMA_BUFFER Ethernet ethernet{packet_pool, board::mac_address(), board::phy_address};
Stack stack{packet_pool};
net::MdnsResponder<Stack> mdns{stack, "fcu"};

void print_ip(net::Ipv4Address a) noexcept {
    for (int shift = 24; shift >= 0; shift -= 8) {
        board::print_dec((a.value >> shift) & 0xFF);
        if (shift != 0) {
            board::print(".");
        }
    }
}
void on_bound(void*, const net::DhcpLease& lease, bool renewed) noexcept {
    if (!renewed) {
        board::print("dhcp: bound ");
        print_ip(lease.config.address);
        board::print("\n");
    }
}
const net::DhcpClient<Stack>::Handler dhcp_handler{nullptr, &on_bound, nullptr, nullptr};
net::DhcpClient<Stack> dhcp{stack, eth_if, "fcu", dhcp_handler};

/// The PHY's link (MDIO, every 500 ms) and the static fallback when no DHCP server answers.
struct LinkWatch {
    std::uint32_t next_poll = 0, fallback_at = 0;
    bool link = false;
    void service() noexcept {
        const std::uint32_t now = stack.now_ms();
        if (rtos::reached(now, next_poll)) {
            next_poll = now + 500;
            if (ethernet.poll_link() != link) {
                link = !link;
                board::print(link ? "net: link up\n" : "net: link down\n");
                if (link && fcu_net_config::static_fallback) {
                    fallback_at = now + dhcp_fallback_ms;
                }
            }
        }
        if (fallback_at != 0 && rtos::reached(now, fallback_at)) {
            fallback_at = 0;
            using State = net::DhcpClient<Stack>::State;
            if (dhcp.state() == State::Requesting || dhcp.state() == State::Checking) {
                fallback_at = now + dhcp_fallback_ms;  // a server answered: let DHCP finish
            } else if (!dhcp.bound()) {
                dhcp.stop();
                stack.claim_address(eth_if, fcu_net_config::fallback);
                board::print("dhcp: no server, static ");
                print_ip(fcu_net_config::fallback.address);
                board::print("\n");
            }
        }
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        return fallback_at != 0 && rtos::earlier(fallback_at, next_poll) ? fallback_at : next_poll;
    }
};
LinkWatch link_watch;
net::NetRuntime runtime{stack, net::service<"link">(link_watch), net::service<"dhcp">(dhcp), net::service<"mdns">(mdns)};

// ---- what the demo shows and sets -------------------------------------------------------
struct State {
    std::uint32_t presses = 0;
    std::uint32_t longs = 0;
    std::uint32_t uptime_s = 0;
    bool alarm = false;
    bool inverted = false;
    std::int32_t contrast = 0x7F;
    std::int32_t setpoint = 2150;  // 21.50 degrees
    std::uint8_t mode = 0;
};
State state;

// set by the menu hooks, done by the UI thread (it owns the bus)
bool apply_invert = false, apply_contrast = false;

struct SystemTile final : ui::Tile {
    SystemTile() : Tile("System", G_CPU) {}
    std::size_t rows() const override { return 2; }
    void row(std::size_t i, ui::Line& l, ui::Line& v) const override {
        if (i == 0) {
            l << "Uptime";
            v << state.uptime_s / 60 << ':' << (state.uptime_s % 60 < 10 ? "0" : "") << state.uptime_s % 60;
        } else {
            l << "Core";
            v << board::sysclk_hz / 1'000'000 << " MHz";
        }
    }
};
struct ButtonTile final : ui::Tile {
    ButtonTile() : Tile("Button", G_POWER) {}
    std::size_t rows() const override { return 2; }
    void row(std::size_t i, ui::Line& l, ui::Line& v) const override {
        l << (i == 0 ? "Short" : "Long");
        v << (i == 0 ? state.presses : state.longs);
    }
};
struct ClimateTile final : ui::Tile {
    ClimateTile() : Tile("Climate", G_THERMOMETER) {}
    std::size_t rows() const override { return 2; }
    void row(std::size_t i, ui::Line& l, ui::Line& v) const override {
        if (i == 0) {
            l << "Setpoint";
            v << ui::fixed(state.setpoint, 2) << " \xc2\xb0" "C";
        } else {
            l << "Alarm";
            v << (state.alarm ? G_WARNING_DIAMOND " on" : "off");
        }
    }
    bool alert() const override { return state.alarm; }
};

ui::NetworkTile<Stack> network_tile{stack, []() noexcept { return mdns.name(); }};
SystemTile system_tile;
ButtonTile button_tile;
ClimateTile climate_tile;
std::array<ui::Tile*, 4> tiles{&network_tile, &system_tile, &button_tile, &climate_tile};
ui::Dashboard dashboard{tiles};

constexpr std::array<std::string_view, 3> modes{"Auto", "Hand", "Off"};
ui::BoolItem invert_item{"Invert", state.inverted, {[](void*, bool) { apply_invert = true; }, nullptr}};
ui::NumberItem contrast_item{"Contrast", state.contrast, {.min = 15, .max = 255, .step = 16},
                             {[](void*, std::int32_t) { apply_contrast = true; }, nullptr}};
std::array<ui::Item*, 2> display_items{&invert_item, &contrast_item};
ui::Folder display_folder{"Display", display_items};
ui::NumberItem setpoint_item{"Setpoint", state.setpoint,
                             {.min = 1500, .max = 3000, .step = 50, .decimals = 2, .unit = "\xc2\xb0" "C"}};
ui::ChoiceItem mode_item{"Mode", state.mode, modes};
ui::BoolItem alarm_item{"Alarm", state.alarm};
ui::ConfirmItem clear_item{"Clear counts", {[](void*) { state.presses = state.longs = 0; }, nullptr}};
ui::InfoItem chip_item{"Chip", {[](void*, ui::Line& l) { l << board::mcu_name; }, nullptr}};
// a long list: 32 relays, so the list scrolls (in hardware on the ST7789)
constexpr std::size_t relay_count = 32;
constexpr auto relay_names = [] {
    std::array<std::array<char, 9>, relay_count> n{};
    for (std::size_t i = 0; i < relay_count; ++i) {
        n[i] = {'R', 'e', 'l', 'a', 'y', ' ', static_cast<char>('0' + (i + 1) / 10), static_cast<char>('0' + (i + 1) % 10)};
    }
    return n;
}();
std::array<bool, relay_count> relays{};
auto relay_items = []<std::size_t... I>(std::index_sequence<I...>) {
    return std::array<ui::BoolItem, relay_count>{
        ui::BoolItem{std::string_view{relay_names[I].data(), 8}, relays[I]}...};
}(std::make_index_sequence<relay_count>{});
auto relay_list = []<std::size_t... I>(std::index_sequence<I...>) {
    return std::array<ui::Item*, relay_count>{&relay_items[I]...};
}(std::make_index_sequence<relay_count>{});
ui::Folder relay_folder{"Relays", relay_list};

std::array<ui::Item*, 7> top_items{&display_folder, &relay_folder, &setpoint_item, &mode_item,
                                   &alarm_item,     &clear_item,   &chip_item};
ui::Folder root{"Settings", top_items};
ui::Menu menu{root};
#if DISPLAY_DEMO_OLED
ui::Ui oled_screen{dashboard, menu, ui::grid_for(128, 64)};
#endif
ui::Ui lcd_screen{dashboard, menu, {1, 1}};  // one tile per page: the large font needs the room

// ---- the displays: a canvas, flush, and what the menu's "Display" folder sets ------------------
#if DISPLAY_DEMO_OLED
OledA::Framebuffer oled_framebuffer;

template <class Oled>
struct OledDisplay {
    static const rtos::display::Font& font() noexcept { return rtos::display::fonts::sans_16::font; }
    static auto& canvas() noexcept {
        static Canvas c{oled_framebuffer};
        return c;
    }
    static bool init() noexcept { return Oled::init(); }
    static bool flush() noexcept { return Oled::flush(oled_framebuffer); }
    static void apply() noexcept {
        (void)Oled::invert(state.inverted);
        (void)Oled::contrast(static_cast<std::uint8_t>(state.contrast));
    }
};
#endif

struct LcdPins {
    static void dc(bool data) noexcept { target::lcd_dc(data); }
    static void reset(bool active) noexcept { target::lcd_reset(active); }
    static void delay_ms(std::uint32_t ms) noexcept { kernel.sleep(ms); }
};
extern Kernel::Thread ui_tcb;

/// The ST7789's bus: commands by polling, pixel rows by DMA; the UI thread sleeps until the SPI's
/// EOT interrupt (SPI1_IRQHandler, on the FCU SPI4_IRQHandler) says they are out.
struct LcdBus {
    static bool write(std::span<const std::byte> tx) noexcept { return target::LcdSpi::write(tx); }
    static bool start_write(std::span<const std::byte> tx) noexcept {
        return target::LcdSpi::start_dma_write<target::LcdDma>(tx);
    }
    static inline std::uint32_t waited_cycles = 0;  ///< the UI thread asleep for the DMA (statistics)
    static bool wait_write() noexcept {
        const std::uint32_t t0 = board::CycleCounter::now();
        const bool ok = kernel.notify_wait(slot_lcd, 50).has_value();  // 4.8 KB take 3 ms at 12.5 MHz
        waited_cycles += board::CycleCounter::now() - t0;
        if (ok) {
            return true;
        }
        target::LcdSpi::abort_dma_write<target::LcdDma>();
        return false;
    }
};
using Lcd = rtos::devices::St7789<LcdBus, LcdPins, {.width = 240, .height = 240}>;

/// The ST7789 in colour without a frame buffer. The menu through its line backend
/// (rtos/ui/menu_lines.hpp): it writes just the lines that changed, into a ring of whole lines in the
/// frame memory below the fixed title, and glides the picture (VSCSAD). The dashboard and the intro
/// through a draw list (rtos/display/draw_list.hpp): bands of 10 rows, only those whose elements
/// changed. Both render into the same two 4.8 KB strips, and the DMA sends one while the CPU renders
/// the next. "Invert" switches between a dark and a light theme; "Contrast" has no meaning without a
/// backlight pin.
using LcdList = rtos::display::DrawList<Lcd::width, Lcd::height, 512, 1024>;
using LcdBands = rtos::display::BandRenderer<Lcd::width, Lcd::height, 10, 320>;
using LcdLines = ui::TftMenuLines<Lcd, Lcd::width, Lcd::height, 10>;
RTOS_DMA_BUFFER LcdBands::Strip lcd_strip_a;
RTOS_DMA_BUFFER LcdBands::Strip lcd_strip_b;

struct LcdDisplay {
    static const rtos::display::Font& font() noexcept { return rtos::display::fonts::sans_30::font; }
    static const rtos::display::Font& title_font() noexcept { return rtos::display::fonts::title_48::font; }
    static inline LcdList list;
    static inline LcdBands bands{lcd_strip_a, lcd_strip_b};
    static inline LcdLines lines{lcd_strip_a, lcd_strip_b, rtos::display::fonts::sans_30::font,
                                 [](std::uint32_t ms) { kernel.sleep(ms); }};
    static inline bool in_menu = false;
    static auto& canvas() noexcept { return list; }
    /// Per cent of the time since `start_ms` the UI thread slept until a band was out.
    static std::uint32_t sleep_share(std::uint32_t start_ms) noexcept {
        const auto ms = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(kernel.now()) - start_ms);
        return static_cast<std::uint32_t>(static_cast<std::uint64_t>(LcdBus::waited_cycles) * 100 /
                                          (static_cast<std::uint64_t>(ms) * (board::sysclk_hz / 1000)));
    }
    static bool init() noexcept {
        target::LcdDma::init();
        board::nvic::ipr(target::LcdSpi::irq) = 7u << (8 - board::irq_priority_bits);
        board::nvic::enable(target::LcdSpi::irq);
        list.target().paper = rtos::display::rgb565(0x0A1628);
        bands.invalidate();
        return Lcd::init(list.target().paper) && lines.init();
    }
    /// The draw list in bands; the rows below the title are the menu's ring, shown from its start.
    static bool flush() noexcept {
        if (list.overflowed()) {
            board::print("display: draw list full\n");
        }
        return bands.present<Lcd>(list, {lines.line_height(), lines.ring_rows(), 0});
    }
    /// The menu by its lines, the dashboard by the draw list; the other one's picture is gone then.
    static bool show(ui::Ui& screen) noexcept {
        if (screen.screen() == ui::Ui::Screen::Menu) {
            if (!in_menu) {
                in_menu = true;
                menu.invalidate();
            }
            return menu.render(lines);
        }
        if (in_menu) {
            in_menu = false;
            bands.invalidate();
            if (!lines.home()) {
                return false;
            }
        }
        screen.draw(list, font());
        return flush();
    }
    static void apply() noexcept {
        list.target().paper = rtos::display::rgb565(state.inverted ? 0xE8ECF2 : 0x0A1628);
        ui::Theme t{};
        t.background = state.inverted ? 0xE8ECF2 : 0x0A1628;
        if (state.inverted) {  // light background: dark text
            t.text = 0x14202E, t.label = 0x55657A, t.frame = 0xB4C0D0, t.value = 0x00806C, t.highlight = 0xE08A00;
        }
        dashboard.theme = menu.theme = t;
        menu.invalidate();
    }
};

// ---- the UI thread ----------------------------------------------------------------------
Kernel::Thread ui_tcb;
alignas(8) std::array<std::byte, 12 * 1024> ui_stack;  // the intro's three scenes: about 4 KB

[[nodiscard]] bool button_level() noexcept { return target::button_level(); }

template <class Display>
[[noreturn]] void run(ui::Ui& screen) {
    if (!Display::init()) {
        board::print("display: init failed\n");
    }
    auto& canvas = Display::canvas();
    const rtos::display::Font& font = Display::font();
    const bool idle = button_level();
    ui::Button button;
    // the start-up animation; a press skips it
    const auto start = static_cast<std::uint32_t>(kernel.now());
    std::uint32_t frames = 0;
    for (float t = 0; t < intro::seconds;) {
        canvas.clear();
        if constexpr (requires { Display::title_font(); }) {
            intro::draw(canvas, font, t, &Display::title_font());
        } else {
            intro::draw(canvas, font, t);
        }
        (void)Display::flush();
        ++frames;
        const auto now = static_cast<std::uint32_t>(kernel.now());
        if (button.update(button_level() != idle, now) == ui::ButtonEvent::Pressed) {
            break;
        }
        t = static_cast<float>(now - start) / 1000.f;
        kernel.sleep(1);
    }
    board::print("intro: ");
    board::print_dec(frames * 1000 / std::max<std::uint32_t>(1, static_cast<std::uint32_t>(kernel.now()) - start));
    board::print(" frames/s");
    if constexpr (requires { Display::sleep_share(start); }) {
        board::print(", the UI thread slept ");
        board::print_dec(Display::sleep_share(start));
        board::print(" % of it waiting for the DMA");
    }
    board::print("\n");
    while (button_level() != idle) {  // the skipping press is not a dashboard press
        kernel.sleep(10);
    }
    button = {};
    std::uint32_t last_refresh = 0;
    bool redraw = true;
    for (;;) {
        const auto now = static_cast<std::uint32_t>(kernel.now());
        const ui::ButtonEvent e = button.update(button_level() != idle, now);
        switch (e) {
            case ui::ButtonEvent::Short:
                ++state.presses;
                board::print("button: short\n");
                break;
            case ui::ButtonEvent::Long:
                ++state.longs;
                board::print("button: long\n");
                break;
            default: break;
        }
        redraw |= screen.update(e, now);
        if (now - last_refresh >= 500) {  // live values on the dashboard
            last_refresh = now;
            state.uptime_s = now / 1000;
            redraw |= screen.screen() == ui::Ui::Screen::Dashboard;
            board::led_info_toggle();
        }
        if (apply_invert || apply_contrast) {
            apply_invert = apply_contrast = false;
            Display::apply();
            redraw = true;
        }
        if (redraw) {
            redraw = false;
            bool ok;
            if constexpr (requires { Display::show(screen); }) {
                ok = Display::show(screen);
            } else {
                screen.draw(canvas, font);
                ok = Display::flush();
            }
            if (!ok) {
                board::print("display: flush failed\n");
            }
        }
        kernel.sleep(10);
    }
}

void ui_main(void*) {
    target::configure_pins();
#if DISPLAY_DEMO_OLED
    Bus::init();
    if (OledA::probe()) {
        board::print("display: SSD1306 at 0x3C\n");
        run<OledDisplay<OledA>>(oled_screen);
    }
    if (OledB::probe()) {
        board::print("display: SSD1306 at 0x3D\n");
        run<OledDisplay<OledB>>(oled_screen);
    }
    // An ST7789 without MISO cannot be asked whether it is there: with no SSD1306 it is assumed.
    board::print("display: no SSD1306 at 0x3C or 0x3D, ST7789 on SPI1\n");
#else
    board::print("display: ST7789 on SPI4 (UEXT J15)\n");
#endif
    target::LcdSpi::init();
    run<LcdDisplay>(lcd_screen);
}

Kernel::Thread net_tcb;
alignas(8) std::array<std::byte, 4096> net_stack;

void net_main(void*) {
    board::init_ethernet();
    if (!ethernet.init(board::hclk_hz)) {
        board::print("net: ETH DMA reset timed out (no RMII reference clock?)\n");
        return;
    }
    board::Rng::init();
    (void)stack.attach(ethernet);
    stack.set_random([](void*) noexcept { return board::Rng::next(); }, nullptr);
    board::nvic::ipr(Ethernet::irq_number) = 6u << (8 - board::irq_priority_bits);
    board::nvic::enable(Ethernet::irq_number);
    if (!runtime.start<"mdns">() || !runtime.start<"dhcp">()) {
        board::print("net: a service did not start\n");
    }
    for (;;) {
        const std::uint32_t wake = runtime.run_once(kernel.now());
        (void)kernel.notify_wait(slot_wake, runtime.sleep_ms(wake, kernel.now()));
    }
}

}  // namespace

extern "C" void DISPLAY_DEMO_LCD_SPI_IRQ_HANDLER() noexcept {
    if (target::LcdSpi::finish_dma_write()) {
        kernel.notify_from_isr(ui_tcb, slot_lcd, 1, rtos::NotifyAction::SetBits);
    }
}

extern "C" void ETH_IRQHandler() noexcept {
    if (ethernet.irq()) {
        kernel.notify_from_isr(net_tcb, slot_wake, 1, rtos::NotifyAction::SetBits);
    }
}

int main() {
    board::init();
    board::print("\nrto5s display demo - ");
    board::print(board::mcu_name);
    board::print("\n");
    board::CycleCounter::enable();
    board::Port::configure(board::sysclk_hz, 1000);
    kernel.create_thread(net_tcb, {.name = "net", .entry = &net_main, .stack = net_stack, .priority = 8});
    kernel.create_thread(ui_tcb, {.name = "ui", .entry = &ui_main, .stack = ui_stack, .priority = 10});
    kernel.start();
}
