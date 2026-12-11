// SPDX-License-Identifier: MIT
//
// Display demo for a NUCLEO-H743ZI(2) (preset nucleo-h743): an SSD1306 OLED (128 x 64, I2C) with the
// one-button UI of rtos/ui - dashboard pages, settings menu - on the user button B1.
//
//   OLED   VCC 3V3, GND, SCL -> PB8 (Arduino D15), SDA -> PB9 (Arduino D14): I2C1, 400 kHz.
//          Address 0x3C or 0x3D, whichever answers. The internal pull-ups are on as a fallback;
//          the usual modules bring their own.
//   Button B1 USER on PC13 (UM2407; the board's default solder bridges). The level at start is taken
//          as "released", so the demo works whichever way round the board wires it.
//   Console USART3 on the ST-LINK VCP, 115200 Bd: start, the found display, every button event.
//
// Short press: next dashboard page, in the menu the next line or value. Long press (400 ms): menu,
// in the menu open / edit / take. The menu leaves by its "Back" line or after 60 s without a press.
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "board/chip.hpp"
#include "board/fcu.hpp"
#include "rtos/devices/ssd1306.hpp"
#include "rtos/display/canvas.hpp"
#include "rtos/display/fonts/display_symbols.hpp"
#include "rtos/display/fonts/font_sans_16.hpp"
#include "rtos/port/stm32h7/gpio.hpp"
#include "rtos/port/stm32h7/i2c.hpp"
#include "rtos/rtos.hpp"
#include "rtos/ui/button.hpp"
#include "rtos/ui/dashboard.hpp"
#include "rtos/ui/menu.hpp"

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 1;
    static constexpr std::size_t notify_slots = 1;
};
using Kernel = rtos::Kernel<board::Port, Config>;

}  // namespace

Kernel kernel;
RTOS_BOARD_BIND_KERNEL(kernel)

namespace {

namespace h7 = rtos::port::stm32h7;
namespace gpio = h7::gpio;
namespace ui = rtos::ui;
using rtos::display::Canvas;

constexpr gpio::Pin button_pin{gpio::GpioPort::C, 13};
constexpr std::array pins{
    gpio::alternate({gpio::GpioPort::B, 8}, gpio::Signal::I2C1_SCL, gpio::Speed::Low, gpio::Pull::Up, true),
    gpio::alternate({gpio::GpioPort::B, 9}, gpio::Signal::I2C1_SDA, gpio::Speed::Low, gpio::Pull::Up, true),
    gpio::input(button_pin, gpio::Pull::None),
};

using Bus = h7::I2cMaster<h7::I2cId::I2c1,
                          {.kernel_hz = board::clocks.pclk1_hz(), .cpu_hz = board::sysclk_hz, .bus_hz = 400'000}>;
using OledA = rtos::devices::Ssd1306<Bus, {.address = 0x3C}>;
using OledB = rtos::devices::Ssd1306<Bus, {.address = 0x3D}>;
static_assert(sizeof(OledA::Framebuffer) == sizeof(OledB::Framebuffer));

const rtos::display::Font& font = rtos::display::fonts::sans_16::font;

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

SystemTile system_tile;
ButtonTile button_tile;
ClimateTile climate_tile;
std::array<ui::Tile*, 3> tiles{&system_tile, &button_tile, &climate_tile};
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
std::array<ui::Item*, 6> top_items{&display_folder, &setpoint_item, &mode_item, &alarm_item, &clear_item, &chip_item};
ui::Folder root{"Settings", top_items};
ui::Menu menu{root};
ui::Ui screen{dashboard, menu, ui::grid_for(128, 64)};

// ---- the UI thread ----------------------------------------------------------------------
Kernel::Thread ui_tcb;
alignas(8) std::array<std::byte, 4096> ui_stack;
OledA::Framebuffer framebuffer;

[[nodiscard]] bool button_level() noexcept { return rtos::port::stm32::gpio::read<gpio::hw>(button_pin); }

template <class Oled>
[[noreturn]] void run() {
    if (!Oled::init()) {
        board::print("display: init failed\n");
    }
    Canvas canvas{framebuffer};
    const bool idle = button_level();
    ui::Button button;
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
        if (apply_invert) {
            apply_invert = false;
            (void)Oled::invert(state.inverted);
        }
        if (apply_contrast) {
            apply_contrast = false;
            (void)Oled::contrast(static_cast<std::uint8_t>(state.contrast));
        }
        if (redraw) {
            redraw = false;
            screen.draw(canvas, font);
            if (!Oled::flush(framebuffer)) {
                board::print("display: flush failed\n");
            }
        }
        kernel.sleep(10);
    }
}

void ui_main(void*) {
    gpio::configure<pins>();
    Bus::init();
    if (OledA::probe()) {
        board::print("display: SSD1306 at 0x3C\n");
        run<OledA>();
    }
    if (OledB::probe()) {
        board::print("display: SSD1306 at 0x3D\n");
        run<OledB>();
    }
    board::print("display: no SSD1306 at 0x3C or 0x3D (SCL PB8, SDA PB9)\n");
    for (;;) {
        board::led_info_toggle();
        kernel.sleep(100);
    }
}

}  // namespace

int main() {
    board::init();
    board::print("\nrto5s display demo - ");
    board::print(board::mcu_name);
    board::print("\n");
    board::CycleCounter::enable();
    board::Port::configure(board::sysclk_hz, 1000);
    kernel.create_thread(ui_tcb, {.name = "ui", .entry = &ui_main, .stack = ui_stack, .priority = 8});
    kernel.start();
}
