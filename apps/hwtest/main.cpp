// SPDX-License-Identifier: MIT
//
// Hardware test firmware of the Factory Control Unit revision 3 (boards/fcu_rev3, STM32H743): the
// board-level checks of the hardware end-to-end test (docs/hwtest.md). The PC side,
// tools/hwtest (C#), flashes this image over the ST-LINK, reads the console (USART3, ST-LINK VCP,
// 115200 8N1) and then tests the USB device this image leaves running.
//
// Console protocol, one line each, machine-readable:
//   HWTEST BEGIN <board> <mcu>
//   HWTEST INFO <key> <value>                   uid, mac, clocks
//   HWTEST CASE <id> PASS|FAIL|SKIP|UNSUPPORTED <detail>   one per check, in this order
//   HWTEST RESULT: PASS (p/n, s skipped, u unsupported)   or   HWTEST RESULT: FAIL (...)
//   HWTEST USB READY                             CDC-ACM echo on USB2_OTG_FS (VID 1209, PID 0002)
//
// Cases:
//   clock.source  HSE ready, PLL1 locked, SYSCLK switched to PLL1 (RCC CR, CFGR)
//   clock.ratio   SysTick and DWT_CYCCNT agree: 100 ticks = sysclk / 10 cycles (+-0.1 %)
//   cache         I- and D-cache on after board::init() (SCB CCR); Renode: UNSUPPORTED (no I-cache)
//   rng           1024 words from the RNG: no two equal neighbours, no stuck bit (each bit position
//                 seen as 0 and as 1), bit balance 48..52 %
//   eth.phy       LAN8742A soft reset and auto-negotiation started over MDIO (Ethernet::init)
//   eth.link      link within 5 s (a cable to the PC is part of the test set-up), speed, duplex
//   sd.card       identification, CSD capacity, block 0 read (read only: the card's data stays
//                 as it is); no card answers: SKIP (the detect input's level is only reported)
// Nothing here writes to the internal flash or to the card.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "board/chip.hpp"
#include "board/fcu.hpp"
#include "rtos/net/packet.hpp"
#include "rtos/port/cm7/cache.hpp"
#include "rtos/port/stm32h7/gpio.hpp"
#include "rtos/port/stm32h7/rcc.hpp"
#include "rtos/port/stm32h7/sdmmc.hpp"
#include "rtos/rtos.hpp"
#include "rtos/storage/sd_card.hpp"
#include "rtos/usb/cdc_acm.hpp"
#include "rtos/usb/descriptors.hpp"
#include "rtos/usb/device.hpp"

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 2;
    static constexpr std::size_t notify_slots = 1;
};
using Kernel = rtos::Kernel<board::Port, Config>;

}  // namespace

Kernel kernel;
RTOS_BOARD_BIND_KERNEL(kernel)

namespace {

namespace h7 = rtos::port::stm32h7;
namespace usb = rtos::usb;
using rtos::storage::SdStatus;

// ---- result lines ----------------------------------------------------------------------
std::uint32_t passed = 0, failed = 0, skipped = 0, unsupported = 0;

/// Unsupported: a mechanism the platform does not implement (an emulator gap, docs/testing.md);
/// the hardware test's runner accepts none, the Renode test exactly the known ones.
enum class Verdict : std::uint8_t { Pass, Fail, Skip, Unsupported };

/// "HWTEST CASE <id> <verdict> " - the caller prints the detail and the newline (end_case()).
void begin_case(std::string_view id, Verdict v) {
    (v == Verdict::Pass ? passed : v == Verdict::Fail ? failed : v == Verdict::Skip ? skipped : unsupported) += 1;
    board::print("HWTEST CASE ");
    board::print(id);
    board::print(v == Verdict::Pass   ? " PASS "
                 : v == Verdict::Fail ? " FAIL "
                 : v == Verdict::Skip ? " SKIP "
                                      : " UNSUPPORTED ");
}
void end_case() { board::print("\n"); }
void report(std::string_view id, Verdict v, std::string_view detail) {
    begin_case(id, v);
    board::print(detail);
    end_case();
}
Verdict verdict(bool ok) { return ok ? Verdict::Pass : Verdict::Fail; }

void print_hex_byte(std::uint8_t b) {
    constexpr std::string_view digits = "0123456789abcdef";
    const char s[2] = {digits[b >> 4], digits[b & 15]};
    board::print({s, 2});
}

// ---- cases -----------------------------------------------------------------------------
void check_clock_source() {
    const std::uint32_t cr = h7::rcc::CR::read();
    const std::uint32_t sws = (h7::rcc::CFGR::read() & h7::rcc::cfgr_sws_msk) >> h7::rcc::cfgr_sws_pos;
    const bool hse = (cr & h7::rcc::cr_hserdy) != 0, pll = (cr & h7::rcc::cr_pll1rdy) != 0;
    begin_case("clock.source", verdict(hse && pll && sws == h7::rcc::sw_pll1));
    board::print(hse ? "HSE ready, " : "HSE NOT ready, ");
    board::print(pll ? "PLL1 locked, " : "PLL1 NOT locked, ");
    board::print("SYSCLK source ");
    board::print_dec(sws);
    board::print(" (3 = PLL1), ");
    board::print_dec(board::sysclk_hz / 1'000'000);
    board::print(" MHz");
    end_case();
}

void check_clock_ratio() {
    kernel.sleep(1);  // start at a tick boundary
    const std::uint32_t c0 = board::CycleCounter::now();
    kernel.sleep(100);
    const std::uint32_t cycles = board::CycleCounter::now() - c0;
    constexpr std::uint32_t expected = board::sysclk_hz / 10;
    const std::uint32_t diff = cycles > expected ? cycles - expected : expected - cycles;
    begin_case("clock.ratio", verdict(diff <= expected / 1000));
    board::print("100 ticks = ");
    board::print_dec(cycles);
    board::print(" cycles, expected ");
    board::print_dec(expected);
    end_case();
}

void check_cache() {
    namespace cache = rtos::port::cm7::cache;
    bool i = cache::icache_enabled();
    const bool d = cache::dcache_enabled();
    if (!i) {
        // board::init() enables both. A core that does not keep CCR.IC set has no I-cache model
        // (Renode); a real Cortex-M7 keeps it, and then board::init() forgot it: FAIL.
        cache::enable_icache();
        if (!cache::icache_enabled()) {
            report("cache", Verdict::Unsupported, "CCR.IC does not stay set (no I-cache in this core model)");
            return;
        }
    }
    begin_case("cache", verdict(i && d));
    board::print(i ? "I-cache on, " : "I-cache was OFF after board::init(), ");
    board::print(d ? "D-cache on" : "D-cache OFF");
    end_case();
}

void check_rng() {
    board::Rng::init();
    std::uint32_t ones = 0, repeats = 0, previous = 0, any_set = 0, all_set = ~0u;
    constexpr std::uint32_t words = 1024;
    for (std::uint32_t n = 0; n < words; ++n) {
        const std::uint32_t r = board::Rng::next();
        ones += static_cast<std::uint32_t>(__builtin_popcount(r));
        repeats += n > 0 && r == previous ? 1u : 0u;
        previous = r;
        any_set |= r;
        all_set &= r;
    }
    const std::uint32_t permille = ones * 1000 / (words * 32);
    // no stuck bit: every bit position was 1 at least once and 0 at least once
    begin_case("rng", verdict(repeats == 0 && any_set == ~0u && all_set == 0 && permille >= 480 && permille <= 520));
    board::print_dec(words);
    board::print(" words, ");
    board::print_dec(repeats);
    board::print(" repeated neighbours, ones ");
    board::print_dec(permille);
    board::print(" permille, bits ever set ");
    board::print_hex(any_set);
    board::print(", always set ");
    board::print_hex(all_set);
    end_case();
}

// Ethernet: the driver brings up the MAC and the PHY; no frame is sent here (the network part
// of the end-to-end test runs fcu_net).
using Pool = rtos::net::PacketPool<12>;
RTOS_DMA_BUFFER Pool packet_pool;
RTOS_DMA_BUFFER board::Ethernet<Pool, 4> ethernet{packet_pool, board::mac_address(), board::phy_address};

void check_ethernet() {
    board::init_ethernet();
    const bool phy = ethernet.init(board::hclk_hz);
    report("eth.phy", verdict(phy), phy ? "LAN8742A reset, auto-negotiation started" : "PHY does not answer on MDIO");
    if (!phy) {
        report("eth.link", Verdict::Fail, "no PHY");
        return;
    }
    for (int i = 0; i < 50 && !ethernet.link_up(); ++i) {
        (void)ethernet.poll_link();
        kernel.sleep(100);
    }
    const bool up = ethernet.link_up();
    begin_case("eth.link", verdict(up));
    if (up) {
        board::print_dec(ethernet.speed_mbps());
        board::print(ethernet.full_duplex() ? " Mbit/s full duplex" : " Mbit/s half duplex");
    } else {
        board::print("no link within 5 s (cable to the PC?)");
    }
    end_case();
}

using SdHost = h7::Sdmmc<h7::SdmmcId::Sdmmc1, {.kernel_hz = board::pll1_q_hz, .cpu_hz = board::sysclk_hz}>;
SdHost sd_host;
rtos::storage::SdCard<SdHost> card{sd_host};
RTOS_SDMMC_BUFFER std::array<std::byte, rtos::storage::sd_block_size> block;  // IDMA: SDMMC1 reaches only this window

constexpr std::string_view sd_status_name(SdStatus s) {
    switch (s) {
        case SdStatus::Ok: return "ok";
        case SdStatus::Timeout: return "timeout";
        case SdStatus::CrcError: return "crc error";
        case SdStatus::CardError: return "card error";
        case SdStatus::NoCard: return "no card";
        case SdStatus::Unsupported: return "unsupported card";
        case SdStatus::NotReady: return "not ready";
    }
    return "?";
}

void check_sd_card() {
    board::init_sdcard();
    kernel.sleep(5);  // the detect input's pull-up
    // The detect level is reported, not trusted: the card's answer decides (NoCard: SKIP).
    const bool detect_high = h7::gpio::read(board::sdcard_detect_pin);
    SdStatus s = card.init();
    if (s == SdStatus::NoCard) {
        report("sd.card", Verdict::Skip, detect_high ? "no card answers (DET high)" : "no card answers (DET low)");
        return;
    }
    if (s == SdStatus::Ok) {
        s = card.read(0, block);
    }
    begin_case("sd.card", verdict(s == SdStatus::Ok));
    if (s == SdStatus::Ok) {
        board::print_dec(static_cast<std::uint32_t>(card.blocks() / 2048));
        board::print(card.high_capacity() ? " MB SDHC, block 0 read, signature " : " MB SDSC, block 0 read, signature ");
        print_hex_byte(static_cast<std::uint8_t>(block[510]));
        print_hex_byte(static_cast<std::uint8_t>(block[511]));
    } else {
        board::print(sd_status_name(s));
    }
    end_case();
}

// ---- USB: CDC-ACM echo, left running for the PC ----------------------------------------
constexpr usb::CdcAcmInfo acm_info{.interface = 0, .notify_ep = 0x81, .out_ep = 0x02, .in_ep = 0x82, .string = 4};
// pid.codes test PID 0x0002 (0x0001 is h743_usb's): the PC finds this port by it
constexpr auto device_descriptor = usb::device_descriptor({.vendor = 0x1209, .product = 0x0002});
constexpr auto configuration = usb::configuration_descriptor({.max_power_ma = 100}, usb::cdc_acm_function(acm_info));
constexpr std::array<std::string_view, 4> strings{"rto5s", "FCU hardware test", "0001", "rto5s hwtest echo"};

board::UsbDevice controller;
usb::CdcAcm<> acm{acm_info};
std::array<usb::Function*, 1> functions{&acm};
usb::Device<board::UsbDevice> device{controller, {device_descriptor, configuration, strings}, functions};

Kernel::Thread test_tcb;
alignas(8) std::array<std::byte, 8192> test_stack;

void run_usb() {
    board::init_usb();
    controller.start();
    board::nvic::ipr(board::UsbDevice::irq) = static_cast<std::uint8_t>(6u << (8 - board::irq_priority_bits));
    board::nvic::enable(board::UsbDevice::irq);
    device.connect();
    board::print("HWTEST USB READY\n");
    bool configured = false;
    std::array<std::byte, 128> buffer{};
    for (;;) {
        (void)kernel.notify_wait(0, 10);
        device.service();
        if (device.configured() != configured) {
            configured = device.configured();
            board::print(configured ? "usb: configured\n" : "usb: not configured\n");
        }
        if (const std::size_t n = acm.read(buffer); n > 0) {
            (void)acm.write(std::span(buffer).first(n));
            device.service();
        }
    }
}

void test_main(void*) {
    board::print("HWTEST INFO mac ");
    const auto mac = board::mac_address();
    for (std::size_t i = 0; i < mac.octets.size(); ++i) {
        if (i != 0) {
            board::print(":");
        }
        print_hex_byte(static_cast<std::uint8_t>(mac.octets[i]));
    }
    board::print("\nHWTEST INFO uid ");
    const auto* uid = reinterpret_cast<const volatile std::uint8_t*>(h7::uid_base);
    for (std::size_t i = 0; i < 12; ++i) {
        print_hex_byte(uid[11 - i]);
    }
    board::print("\nHWTEST INFO sysclk_hz ");
    board::print_dec(board::sysclk_hz);
    board::print("\n");

    check_clock_source();
    check_clock_ratio();
    check_cache();
    check_rng();
    check_ethernet();
    check_sd_card();

    board::print(failed == 0 ? "HWTEST RESULT: PASS (" : "HWTEST RESULT: FAIL (");
    board::print_dec(passed);
    board::print("/");
    board::print_dec(passed + failed);
    board::print(", ");
    board::print_dec(skipped);
    board::print(" skipped, ");
    board::print_dec(unsupported);
    board::print(" unsupported)\n");
    board::flush();
    run_usb();
}

}  // namespace

extern "C" void RTOS_BOARD_USB_IRQ_HANDLER() noexcept {
    controller.on_irq();
    kernel.notify_from_isr(test_tcb, 0, 1, rtos::NotifyAction::SetBits);
}

int main() {
    board::init();
    board::print("\nrto5s hwtest - ");
    board::print(board::mcu_name);
    board::print(" / Factory Control Unit\nHWTEST BEGIN fcu_rev");
    board::print_dec(board::revision);
    board::print(" ");
    board::print(board::mcu_name);
    board::print("\n");
    board::CycleCounter::enable();
    board::Port::configure(board::sysclk_hz, 1000);
    kernel.create_thread(test_tcb, {.name = "hwtest", .entry = &test_main, .stack = test_stack, .priority = 8});
    kernel.start();
}
