// SPDX-License-Identifier: MIT
//
// ESP32-S3 board calibration for the board profile (docs/build-pipeline.md, "Board profile";
// docs/esp32s3-wifi-open.md): a RAM image (esptool --no-stub load-ram, nothing is flashed) that
// starts the PHY with a full calibration and prints its calibration data. The builder
// (tools/builder/rto5s_builder, CalibrateBoard) loads it, reads the lines and stores them in the
// board archive as esp32s3_phy.json; GenerateBoardProfile renders them into rtos_board_profile.hpp,
// and the firmware of that board then starts its PHY from them without calibrating.
//
// Output, one value per line (the builder parses these):
//   PHYCAL mac <aa:bb:cc:dd:ee:ff>      the chip's MAC (eFuse)
//   PHYCAL version <n>                  the PHY's calibration data version
//   PHYCAL max_tx_power_dbm <n>         the init parameters' power limit of this calibration
//   PHYCAL calibration_us <n>           the PHY's start (with a board profile: from its data)
//   PHYCAL data <offset> <hex>          32 bytes per line, phy_calibration_bytes in all
//   PHYCAL END
// Checks: the data carry the chip's MAC and pass the PHY's own check (version, checksum), i.e. a
// start from them takes no calibration; built with a board profile, whether the start used it.
// Ends with "SELFTEST RESULT: PASS/FAIL (k/n)".
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;

extern "C" {
int phy_rfcal_data_check(int compare, std::uint8_t* data, const std::uint8_t* init, int version) noexcept;
unsigned phy_get_rf_cal_version() noexcept;
void phy_get_mac_addr(std::uint8_t* mac) noexcept;
}

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 8;
};
using Kernel = rtos::Kernel<rtos::port::xtensa::XtensaPort, Config>;

struct WifiConfig {
    static constexpr std::size_t heap_bytes = 0;  // nothing allocates without the libraries
    static constexpr std::uint8_t base_priority = 4;
    static constexpr std::uint8_t lowest_priority = 15;
    static constexpr unsigned log_level = 2;  // errors, warnings
    static constexpr unsigned max_tx_power_dbm = 20;  // as the firmware (the profile records it)
};

constexpr s3::clock::ClockTree clocks{};

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)
RTOS_ESP32S3_WIFI_BIND(kernel, WifiConfig)

namespace {

using Adapter = rtos_esp32s3_wifi_adapter;

unsigned passed = 0;
unsigned failed = 0;

void report(std::string_view name, bool ok) {
    con::write(ok ? "[phycal] PASS " : "[phycal] FAIL ");
    con::write_dec(passed + failed + 1);
    con::write(" ");
    con::write(name);
    con::write("\n");
    (ok ? passed : failed)++;
}

void write_byte(std::uint8_t b) {
    constexpr char digits[] = "0123456789abcdef";
    con::put(digits[b >> 4]);
    con::put(digits[b & 0xF]);
}

void write_mac(std::span<const std::uint8_t> mac) {
    for (std::size_t i = 0; i < mac.size(); ++i) {
        if (i != 0) con::put(':');
        write_byte(mac[i]);
    }
}

Kernel::Thread main_thread;
alignas(16) std::array<std::byte, 8192> main_stack;

void main_entry(void*) {
    // on the board tools/esp32s3_ramrun.py opens the console only once esptool has let go of the
    // port: what comes before is lost
    kernel.sleep(1500);
    Adapter::start(kernel);
    const std::uint32_t t0 = s3::systimer::now32();
    Adapter::start_radio();
    const std::uint32_t us = (s3::systimer::now32() - t0) / (s3::systimer::hz / 1'000'000);

    std::array<std::uint8_t, wifi::phy_calibration_bytes> data{};
    const auto cal = Adapter::phy_calibration();
    std::memcpy(data.data(), cal.data(), data.size());
    std::array<std::uint8_t, 6> mac{};
    phy_get_mac_addr(mac.data());

    con::write("PHYCAL mac ");
    write_mac(mac);
    con::write("\nPHYCAL version ");
    con::write_dec(phy_get_rf_cal_version());
    con::write("\nPHYCAL max_tx_power_dbm ");
    con::write_dec(WifiConfig::max_tx_power_dbm);
    con::write("\nPHYCAL calibration_us ");
    con::write_dec(us);
    con::write("\n");
    for (std::size_t at = 0; at < data.size(); at += 32) {
        con::write("PHYCAL data ");
        con::write_hex(static_cast<std::uint32_t>(at));
        con::write(" ");
        for (std::size_t i = at; i < at + 32 && i < data.size(); ++i) {
            write_byte(data[i]);
        }
        con::write("\n");
        con::flush();
    }
    con::write("PHYCAL END\n");

    // esp_phy_calibration_data_t: version (4 bytes), then the MAC (6 bytes)
    report("the calibration data carry the chip's MAC",
           std::memcmp(data.data() + 4, mac.data(), mac.size()) == 0);
    auto check = data;
    report("the data pass the PHY's check (a start from them does not calibrate)",
           phy_rfcal_data_check(1, check.data(), nullptr, static_cast<int>(phy_get_rf_cal_version())) == 0);
    check[0x200] ^= 1;  // inside phy_param
    // Built with a board profile (RTOS_BOARD; the tests: tests/esp32s3_profile): of this chip, the
    // start took its data; of another chip, the PHY calibrated. Regression: the PHY's checksum does
    // not cover the chip (its MAC is only copied into the data), so without the adapter's own MAC
    // comparison another chip's valid profile was taken.
    if constexpr (rtos::board_profile::esp32s3_phy_calibration.size() != 0) {
        constexpr auto& stored = rtos::board_profile::esp32s3_phy_calibration;
        con::write("PHYCAL profile ");
        con::write(rtos::board_profile::id);
        con::write("\n");
        if (std::memcmp(stored.data() + 4, mac.data(), mac.size()) == 0) {
            report("the start used the board profile's calibration data", Adapter::phy_from_profile());
            report("they equal the data after the start", std::memcmp(stored.data(), data.data(), data.size()) == 0);
        } else {
            report("another chip's profile: the PHY calibrated", !Adapter::phy_from_profile());
        }
    }
    report("a changed byte fails it", phy_rfcal_data_check(1, check.data(), nullptr,
                                                           static_cast<int>(phy_get_rf_cal_version())) != 0);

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
    con::write("\nrto5s board calibration (PHY) - ESP32-S3\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(main_thread, {.name = "main", .entry = &main_entry, .stack = main_stack, .priority = 20});
    kernel.start();
}
