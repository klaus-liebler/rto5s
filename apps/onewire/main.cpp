// SPDX-License-Identifier: MIT
//
// The native 1-Wire master of the chip (STM32: USART with DMA, ESP32-S3: RMT) against a bus modelled in
// the emulators with bit timing (emulation/renode/STM32_OneWireUSART.cs, emulation/qemu-esp32/patches:
// hw/misc/onewire_bus.c). The same code runs on every chip; target.hpp has the pins and the interrupts.
//
// The modelled line is shorted to ground for 5 ms after its first falling edge, then empty until 20 ms,
// then has two DS18B20 with a supply, one parasite-powered, and a device of another family.
//   1. shorted line: no presence. Empty line: no presence, read_byte() gives 0xFF
//   2. Search: all four devices with a valid CRC, the DS18B20 family alone three
//   3. Read Power Supply: the parasite-powered device answers 0, the others 1
//   4. Ds18b20Bus with 12 bits: both supplied sensors, the parasite-powered one keeps its 85 degC
//      (power-on value: it had no strong pullup)
//   5. Ds18b20Bus with 9 bits and the strong pullup during the conversion: all three
//   6. the thread sleeps while the slots move: a less urgent thread gets most of the CPU
// Every device checks every pulse and drops out when one is outside the DS18B20's limits.
//
// Ends with one line:  ONEWIRE RESULT: PASS  or  ONEWIRE RESULT: FAIL <step>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/devices/ds18b20.hpp"
#include "rtos/devices/onewire.hpp"
#include "rtos/devices/onewire_line.hpp"
#include "rtos/rtos.hpp"
#include "target.hpp"

namespace {
struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 2;
};
using Kernel = rtos::Kernel<target::Port, Config>;
}  // namespace

Kernel kernel;
ONEWIRE_BIND_KERNEL(kernel)

namespace {

namespace dev = rtos::devices;
namespace ow = rtos::devices::onewire;

rtos::Semaphore<Kernel> transfer_done{kernel, 0, 1};
struct Wait {
    static void reset() noexcept {
        while (transfer_done.take(rtos::no_wait)) {
        }
    }
    static bool wait(std::uint32_t timeout_us) noexcept { return transfer_done.take(timeout_us / 1000 + 2); }
    static void signal() noexcept { (void)transfer_done.give_from_isr(); }
};
static_assert(ow::TransferWait<Wait>);

using Bus = target::Bus<Wait>;
static_assert(ow::OneWireMaster<Bus>);

std::atomic<std::uint32_t> background{0};
Kernel::Thread main_tcb, background_tcb;
alignas(16) std::array<std::byte, 4096> main_stack;
alignas(16) std::array<std::byte, 1024> background_stack;

void print_dec(std::int32_t value) {
    std::array<char, 12> text{};
    std::size_t n = text.size();
    auto v = static_cast<std::uint32_t>(value < 0 ? -value : value);
    do {
        text[--n] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v != 0);
    if (value < 0) {
        text[--n] = '-';
    }
    target::print(std::string_view(text.data() + n, text.size() - n));
}

void print_rom(const ow::Rom& rom) {
    for (const std::uint8_t b : rom.bytes) {
        const std::array<char, 2> hex{"0123456789ABCDEF"[b >> 4], "0123456789ABCDEF"[b & 15]};
        target::print(std::string_view(hex.data(), 2));
    }
    target::print("\n");
}

/// The result, repeated: a RAM image's first lines may go out before the console is watched.
[[noreturn]] void finish(const char* failure) {
    for (;;) {
        target::print(failure == nullptr ? "ONEWIRE RESULT: PASS" : "ONEWIRE RESULT: FAIL ");
        target::print(failure == nullptr ? "" : failure);
        target::print("\n");
        target::flush();
        kernel.sleep(1000);
    }
}

void check(bool ok, const char* step) {
    if (!ok) {
        finish(step);
    }
}

/// The ROM code's serial number byte that tells the modelled DS18B20 apart: 0x01 or 0x81 in byte 1,
/// and 0x86 in byte 6 of the parasite-powered one.
bool is_parasite(const ow::Rom& rom) { return rom.bytes[6] == 0x86; }

/// One conversion of all sensors. Ds18b20Bus counts tCONV from the time given to poll(), before the
/// command's 2 to 4 ms on the line, which is more than the rounding of its conversion time: the results
/// are fetched 10 ms later than it would.
template <class Sensors>
void convert(Sensors& sensors, rtos::Tick conversion_ms, bool parasite) {
    const rtos::Tick start = kernel.now();
    check(!sensors.poll(start), "conversion start");
    while (kernel.now() - start < conversion_ms + 10) {
        check(Bus::powered() == parasite, "strong pullup during the conversion only with parasite power");
        kernel.sleep(10);
    }
    check(sensors.poll(kernel.now()), "conversion end");
    check(!Bus::powered(), "strong pullup off after the conversion");
    for (std::size_t i = 0; i < sensors.count(); ++i) {
        target::print("onewire: ");
        print_dec(sensors.reading(i).value_or(-99'999));
        target::print(" 1/100 degC  ");
        print_rom(sensors.rom(i));
    }
}

/// reading of the sensor with this serial number; the parasite-powered one is `parasite`.
template <class Sensors>
bool readings(const Sensors& sensors, std::int32_t first, std::int32_t second, std::int32_t parasite) {
    for (std::size_t i = 0; i < sensors.count(); ++i) {
        const ow::Rom& rom = sensors.rom(i);
        const std::int32_t expected = is_parasite(rom) ? parasite : rom.bytes[1] == 0x01 ? first : second;
        if (sensors.reading(i) != expected || sensors.errors(i) != 0) {
            return false;
        }
    }
    return true;
}

void main_thread(void*) {
    Bus::init();
    target::start_interrupts<Bus>();

    const rtos::Tick first_edge = kernel.now();
    const auto sleep_until = [&](rtos::Tick ms) {
        while (kernel.now() - first_edge < ms) {
            kernel.sleep(1);
        }
    };
    check(!Bus::reset(), "presence on a shorted line");
    check(!Bus::write_byte(0xFF), "write on a shorted line");
    sleep_until(7);
    check(!Bus::reset(), "presence on an empty line");
    check(Bus::read_byte() == 0xFF, "read on an empty line");
    check(Bus::write_byte(0xA5), "write on an empty line");
    sleep_until(22);

    check(Bus::reset(), "presence");
    unsigned devices = 0, others = 0;
    ow::Search<Bus> all;
    while (const auto rom = all.next()) {
        target::print("onewire: found ");
        print_rom(*rom);
        check(ow::crc8(std::span{rom->bytes}.template first<7>()) == rom->bytes[7], "ROM CRC");
        ++devices;
        others += rom->bytes[0] != dev::ds18b20::family ? 1 : 0;
    }
    check(!all.failed() && devices == 4 && others == 1, "search");
    unsigned sensors_found = 0;
    ow::Search<Bus> family{dev::ds18b20::family};
    while (const auto rom = family.next()) {
        ++sensors_found;
        check(ow::select<Bus>(rom) && Bus::write_byte(dev::ds18b20::cmd::read_power_supply), "read power supply");
        check(Bus::read_byte() == (is_parasite(*rom) ? 0x00 : 0xFF), "power supply of the device");
    }
    check(!family.failed() && sensors_found == 3, "family search");

    static dev::Ds18b20Bus<Bus, 4> sensors;
    check(sensors.discover() == 3, "discover");
    convert(sensors, dev::ds18b20::conversion_ms(dev::Ds18b20Resolution::bits12), false);
    check(readings(sensors, 2'506, -1'012, dev::ds18b20::power_on_centi_celsius), "temperatures, external supply");

    static dev::Ds18b20Bus<Bus, 4, {.resolution = dev::Ds18b20Resolution::bits9, .parasite_power = true}> parasites;
    check(parasites.discover() == 3, "discover, parasite power");
    convert(parasites, dev::ds18b20::conversion_ms(dev::Ds18b20Resolution::bits9), true);
    check(readings(parasites, 2'500, -1'050, 12'500), "temperatures, parasite power");

    // the CPU while the slots move, against a sleeping thread
    std::uint32_t before = background.load();
    kernel.sleep(50);
    const std::uint32_t idle = background.load() - before;
    const rtos::Tick start = kernel.now();
    before = background.load();
    unsigned bytes = 0;
    while (kernel.now() - start < 50) {
        check(Bus::read_byte().has_value(), "read");
        ++bytes;
    }
    const std::uint32_t busy = background.load() - before;
    target::print("onewire: CPU left while reading ");
    print_dec(static_cast<std::int32_t>(bytes));
    target::print(" bytes in 50 ms: ");
    print_dec(static_cast<std::int32_t>(busy * 100 / (idle + 1)));
    target::print(" %\n");
    check(bytes > 40 && busy * 10 > idle * 8, "the thread must sleep while the slots move");
    finish(nullptr);
}

void background_thread(void*) {
    for (;;) {
        background.fetch_add(1);
        for (int i = 0; i < 50; ++i) {
            __asm volatile("" ::: "memory");
        }
    }
}

}  // namespace

ONEWIRE_INTERRUPTS(Bus)

int main() {
    target::init();
    target::print("\nrto5s native 1-Wire master\n");
    kernel.create_thread(main_tcb, {.name = "main", .entry = &main_thread, .stack = main_stack, .priority = 10});
    kernel.create_thread(background_tcb,
                         {.name = "background", .entry = &background_thread, .stack = background_stack, .priority = 20});
    kernel.start();
}
