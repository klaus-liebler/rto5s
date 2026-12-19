// SPDX-License-Identifier: MIT
//
// Long SPI transfers by DMA while the thread sleeps (STM32H5/H7: stm32/spi_dma.hpp, ESP32-S3:
// esp32s3/spi.hpp), on an SPI whose MOSI is connected to its MISO: what comes in is what went out. The
// same code runs on every chip; target.hpp has the SPI, its DMA channels and the interrupt.
//
//   1. transfer, read and write of 1 to 4000 bytes at every alignment: the data, the bytes before and
//      behind the buffer untouched, and one interrupt for each transfer from the threshold on
//   2. buffers the DMA must not use on some chips (constants in the flash, ordinary variables): the data
//      are right whichever way they go
//   3. a transfer that does not end in time: false, no byte is written to the buffer after the return,
//      and the next transfer is right
//   4. the CPU while the bytes move: a less urgent thread counts during polled and during DMA transfers
//
// Ends with one line:  SPI DMA RESULT: PASS  or  SPI DMA RESULT: FAIL <step>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/app_config.hpp"
#include "rtos/devices/spi.hpp"
#include "rtos/rtos.hpp"
#include "target.hpp"

namespace {
struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 2;
};
using Kernel = rtos::Kernel<target::Port, Config>;
}  // namespace

Kernel kernel;
SPI_DMA_BIND_KERNEL(kernel)

namespace {

rtos::Semaphore<Kernel> spi_done{kernel, 0, 1};
std::atomic<std::uint32_t> interrupts{0};
struct Wait {
    static void reset() noexcept {
        while (spi_done.take(rtos::no_wait)) {
        }
    }
    static bool wait(std::uint32_t timeout_us) noexcept { return spi_done.take(timeout_us / 1000 + 2); }
    static void signal() noexcept {
        interrupts.fetch_add(1);
        (void)spi_done.give_from_isr();
    }
};
static_assert(rtos::devices::SpiWait<Wait>);

using Spi = target::Spi<Wait>;
static_assert(rtos::devices::SpiBus<Spi> && rtos::devices::SpiBus<target::PolledSpi>);

constexpr std::size_t largest = 4000, guard = 8;
SPI_DMA_BUFFER std::array<std::byte, largest + 2 * guard> tx_memory, rx_memory;
std::array<std::byte, 200> plain_tx, plain_rx;
constexpr std::array<std::byte, 200> flash_tx = [] {
    std::array<std::byte, 200> a{};
    for (std::size_t i = 0; i < a.size(); ++i) {
        a[i] = static_cast<std::byte>(250 - i);
    }
    return a;
}();

std::atomic<std::uint32_t> background{0};
Kernel::Thread main_tcb, background_tcb;
alignas(16) std::array<std::byte, 4096> main_stack;
alignas(16) std::array<std::byte, 1024> background_stack;

void print_dec(std::uint32_t v) {
    std::array<char, 10> text{};
    std::size_t n = text.size();
    do {
        text[--n] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v != 0);
    target::print(std::string_view(text.data() + n, text.size() - n));
}

[[noreturn]] void finish(std::string_view failure, std::size_t size = 0, std::size_t offset = 0) {
    if (failure.empty()) {
        target::print("SPI DMA RESULT: PASS\n");
    } else {
        target::print("SPI DMA RESULT: FAIL ");
        target::print(failure);
        target::print(" (bytes ");
        print_dec(size);
        target::print(", offset ");
        print_dec(offset);
        target::print(")\n");
    }
    target::flush();
    for (;;) {
        kernel.sleep(1000);
    }
}

constexpr std::byte untouched{0xC3};

std::byte pattern(std::size_t i, std::size_t seed) noexcept { return static_cast<std::byte>(i * 13 + i / 251 + seed); }

/// The guard bytes around the `n` bytes at `offset` behind the front guard.
bool guards_intact(std::size_t offset, std::size_t n) noexcept {
    const std::span all{rx_memory};
    const auto intact = [](std::byte b) { return b == untouched; };
    return std::ranges::all_of(all.first(guard + offset), intact) && std::ranges::all_of(all.subspan(guard + offset + n), intact);
}

void sizes_and_alignments() {
    constexpr std::size_t threshold = rtos::config::spi::dma_min_bytes;
    for (const std::size_t n : {std::size_t{1}, threshold - 1, threshold, threshold + 1, std::size_t{66}, std::size_t{67},
                                std::size_t{1000}, std::size_t{1514}, largest}) {
        for (std::size_t offset = 0; offset < 4; ++offset) {
            if (n == largest && offset != 0) {
                break;
            }
            const std::span tx = std::span{tx_memory}.subspan(offset, n);
            const std::span rx = std::span{rx_memory}.subspan(guard + offset, n);
            for (std::size_t i = 0; i < n; ++i) {
                tx[i] = pattern(i, n + offset);
            }
            const std::uint32_t before = interrupts.load();
            rx_memory.fill(untouched);
            if (!Spi::transfer(tx, rx)) {
                finish("transfer: no end", n, offset);
            }
            if (!std::ranges::equal(tx, rx)) {
                finish("transfer: wrong data", n, offset);
            }
            if (!guards_intact(offset, n)) {
                finish("transfer: wrote outside the buffer", n, offset);
            }
            const auto fill = static_cast<std::byte>(0x5A + offset);
            rx_memory.fill(untouched);
            if (!Spi::read(rx, fill)) {
                finish("read: no end", n, offset);
            }
            if (!std::ranges::all_of(rx, [&](std::byte b) { return b == fill; })) {
                finish("read: the fill byte did not come back", n, offset);
            }
            if (!guards_intact(offset, n)) {
                finish("read: wrote outside the buffer", n, offset);
            }
            if (!Spi::write(tx)) {
                finish("write: no end", n, offset);
            }
            if (interrupts.load() - before != (n >= threshold ? 3u : 0u)) {
                finish("interrupts: not one for each long transfer", n, offset);
            }
        }
    }
}

void other_memory() {
    const std::span rx = std::span{rx_memory}.subspan(guard, flash_tx.size());
    if (!Spi::transfer(flash_tx, rx) || !std::ranges::equal(flash_tx, rx)) {
        finish("transfer from the flash", flash_tx.size());
    }
    for (std::size_t i = 0; i < plain_tx.size(); ++i) {
        plain_tx[i] = pattern(i, 77);
    }
    if (!Spi::transfer(plain_tx, plain_rx) || plain_tx != plain_rx) {
        finish("transfer between ordinary variables", plain_tx.size());
    }
    if (!Spi::read(plain_rx, std::byte{0x11}) ||
        !std::ranges::all_of(plain_rx, [](std::byte b) { return b == std::byte{0x11}; })) {
        finish("read into an ordinary variable", plain_rx.size());
    }
}

/// Also the regression test of the H5's DmaChannel::stop(): a timeout in the middle of a transfer, and a
/// RESET that a running channel ignores (it has to be suspended first), left the channel busy, so the
/// next transfer did not start.
void timeout() {
    const std::span tx = std::span{tx_memory}.first(largest);
    const std::span rx = std::span{rx_memory}.subspan(guard, largest);
    std::ranges::fill(tx, std::byte{0x77});
    std::ranges::fill(rx, untouched);
    static_assert(largest * 8 * 1000 / target::PolledSpi::bus_hz >= 3);  // ms; wait(0) gives up after 2 ticks
    if (Spi::transfer(tx, rx, 0)) {
        finish("a transfer longer than the timeout succeeded", largest);
    }
    const auto written = std::ranges::count(rx, std::byte{0x77});
    if (target::bytes_arrive_one_by_one && (written == 0 || written == static_cast<std::ptrdiff_t>(largest))) {
        finish("the timeout did not come during the transfer", static_cast<std::size_t>(written));
    }
    kernel.sleep(5);
    if (std::ranges::count(rx, std::byte{0x77}) != written) {
        finish("the DMA wrote after the timeout", largest);
    }
    for (std::size_t i = 0; i < tx.size(); ++i) {
        tx[i] = pattern(i, 5);
    }
    if (!Spi::transfer(tx, rx) || !std::ranges::equal(tx, rx)) {
        finish("the transfer after a timeout", largest);
    }
}

/// What the less urgent thread counts while 20 frames of 1514 bytes are read.
template <class Bus>
std::uint32_t counted() {
    const std::span rx = std::span{rx_memory}.subspan(guard, 1514);
    const std::uint32_t before = background.load();
    for (int i = 0; i < 20; ++i) {
        if (!Bus::read(rx, std::byte{0})) {
            finish("read while the other thread counts", rx.size());
        }
    }
    return background.load() - before;
}

void cpu_share() {
    const std::uint32_t polled = counted<target::PolledSpi>();
    const rtos::Tick start = kernel.now();
    const std::uint32_t by_dma = counted<Spi>();
    const rtos::Tick took = kernel.now() - start;
    const std::uint32_t before = background.load();
    kernel.sleep(took + 1);
    const std::uint32_t idle = background.load() - before;
    const std::uint32_t percent = by_dma * 100 / (idle + 1);
    target::print("spi dma: CPU left for other threads while 20 x 1514 bytes move: polled ");
    print_dec(polled * 100 / (idle + 1));
    target::print(" %, by DMA ");
    print_dec(percent);
    target::print(" %\n");
    if (percent < 80 || polled > idle / 20) {
        finish("the thread must sleep while the bytes move", percent);
    }
}

void main_thread(void*) {
    Spi::init();
    target::start_interrupt<Spi>();
    sizes_and_alignments();
    target::print("spi dma: sizes and alignments ok\n");
    other_memory();
    timeout();
    target::print("spi dma: timeout ok\n");
    cpu_share();
    finish({});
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

SPI_DMA_INTERRUPT(Spi)

int main() {
    target::init();
    target::print("\nrto5s SPI by DMA\n");
    kernel.create_thread(main_tcb, {.name = "main", .entry = &main_thread, .stack = main_stack, .priority = 10});
    kernel.create_thread(background_tcb,
                         {.name = "background", .entry = &background_thread, .stack = background_stack, .priority = 20});
    kernel.start();
}
