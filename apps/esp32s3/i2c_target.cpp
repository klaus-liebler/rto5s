// SPDX-License-Identifier: MIT
//
// ESP32-S3 I2C target on the board: I2C1 behaves like a 256-byte I2C EEPROM at 0x50
// (rtos::devices::EepromTarget) and I2C0 is the controller that writes and reads it, on the bus of
// the weather station's BME280. Wiring: GPIO6 to GPIO4 (SCL) and GPIO7 to GPIO5 (SDA): one pad
// has one output signal, so the two controllers need two pads per line (QEMU has no I2C target).
// RAM-only image: tools/esp32s3_ramrun.py COM11 esp32s3_i2c_target.img
//
//   1. the target answers at 0x50 and the BME280 still at 0x76/0x77
//   2. page write of 8 bytes: post_write(0x10, 8), the bytes in the memory
//   3. random read (write the address, repeated START, read 4): pre_read(0x12), bytes 3..6
//   4. current-address read of 2: bytes 7, 8 (the bytes read ahead were given back)
//   5. pre_read refreshes the memory: two reads of address 0 see the counter count
//
// Ends with  I2C TARGET RESULT: PASS  or  I2C TARGET RESULT: FAIL <step>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_target.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/i2c.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace xt = rtos::port::xtensa;

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 2;
};
using Kernel = rtos::Kernel<xt::XtensaPort, Config>;
constexpr s3::clock::ClockTree clocks{};

struct Hooks {
    unsigned pre_reads = 0, post_writes = 0;
    std::uint16_t last_pre_read = 0xFFFF, last_write = 0xFFFF;
    std::size_t last_length = 0;
    std::uint8_t live = 0;
    void pre_read(std::span<std::byte> memory, std::uint16_t address) noexcept {
        ++pre_reads;
        last_pre_read = address;
        memory[0] = std::byte{++live};
    }
    void post_write(std::span<std::byte>, std::uint16_t address, std::size_t length) noexcept {
        ++post_writes;
        last_write = address;
        last_length = length;
    }
};
using Eeprom = rtos::devices::EepromTarget<256, 1, Hooks>;
Eeprom eeprom;

using Master = s3::I2cMaster<s3::i2c0_hw, s3::I2cConfig{.frequency_hz = 100'000}>;
using Target = s3::I2cTarget<s3::i2c1_hw, s3::I2cTargetConfig{.address = 0x50}, Eeprom>;
static_assert(rtos::devices::I2cController<Master>);
static_assert(rtos::devices::I2cTargetDriver<Target, Eeprom>);
constexpr unsigned target_cpu_int = 3;
static_assert(xt::int_level[target_cpu_int] == 1);

constexpr auto pins = std::array{
    s3::gpio::peripheral_inout({4}, s3::gpio::InSignal::I2CEXT0_SCL, s3::gpio::OutSignal::I2CEXT0_SCL),
    s3::gpio::peripheral_inout({5}, s3::gpio::InSignal::I2CEXT0_SDA, s3::gpio::OutSignal::I2CEXT0_SDA),
    s3::gpio::peripheral_inout({6}, s3::gpio::InSignal::I2CEXT1_SCL, s3::gpio::OutSignal::I2CEXT1_SCL),
    s3::gpio::peripheral_inout({7}, s3::gpio::InSignal::I2CEXT1_SDA, s3::gpio::OutSignal::I2CEXT1_SDA),
};

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)

extern "C" void rtos_xtensa_irq_3() noexcept { Target::on_interrupt(); }

namespace {

Kernel::Thread main_thread;
alignas(16) std::array<std::byte, 4096> main_stack;

/// The result, repeated every second: a RAM image's first lines go out before the console is
/// watched (tools/esp32s3_ramrun.py).
[[noreturn]] void finish(const char* failed_step) {
    for (;;) {
        con::write(failed_step == nullptr ? "I2C TARGET RESULT: PASS\n" : "I2C TARGET RESULT: FAIL ");
        if (failed_step != nullptr) {
            con::write(failed_step);
            con::write(" (last I2C error ");
            con::write_hex(Master::last_error());
            con::write(")\n");
        }
        con::flush();
        kernel.sleep(1000);
    }
}

std::uint8_t at(std::size_t i) { return std::to_integer<std::uint8_t>(eeprom.memory()[i]); }

void main_entry(void*) {
    s3::gpio::configure<pins>();
    Master::init();
    Target::init(eeprom);
    s3::intmatrix::map(Target::source) = target_cpu_int;
    xt::enable_interrupt(target_cpu_int);
    using R = Master::Result;
    const Hooks& h = eeprom.hooks();

    if (!Master::probe(0x50) || !(Master::probe(0x76) || Master::probe(0x77))) {
        finish("1 probe");
    }
    const std::array<std::byte, 9> page{std::byte{0x10}, std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
                                        std::byte{5},    std::byte{6}, std::byte{7}, std::byte{8}};
    if (Master::write(0x50, page) != R::Ok || h.post_writes != 1 || h.last_write != 0x10 || h.last_length != 8 ||
        at(0x10) != 1 || at(0x17) != 8) {
        finish("2 page write");
    }
    std::array<std::byte, 4> rx{};
    const std::array<std::byte, 1> addr{std::byte{0x12}};
    if (Master::write_read(0x50, addr, rx) != R::Ok || h.last_pre_read != 0x12 ||
        rx != std::array{std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}}) {
        finish("3 random read");
    }
    std::array<std::byte, 2> rx2{};
    if (Master::read(0x50, rx2) != R::Ok || rx2 != std::array{std::byte{7}, std::byte{8}}) {
        finish("4 current-address read");
    }
    const std::array<std::byte, 1> zero{std::byte{0}};
    std::array<std::byte, 1> a{}, b{};
    if (Master::write_read(0x50, zero, a) != R::Ok || Master::write_read(0x50, zero, b) != R::Ok ||
        std::to_integer<int>(b[0]) != std::to_integer<int>(a[0]) + 1) {
        finish("5 pre_read refresh");
    }
    finish(nullptr);
}

}  // namespace

int main() {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    con::write("\nrto5s I2C target (EEPROM at 0x50 on I2C1, I2C0 controller) - ESP32-S3\n");
    xt::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(main_thread, {.name = "main", .entry = &main_entry, .stack = main_stack, .priority = 20});
    kernel.start();
}
