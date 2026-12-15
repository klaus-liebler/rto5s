// SPDX-License-Identifier: MIT
//
// ESP32-S3 Wi-Fi, phase 4 of docs/esp32s3-wifi-open.md: the own PHY functions that compute
// without touching the radio, against libphy's on random inputs. The trace check
// (esp32s3_wifi_phy_trace_qemu) compares one start-up; it never reaches the branches that other
// init data, other channels or positive digital gains take. Here libphy's object files of the
// compared functions are linked a second time with their functions renamed to ref_<name>
// (port/esp32s3/wifi/phy/diff_ref.txt), and both versions get the same inputs.
//
// The radio is started first: the functions call each other through the ROM's function table.
// Ends with "SELFTEST RESULT: PASS/FAIL (k/n)".
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;

// The compared functions: the own ones (port/esp32s3/wifi/src) and libphy's (ref_).
#define RTOS_PHY_DIFF_DECLARE(ret, name, params) \
    extern "C" ret name params noexcept;         \
    extern "C" ret ref_##name params noexcept;
RTOS_PHY_DIFF_DECLARE(void, dig_gain_check, (std::uint16_t*, std::int16_t*))
RTOS_PHY_DIFF_DECLARE(std::uint8_t, get_tx_gain_value,
                      (std::uint8_t, std::int16_t, std::int16_t, std::uint8_t*, std::uint16_t*, std::int16_t*,
                       const std::uint8_t*, const std::uint16_t*, const std::int16_t*, std::uint8_t, std::int8_t))
RTOS_PHY_DIFF_DECLARE(void, ram_get_rate_fcc_index,
                      (std::uint8_t, std::uint8_t*, const std::uint8_t*, const std::uint8_t*))
RTOS_PHY_DIFF_DECLARE(void, ram_get_chan_target_power,
                      (std::uint8_t, std::int8_t, std::int8_t*, const std::uint8_t*, std::uint8_t, const std::uint8_t*,
                       const std::uint8_t*))
RTOS_PHY_DIFF_DECLARE(std::uint8_t, bt_chan_pwr_interp, (const std::uint8_t*, std::uint8_t))
RTOS_PHY_DIFF_DECLARE(void, ram_wifi_get_tx_gain,
                      (std::uint8_t, std::uint8_t*, const std::int8_t*, std::int8_t, std::int8_t, const std::uint8_t*,
                       const std::uint16_t*, const std::int16_t*, std::int8_t*, std::uint16_t*, std::uint8_t*,
                       std::uint8_t*, std::uint8_t))
RTOS_PHY_DIFF_DECLARE(void, ram_bt_get_tx_gain,
                      (const std::uint8_t*, std::int8_t, std::int8_t, const std::uint8_t*, const std::uint16_t*,
                       const std::int16_t*, std::int8_t*, std::uint8_t*, std::uint8_t, std::int8_t, std::uint8_t))

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 8;
};
using Kernel = rtos::Kernel<rtos::port::xtensa::XtensaPort, Config>;

struct WifiConfig {
    static constexpr std::size_t heap_bytes = 0;
    static constexpr std::uint8_t base_priority = 4;
    static constexpr std::uint8_t lowest_priority = 15;
    static constexpr unsigned log_level = 2;
    static constexpr unsigned max_tx_power_dbm = 20;
};

constexpr s3::clock::ClockTree clocks{};

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)
RTOS_ESP32S3_WIFI_BIND(kernel, WifiConfig)

namespace {

using Adapter = rtos_esp32s3_wifi_adapter;

constexpr unsigned cases = 2000;

unsigned passed = 0;
unsigned failed = 0;

void report(std::string_view name, unsigned mismatches) {
    con::write(mismatches == 0 ? "[phy-diff] PASS " : "[phy-diff] FAIL ");
    con::write_dec(passed + failed + 1);
    con::write(" ");
    con::write(name);
    if (mismatches != 0) {
        con::write(": ");
        con::write_dec(mismatches);
        con::write(" of ");
        con::write_dec(cases);
        con::write(" differ");
    }
    con::write("\n");
    (mismatches == 0 ? passed : failed)++;
}

/// xorshift32: the same inputs in every run
struct Random {
    std::uint32_t state = 0x2545'F491;
    std::uint32_t next() noexcept {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    }
    std::uint32_t below(std::uint32_t n) noexcept { return next() % n; }
    std::int32_t between(std::int32_t lo, std::int32_t hi) noexcept {
        return lo + static_cast<std::int32_t>(below(static_cast<std::uint32_t>(hi - lo + 1)));
    }
    template <typename T, std::size_t N>
    void fill(std::array<T, N>& a) noexcept {
        for (auto& v : a) {
            v = static_cast<T>(next());
        }
    }
};
Random rnd;

/// A baseband gain word: mostly one of the five that the tables hold.
std::uint16_t bb_word() noexcept {
    constexpr std::array<std::uint16_t, 5> words = {0, 32, 128, 160, 256};
    return rnd.below(4) != 0 ? words[rnd.below(5)] : static_cast<std::uint16_t>(rnd.next());
}

/// A falling power table (0.25 dB), as libphy's are: steps of 1..16 from up to 60.
template <std::size_t N>
std::array<std::int16_t, N> power_table() noexcept {
    std::array<std::int16_t, N> t;
    std::int16_t v = static_cast<std::int16_t>(rnd.between(0, 60));
    for (auto& e : t) {
        e = v;
        v = static_cast<std::int16_t>(v - rnd.between(1, 16));
    }
    return t;
}

unsigned diff_dig_gain_check() {
    unsigned bad = 0;
    for (unsigned i = 0; i < cases; ++i) {
        std::uint16_t bb = bb_word();
        std::int16_t dig = static_cast<std::int16_t>(rnd.between(-40, 40));
        if (rnd.below(4) == 0) {
            dig = static_cast<std::int16_t>(rnd.next());
        }
        std::uint16_t bb_ref = bb;
        std::int16_t dig_ref = dig;
        dig_gain_check(&bb, &dig);
        ref_dig_gain_check(&bb_ref, &dig_ref);
        bad += bb != bb_ref || dig != dig_ref;
    }
    return bad;
}

unsigned diff_get_tx_gain_value() {
    unsigned bad = 0;
    for (unsigned i = 0; i < cases; ++i) {
        const auto power = power_table<18>();
        std::array<std::uint8_t, 18> gain;
        std::array<std::uint16_t, 18> bb;
        rnd.fill(gain);
        rnd.fill(bb);
        const auto count = static_cast<std::uint8_t>(rnd.below(2) != 0 ? 18 : 14);
        const auto index = static_cast<std::uint8_t>(rnd.below(count));
        const auto cal = static_cast<std::int16_t>(rnd.between(-40, 40));
        const auto target = static_cast<std::int16_t>(rnd.between(-300, 120));
        const auto limit = static_cast<std::int8_t>(rnd.below(2) != 0 ? 0 : rnd.between(-16, 8));
        std::uint8_t g = 0;
        std::uint8_t g_ref = 0;
        std::uint16_t b = 0;
        std::uint16_t b_ref = 0;
        std::int16_t r = 0;
        std::int16_t r_ref = 0;
        const auto at = get_tx_gain_value(index, cal, target, &g, &b, &r, gain.data(), bb.data(), power.data(), count,
                                          limit);
        const auto at_ref = ref_get_tx_gain_value(index, cal, target, &g_ref, &b_ref, &r_ref, gain.data(), bb.data(),
                                                  power.data(), count, limit);
        bad += at != at_ref || g != g_ref || b != b_ref || r != r_ref;
    }
    return bad;
}

unsigned diff_target_power() {
    unsigned bad = 0;
    for (unsigned i = 0; i < cases; ++i) {
        std::array<std::uint8_t, 3 * 14 + 2> per_channel;
        std::array<std::uint8_t, 9> per_band;
        std::array<std::uint8_t, 14> rate_power;
        rnd.fill(per_channel);
        rnd.fill(per_band);
        for (auto& v : rate_power) {
            v = static_cast<std::uint8_t>(rnd.below(4) != 0 ? rnd.between(40, 90) : rnd.next());
        }
        const auto channel = static_cast<std::uint8_t>(rnd.between(1, 14));
        std::array<std::uint8_t, 4> limits{};
        std::array<std::uint8_t, 4> limits_ref{};
        ram_get_rate_fcc_index(channel, limits.data(), per_channel.data() + 1, per_band.data());
        ref_ram_get_rate_fcc_index(channel, limits_ref.data(), per_channel.data() + 1, per_band.data());
        const auto limit = static_cast<std::int8_t>(rnd.below(2) != 0 ? 100 : rnd.between(-20, 100));
        const auto fcc = static_cast<std::uint8_t>(rnd.below(3));
        std::array<std::int8_t, 14> out{};
        std::array<std::int8_t, 14> out_ref{};
        ram_get_chan_target_power(channel, limit, out.data(), rate_power.data(), fcc, per_channel.data() + 1,
                                  per_band.data());
        ref_ram_get_chan_target_power(channel, limit, out_ref.data(), rate_power.data(), fcc, per_channel.data() + 1,
                                      per_band.data());
        bad += limits != limits_ref || out != out_ref;
    }
    return bad;
}

unsigned diff_bt_chan_pwr_interp() {
    unsigned bad = 0;
    for (unsigned i = 0; i < cases; ++i) {
        std::array<std::uint8_t, 3> table;
        rnd.fill(table);
        const auto channel = static_cast<std::uint8_t>(rnd.below(4) != 0 ? rnd.below(79) : rnd.next());
        bad += bt_chan_pwr_interp(table.data(), channel) != ref_bt_chan_pwr_interp(table.data(), channel);
    }
    return bad;
}

unsigned diff_wifi_get_tx_gain() {
    unsigned bad = 0;
    for (unsigned i = 0; i < cases; ++i) {
        const auto power = power_table<18>();
        std::array<std::uint8_t, 18> gain;
        std::array<std::uint16_t, 18> bb;
        rnd.fill(gain);
        for (auto& w : bb) {
            w = bb_word();
        }
        std::array<std::int8_t, 14> target;
        for (auto& t : target) {
            t = static_cast<std::int8_t>(rnd.between(30, 90));
        }
        std::array<std::uint8_t, 3> cal;
        for (auto& c : cal) {
            c = static_cast<std::uint8_t>(rnd.between(-16, 30));
        }
        const auto channel = static_cast<std::uint8_t>(rnd.between(1, 14));
        const auto base = static_cast<std::int8_t>(rnd.between(30, 70));
        const auto backoff = static_cast<std::int8_t>(rnd.between(-20, 20));
        std::array<std::int8_t, 14> dig{};
        std::array<std::int8_t, 14> dig_ref{};
        std::array<std::uint16_t, 14> bb_out{};
        std::array<std::uint16_t, 14> bb_out_ref{};
        std::array<std::uint8_t, 14> gain_out{};
        std::array<std::uint8_t, 14> gain_out_ref{};
        ram_wifi_get_tx_gain(channel, cal.data(), target.data(), base, backoff, gain.data(), bb.data(), power.data(),
                             dig.data(), bb_out.data(), gain_out.data(), nullptr, 0);
        ref_ram_wifi_get_tx_gain(channel, cal.data(), target.data(), base, backoff, gain.data(), bb.data(),
                                 power.data(), dig_ref.data(), bb_out_ref.data(), gain_out_ref.data(), nullptr, 0);
        bad += dig != dig_ref || bb_out != bb_out_ref || gain_out != gain_out_ref;
    }
    return bad;
}

unsigned diff_bt_get_tx_gain() {
    unsigned bad = 0;
    for (unsigned i = 0; i < cases; ++i) {
        const auto power = power_table<14>();
        std::array<std::uint8_t, 14> gain;
        std::array<std::uint16_t, 14> bb;
        rnd.fill(gain);
        rnd.fill(bb);
        std::array<std::uint8_t, 4> param;
        rnd.fill(param);
        param[1] = static_cast<std::uint8_t>(rnd.between(-30, 30));
        const auto cal = static_cast<std::int8_t>(rnd.between(-40, 40));
        const auto backoff = static_cast<std::int8_t>(rnd.between(-20, 20));
        const auto start = static_cast<std::uint8_t>(rnd.below(2) != 0 ? 0xA0 : rnd.next());
        const auto step = static_cast<std::int8_t>(rnd.below(2) != 0 ? 3 : rnd.between(-8, 8));
        std::array<std::int8_t, 16> dig{};
        std::array<std::int8_t, 16> dig_ref{};
        std::array<std::uint8_t, 16> gain_out{};
        std::array<std::uint8_t, 16> gain_out_ref{};
        ram_bt_get_tx_gain(param.data(), cal, backoff, gain.data(), bb.data(), power.data(), dig.data(), gain_out.data(),
                           start, step, 0);
        ref_ram_bt_get_tx_gain(param.data(), cal, backoff, gain.data(), bb.data(), power.data(), dig_ref.data(),
                               gain_out_ref.data(), start, step, 0);
        bad += dig != dig_ref || gain_out != gain_out_ref;
    }
    return bad;
}

Kernel::Thread main_thread;
alignas(16) std::array<std::byte, 8192> main_stack;

void main_entry(void*) {
    Adapter::start(kernel);
    Adapter::start_radio();
    report("dig_gain_check", diff_dig_gain_check());
    report("get_tx_gain_value", diff_get_tx_gain_value());
    report("ram_get_rate_fcc_index, ram_get_chan_target_power", diff_target_power());
    report("bt_chan_pwr_interp", diff_bt_chan_pwr_interp());
    report("ram_wifi_get_tx_gain", diff_wifi_get_tx_gain());
    report("ram_bt_get_tx_gain", diff_bt_get_tx_gain());
    con::write(failed == 0 ? "SELFTEST RESULT: PASS (" : "SELFTEST RESULT: FAIL (");
    con::write_dec(passed);
    con::write("/");
    con::write_dec(passed + failed);
    con::write(")\n");
    con::flush();
}

}  // namespace

int main() {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    con::write("\nrto5s ESP32-S3 Wi-Fi phase 4: own PHY functions against libphy's\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(main_thread, {.name = "main", .entry = &main_entry, .stack = main_stack, .priority = 20});
    kernel.start();
}
