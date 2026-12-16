// SPDX-License-Identifier: MIT
//
// ESP32-S3 GPIO: pads GPIO0..GPIO48 through the GPIO matrix, as plain GPIOs or carrying peripheral
// signals by name (signals.hpp, generated from ESP-IDF's signal map). A pin's configuration is a
// compile-time value; configure<Pins>() writes register values computed and checked at compile time
// (IO_MUX function/pull/drive/input enable, GPIO_PINn interrupt type and open drain,
// FUNCn_OUT_SEL_CFG = the GPIO_OUT bit or an output signal, FUNC<signal>_IN_SEL_CFG = the pad,
// GPIO_ENABLE). The IO_MUX direct functions (faster, fixed pads) are not used.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/gpio_reg.h, io_mux_reg.h;
// pads that exist: soc_caps.h SOC_GPIO_VALID_GPIO_MASK (no GPIO22..25); the interrupt enable bit
// of GPIO_PINn.INT_ENA: hal/gpio_ll.h GPIO_LL_INTR_ENA. GPIO26..32 carry the SPI flash and PSRAM
// of the reference module (16 MB flash, 2 MB quad PSRAM: SPICS1/SPIHD/SPIWP/SPICS0/SPICLK/SPIQ/SPID)
// and are refused.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/port/esp32s3/signals.hpp"

namespace rtos::port::esp32s3::gpio {

struct Pin {
    std::uint8_t number;  ///< GPIOn
    friend constexpr bool operator==(const Pin&, const Pin&) = default;
};

inline constexpr std::uint64_t valid_mask = 0x1'FFFF'FFFF'FFFFull & ~(0xFull << 22);
inline constexpr std::uint64_t flash_psram_mask = 0x7Full << 26;  // GPIO26..32

[[nodiscard]] constexpr bool exists(Pin p) noexcept { return p.number < 49 && ((valid_mask >> p.number) & 1u) != 0; }
[[nodiscard]] constexpr bool usable(Pin p) noexcept { return exists(p) && ((flash_psram_mask >> p.number) & 1u) == 0; }

enum class Mode : std::uint8_t { Input, Output };
enum class Pull : std::uint8_t { None, Up, Down };
/// IO_MUX FUN_DRV (TRM: about 5, 10, 20, 40 mA; 20 mA is the reset value).
enum class Drive : std::uint8_t { mA5 = 0, mA10 = 1, mA20 = 2, mA40 = 3 };
/// GPIO_PINn.INT_TYPE.
enum class Interrupt : std::uint8_t { None = 0, Rising = 1, Falling = 2, AnyEdge = 3, Low = 4, High = 5 };

struct PinConfig {
    Pin pin;
    Mode mode = Mode::Input;
    Pull pull = Pull::None;
    Drive drive = Drive::mA20;
    bool open_drain = false;
    bool initial_high = false;  ///< output level set before the pad drives
    Interrupt interrupt = Interrupt::None;
    bool has_out_signal = false;  ///< an output drives the pad with out_signal instead of GPIO_OUT
    OutSignal out_signal{};
    bool has_in_signal = false;   ///< the pad feeds in_signal (any mode: an output reads itself)
    InSignal in_signal{};
    bool peripheral_oe = false;   ///< the peripheral switches the driver (OEN_SEL 0), not GPIO_ENABLE
};

[[nodiscard]] constexpr PinConfig input(Pin p, Pull pull = Pull::None, Interrupt irq = Interrupt::None) noexcept {
    return {.pin = p, .mode = Mode::Input, .pull = pull, .interrupt = irq};
}
[[nodiscard]] constexpr PinConfig output(Pin p, bool initial_high = false, Drive drive = Drive::mA20,
                                         bool open_drain = false) noexcept {
    return {.pin = p, .mode = Mode::Output, .drive = drive, .open_drain = open_drain, .initial_high = initial_high};
}

/// A peripheral output on a pad (UART TX, SPI clock, LEDC, ...).
[[nodiscard]] constexpr PinConfig peripheral_output(Pin p, OutSignal sig, Drive drive = Drive::mA20) noexcept {
    return {.pin = p, .mode = Mode::Output, .drive = drive, .has_out_signal = true, .out_signal = sig};
}
/// A peripheral input from a pad (UART RX, SPI MISO, ...).
[[nodiscard]] constexpr PinConfig peripheral_input(Pin p, InSignal sig, Pull pull = Pull::None) noexcept {
    return {.pin = p, .mode = Mode::Input, .pull = pull, .has_in_signal = true, .in_signal = sig};
}
/// A pad that a peripheral drives and reads, and whose driver the peripheral turns off to receive
/// (SD CMD/DATA: push-pull, the card answers on the same line; esp_rom_gpio_connect_out_signal
/// with OEN_SEL 0).
[[nodiscard]] constexpr PinConfig peripheral_bidirectional(Pin p, InSignal in, OutSignal out, Pull pull = Pull::Up) noexcept {
    return {.pin = p, .mode = Mode::Output, .pull = pull, .has_out_signal = true, .out_signal = out,
            .has_in_signal = true, .in_signal = in, .peripheral_oe = true};
}
/// A pad that a peripheral drives and reads (I2C SDA/SCL: open drain with pull-up).
[[nodiscard]] constexpr PinConfig peripheral_inout(Pin p, InSignal in, OutSignal out, bool open_drain = true,
                                                   Pull pull = Pull::Up) noexcept {
    return {.pin = p, .mode = Mode::Output, .pull = pull, .open_drain = open_drain, .has_out_signal = true,
            .out_signal = out, .has_in_signal = true, .in_signal = in};
}

namespace reg {
inline constexpr std::uintptr_t gpio = 0x6000'4000;
inline constexpr std::uintptr_t io_mux = 0x6000'9000;
inline constexpr std::uintptr_t out_w1ts = gpio + 0x08, out_w1tc = gpio + 0x0C;
inline constexpr std::uintptr_t out1_w1ts = gpio + 0x14, out1_w1tc = gpio + 0x18;
inline constexpr std::uintptr_t out = gpio + 0x04, out1 = gpio + 0x10;
inline constexpr std::uintptr_t enable_w1ts = gpio + 0x24, enable_w1tc = gpio + 0x28;
inline constexpr std::uintptr_t enable1_w1ts = gpio + 0x30, enable1_w1tc = gpio + 0x34;
inline constexpr std::uintptr_t in = gpio + 0x3C, in1 = gpio + 0x40;
inline constexpr std::uintptr_t status = gpio + 0x44, status_w1tc = gpio + 0x4C;
inline constexpr std::uintptr_t status1 = gpio + 0x50, status1_w1tc = gpio + 0x58;
inline constexpr std::uintptr_t pcpu_int = gpio + 0x5C, pcpu_int1 = gpio + 0x68;
[[nodiscard]] constexpr std::uintptr_t pin(unsigned n) noexcept { return gpio + 0x74 + 4 * n; }
[[nodiscard]] constexpr std::uintptr_t func_out_sel(unsigned n) noexcept { return gpio + 0x554 + 4 * n; }
[[nodiscard]] constexpr std::uintptr_t func_in_sel(unsigned signal) noexcept { return gpio + 0x154 + 4 * signal; }
[[nodiscard]] constexpr std::uintptr_t io_mux_pad(unsigned n) noexcept { return io_mux + 0x04 + 4 * n; }
}  // namespace reg

namespace field {
inline constexpr std::uint32_t fun_pd = 1u << 7, fun_pu = 1u << 8, fun_ie = 1u << 9;
inline constexpr unsigned fun_drv_shift = 10, mcu_sel_shift = 12;
inline constexpr std::uint32_t pin_func_gpio = 1;  // io_mux_reg.h PIN_FUNC_GPIO
inline constexpr std::uint32_t pad_driver = 1u << 2;
inline constexpr unsigned int_type_shift = 7, int_ena_shift = 13;
inline constexpr std::uint32_t int_ena_cpu = 1;    // GPIO_LL_INTR_ENA
inline constexpr std::uint32_t out_sel_gpio = 256; // SIG_GPIO_OUT_IDX: the GPIO_OUT bit drives the pad
inline constexpr std::uint32_t oen_sel = 1u << 10;  // output enable from GPIO_ENABLE, not the peripheral
inline constexpr std::uint32_t sig_in_sel = 1u << 7; // the input signal comes through the matrix (IN_SEL = pad)
}  // namespace field

/// IO_MUX_GPIOn: the GPIO function, pulls, drive strength, input always enabled (reading back an
/// output and the pad interrupts need it).
[[nodiscard]] constexpr std::uint32_t io_mux_value(const PinConfig& c) noexcept {
    using namespace field;
    return pin_func_gpio << mcu_sel_shift | static_cast<std::uint32_t>(c.drive) << fun_drv_shift | fun_ie |
           (c.pull == Pull::Up ? fun_pu : 0) | (c.pull == Pull::Down ? fun_pd : 0);
}

/// GPIO_PINn: open drain, interrupt type, the interrupt to this CPU.
[[nodiscard]] constexpr std::uint32_t pin_value(const PinConfig& c) noexcept {
    using namespace field;
    return (c.open_drain ? pad_driver : 0) | static_cast<std::uint32_t>(c.interrupt) << int_type_shift |
           (c.interrupt != Interrupt::None ? int_ena_cpu << int_ena_shift : 0);
}

/// GPIO_FUNCn_OUT_SEL_CFG: the GPIO_OUT bit or the output signal; GPIO_ENABLE switches the driver.
[[nodiscard]] constexpr std::uint32_t func_out_value(const PinConfig& c) noexcept {
    return c.has_out_signal ? static_cast<std::uint32_t>(c.out_signal) | (c.peripheral_oe ? 0 : field::oen_sel)
                            : field::out_sel_gpio;
}

/// GPIO_FUNC<in_signal>_IN_SEL_CFG: the signal through the matrix from this pad.
[[nodiscard]] constexpr std::uint32_t func_in_value(const PinConfig& c) noexcept {
    return field::sig_in_sel | c.pin.number;
}

template <std::size_t N>
[[nodiscard]] consteval bool valid(const std::array<PinConfig, N>& pins) {
    for (std::size_t i = 0; i < N; ++i) {
        if (!usable(pins[i].pin)) {
            return false;
        }
        if (pins[i].mode == Mode::Input && (pins[i].open_drain || pins[i].initial_high || pins[i].has_out_signal)) {
            return false;
        }
        for (std::size_t j = i + 1; j < N; ++j) {
            if (pins[i].pin == pins[j].pin) {
                return false;
            }
            // an input signal has one source (an output signal may drive several pads)
            if (pins[i].has_in_signal && pins[j].has_in_signal && pins[i].in_signal == pins[j].in_signal) {
                return false;
            }
        }
    }
    return true;
}

namespace detail {
inline volatile std::uint32_t& r(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
inline void set_bit(std::uintptr_t lo, std::uintptr_t hi, unsigned n) noexcept {
    n < 32 ? (r(lo) = 1u << n) : (r(hi) = 1u << (n - 32));
}
}  // namespace detail

/// Configures every pin of the list: the output level first, then the function, then the driver.
template <std::array Pins>
void configure() noexcept {
    static_assert(valid(Pins), "ESP32-S3 GPIO list: a pad that does not exist or carries the flash/PSRAM "
                               "(GPIO26..32), a pin or an input signal twice, or an output setting on an input");
    for (const PinConfig& c : Pins) {
        const unsigned n = c.pin.number;
        if (c.mode == Mode::Output) {
            c.initial_high ? detail::set_bit(reg::out_w1ts, reg::out1_w1ts, n)
                           : detail::set_bit(reg::out_w1tc, reg::out1_w1tc, n);
        }
        detail::r(reg::func_out_sel(n)) = func_out_value(c);
        detail::r(reg::pin(n)) = pin_value(c);
        detail::r(reg::io_mux_pad(n)) = io_mux_value(c);
        if (c.has_in_signal) {
            detail::r(reg::func_in_sel(static_cast<unsigned>(c.in_signal))) = func_in_value(c);
        }
        c.mode == Mode::Output ? detail::set_bit(reg::enable_w1ts, reg::enable1_w1ts, n)
                               : detail::set_bit(reg::enable_w1tc, reg::enable1_w1tc, n);
    }
}

inline void write(Pin p, bool high) noexcept {
    high ? detail::set_bit(reg::out_w1ts, reg::out1_w1ts, p.number) : detail::set_bit(reg::out_w1tc, reg::out1_w1tc, p.number);
}

[[nodiscard]] inline bool read(Pin p) noexcept {
    return p.number < 32 ? ((detail::r(reg::in) >> p.number) & 1u) != 0 : ((detail::r(reg::in1) >> (p.number - 32)) & 1u) != 0;
}

inline void toggle(Pin p) noexcept {
    const bool high = p.number < 32 ? ((detail::r(reg::out) >> p.number) & 1u) != 0
                                    : ((detail::r(reg::out1) >> (p.number - 32)) & 1u) != 0;
    write(p, !high);
}

/// An input signal held at a constant level through the matrix (gpio_pins.h
/// GPIO_MATRIX_CONST_ONE_INPUT 0x38, GPIO_MATRIX_CONST_ZERO_INPUT 0x3C): the USB OTG's ID/VBUS lines.
inline void constant_input(InSignal sig, bool high) noexcept {
    detail::r(reg::func_in_sel(static_cast<unsigned>(sig))) = field::sig_in_sel | (high ? 0x38u : 0x3Cu);
}

/// A pad's drive strength (IO_MUX FUN_DRV) without touching its function: pads a peripheral uses
/// directly, such as USB D-/D+ (GPIO19/20).
inline void set_drive(Pin p, Drive d) noexcept {
    auto& r = detail::r(reg::io_mux_pad(p.number));
    r = (r & ~(3u << field::fun_drv_shift)) | static_cast<std::uint32_t>(d) << field::fun_drv_shift;
}

/// A pad for an analog function (touch, ADC): GPIO function without input, pulls or output
/// driver, as ESP-IDF's gpio_config_as_analog (its RTC IO part is the analog driver's).
inline void analog(Pin p) noexcept {
    detail::set_bit(reg::enable_w1tc, reg::enable1_w1tc, p.number);
    detail::r(reg::func_out_sel(p.number)) = field::out_sel_gpio;
    detail::r(reg::io_mux_pad(p.number)) = field::pin_func_gpio << field::mcu_sel_shift |
                                           static_cast<std::uint32_t>(Drive::mA20) << field::fun_drv_shift;
}

/// Pad interrupts pending for this CPU (GPIO_PCPU_INT/INT1), as a 64-bit pad mask.
[[nodiscard]] inline std::uint64_t pending() noexcept {
    return static_cast<std::uint64_t>(detail::r(reg::pcpu_int1)) << 32 | detail::r(reg::pcpu_int);
}

/// Acknowledges pad interrupts (edge types; a level type reasserts while its level holds).
inline void clear(std::uint64_t pads) noexcept {
    detail::r(reg::status_w1tc) = static_cast<std::uint32_t>(pads);
    detail::r(reg::status1_w1tc) = static_cast<std::uint32_t>(pads >> 32);
}

}  // namespace rtos::port::esp32s3::gpio
