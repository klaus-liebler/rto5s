// SPDX-License-Identifier: MIT
//
// ESP32-S3 I2C master, polled: the configuration is a template argument; the clock source is the
// 40 MHz crystal (I2C_SCLK_SEL = 0, ESP-IDF's I2C_CLK_SRC_DEFAULT), so the bus clock does not
// depend on the CPU/APB clock tree. The bus timing is computed as ESP-IDF's
// i2c_ll_master_cal_bus_clk/i2c_ll_master_set_bus_timing do and checked at compile time.
//
// A transfer is one command list (COMD0..7: RSTART, WRITE, READ, STOP; the address byte goes
// through the TX FIFO like data) started with CTR.TRANS_START; write_read() waits for
// TRANS_COMPLETE or an error in INT_RAW. After an error (NACK, timeout, lost arbitration) the
// controller is reset and configured again, as ESP-IDF does on the ESP32-S3 (its FSM_RST does not
// reset the state machine reliably, i2c_ll.h). Transfers are limited by the 32-byte FIFOs: up to
// 31 bytes written and 32 read. The interface is the one of the STM32 drivers
// (rtos::devices::I2cController): applications and device drivers run on both. The pins (SCL/SDA: open drain, pull-up, through the GPIO matrix)
// are configured by the application (gpio::peripheral_inout with I2CEXTn_SCL/SDA).
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/i2c_reg.h, system_reg.h (clock
// gates, resets); sequences: esp_hal_i2c/esp32s3/include/hal/i2c_ll.h, esp_hal_i2c/i2c_hal.c
// (i2c_hal_master_init); command format: i2c_ll_hw_cmd_t.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/devices/i2c_target.hpp"
#include "rtos/port/esp32s3/chip.hpp"

namespace rtos::port::esp32s3 {

struct I2cConfig {
    std::uint32_t frequency_hz = 100'000;
    std::uint8_t glitch_filter = 7;  ///< SCL/SDA filter in source clock cycles (0: off); ESP-IDF's examples use 7
};

/// One I2C controller of the chip.
struct I2cHw {
    std::uintptr_t base;
    std::uint32_t gate_bit;  ///< SYSTEM_PERIP_CLK_EN0 / SYSTEM_PERIP_RST_EN0
    std::uint8_t source;     ///< interrupt matrix source (soc/interrupts.h, interrupt_core0_reg.h)
};

inline constexpr I2cHw i2c0_hw{0x6001'3000, 1u << 7, 42};   // I2C_EXT0, INTERRUPT_CORE0_I2C_EXT0_INTR_MAP_REG 0xA8
inline constexpr I2cHw i2c1_hw{0x6002'7000, 1u << 18, 43};  // I2C_EXT1, 0xAC

/// As stm32::I2cResult (rtos::devices::I2cController). BusError: SCL held low too long (the
/// controller's SCL_ST_TO / SCL_MAIN_ST_TO), Timeout: the transfer exceeded its time.
enum class I2cResult : std::uint8_t { Ok, Nack, BusError, ArbitrationLost, Timeout };

namespace i2c_detail {
inline constexpr std::uint32_t sclk_hz = 40'000'000;  // XTAL_CLK
inline constexpr std::size_t fifo_size = 32;
inline constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;

// register offsets
inline constexpr std::uintptr_t scl_low_period = 0x00, ctr = 0x04, sr = 0x08, to = 0x0C, fifo_conf = 0x18,
                                data = 0x1C, int_raw = 0x20, int_clr = 0x24, int_ena = 0x28, sda_hold = 0x30,
                                sda_sample = 0x34, scl_high_period = 0x38, scl_start_hold = 0x40,
                                scl_rstart_setup = 0x44, scl_stop_hold = 0x48, scl_stop_setup = 0x4C,
                                filter_cfg = 0x50, clk_conf = 0x54, comd0 = 0x58, int_status = 0x2C,
                                slave_addr = 0x10, scl_stretch_conf = 0x84;
// CTR
inline constexpr std::uint32_t sda_force_out = 1u << 0, scl_force_out = 1u << 1, ms_mode = 1u << 4,
                               trans_start = 1u << 5, conf_upgate = 1u << 11, slv_tx_auto_start_en = 1u << 12;
// SR
inline constexpr std::uint32_t slave_rw = 1u << 1, bus_busy = 1u << 4;
inline constexpr unsigned rxfifo_cnt_shift = 8, txfifo_cnt_shift = 18, stretch_cause_shift = 14;
inline constexpr std::uint32_t rxfifo_cnt_mask = 0x3F, txfifo_cnt_mask = 0x3F, stretch_cause_mask = 3;
// STRETCH_CAUSE (i2c_ll_slave_get_stretch_cause)
inline constexpr std::uint32_t stretch_address_match = 0, stretch_tx_empty = 1, stretch_rx_full = 2;
// TO
inline constexpr std::uint32_t time_out_en = 1u << 5;
// FIFO_CONF: its reset value (RXFIFO_WM_THRHD 11, TXFIFO_WM_THRHD 4, FIFO_PRT_EN), which ESP-IDF's
// master keeps (it changes the register only read-modify-write)
inline constexpr std::uint32_t fifo_conf_reset = 1u << 14 | 4u << 5 | 11u;
inline constexpr std::uint32_t rx_fifo_rst = 1u << 12, tx_fifo_rst = 1u << 13, fifo_prt_en = 1u << 14;
inline constexpr unsigned txfifo_wm_thrhd_shift = 5;
// INT_RAW / INT_CLR
inline constexpr std::uint32_t int_rxfifo_wm = 1u << 0, int_txfifo_wm = 1u << 1, int_slave_stretch = 1u << 16;
inline constexpr std::uint32_t int_end_detect = 1u << 3, int_arbitration_lost = 1u << 5,
                               int_trans_complete = 1u << 7, int_time_out = 1u << 8, int_nack = 1u << 10,
                               int_scl_st_to = 1u << 13, int_scl_main_st_to = 1u << 14;
// SCL_STRETCH_CONF: STRETCH_PROTECT_NUM [9:0], SLAVE_SCL_STRETCH_EN 10, SLAVE_SCL_STRETCH_CLR 11
inline constexpr std::uint32_t stretch_protect_max = 0x3FF, slave_scl_stretch_en = 1u << 10,
                               slave_scl_stretch_clr = 1u << 11;
// TO: TIME_OUT_VALUE [4:0]
inline constexpr std::uint32_t time_out_max = 0x1F;
// SCL_HIGH_PERIOD
inline constexpr unsigned scl_wait_high_shift = 9;
// FILTER_CFG
inline constexpr unsigned sda_filter_thres_shift = 4;
inline constexpr std::uint32_t scl_filter_en = 1u << 8, sda_filter_en = 1u << 9;
// CLK_CONF: SCLK_DIV_NUM [7:0], SCLK_SEL bit 20 (0: XTAL), SCLK_ACTIVE bit 21
inline constexpr std::uint32_t sclk_active = 1u << 21;
// COMD: byte_num [7:0], ack_en 8, ack_exp 9, ack_val 10, op_code [13:11]
inline constexpr std::uint32_t op_write = 1, op_stop = 2, op_read = 3, op_rstart = 6;
inline constexpr std::uint32_t ack_en = 1u << 8, ack_val = 1u << 10;
inline constexpr unsigned op_shift = 11;
[[nodiscard]] constexpr std::uint32_t command(std::uint32_t op, std::uint32_t bytes = 0, std::uint32_t flags = 0) noexcept {
    return op << op_shift | flags | bytes;
}

/// Polls `done` until it holds or `limit` ticks of `now` have passed. The deadline counts only if
/// `done` still fails when it is checked after the deadline: a thread preempted between polling
/// the hardware and reading the clock (the Wi-Fi start-up holds the CPU for more than the transfer timeout of 10-20 ms)
/// would otherwise abort a transfer that has completed meanwhile (host test
/// Esp32s3I2c.DeadlineAfterAPreemptionChecksTheHardwareAgain).
template <class Done, class Now>
[[nodiscard]] constexpr bool poll(Done done, Now now, std::uint32_t limit) noexcept {
    const std::uint32_t t0 = now();
    while (!done()) {
        if (now() - t0 > limit) {
            return done();
        }
    }
    return true;
}
}  // namespace i2c_detail

/// Register values of an I2cConfig (i2c_ll_master_cal_bus_clk + i2c_ll_master_set_bus_timing).
struct I2cTiming {
    std::uint32_t clkm_div, scl_low, scl_high, scl_wait_high, sda_hold, sda_sample, setup, hold, tout;
};

[[nodiscard]] constexpr I2cTiming i2c_timing(const I2cConfig& c) noexcept {
    using i2c_detail::sclk_hz;
    const std::uint32_t clkm_div = sclk_hz / (c.frequency_hz * 1024) + 1;
    const std::uint32_t sclk = sclk_hz / clkm_div;
    const std::uint32_t half = sclk / c.frequency_hz / 2;
    const std::uint32_t wait_high = c.frequency_hz >= 80'000 ? half / 2 - 2 : half / 4;
    std::uint32_t bits = 0;  // 32 - clz(5 * half): the timeout of about 10 bus cycles
    for (std::uint32_t v = 5 * half; v != 0; v >>= 1) {
        ++bits;
    }
    return {.clkm_div = clkm_div,
            .scl_low = half,
            .scl_high = half - wait_high,
            .scl_wait_high = wait_high,
            .sda_hold = half / 4,
            .sda_sample = half / 2,
            .setup = half,
            .hold = half,
            .tout = bits + 2};
}

/// The SCL frequency the timing gives (low + high + wait_high source cycles per period).
[[nodiscard]] constexpr std::uint32_t i2c_actual_hz(const I2cConfig& c) noexcept {
    const I2cTiming t = i2c_timing(c);
    return i2c_detail::sclk_hz / t.clkm_div / (t.scl_low + t.scl_high + t.scl_wait_high);
}

template <I2cConfig C>
consteval I2cTiming checked_i2c_timing() {
    constexpr I2cTiming t = i2c_timing(C);
    static_assert(C.frequency_hz >= 1'000 && C.frequency_hz <= 1'000'000, "I2C clock: 1 kHz .. 1 MHz (fast mode plus)");
    static_assert(t.clkm_div >= 1 && t.clkm_div - 1 <= 0xFF, "SCLK_DIV_NUM: 8 bits");
    static_assert(t.scl_low >= 2 && t.scl_low - 1 <= 0x1FF && t.scl_high <= 0x1FF && t.scl_wait_high <= 0x7F,
                  "SCL period fields: 9/9/7 bits");
    // i2c_ll_master_cal_bus_clk's HAL_ASSERT: the hardware samples SDA between wait_high and high
    static_assert(t.scl_wait_high < t.sda_sample && t.sda_sample < t.scl_high, "SDA sample point outside SCL high");
    static_assert(t.tout <= 0x1F, "TIME_OUT_VALUE: 5 bits");
    static_assert(C.glitch_filter <= 15, "FILTER_THRES: 4 bits");
    return t;
}

/// Polled I2C master on controller Hw; satisfies rtos::devices::I2cController.
template <I2cHw Hw, I2cConfig Config>
class I2cMaster {
public:
    using Result = I2cResult;
    static constexpr I2cTiming timing = checked_i2c_timing<Config>();

    /// Clock on, controller reset, master mode, bus timing; the pins are the application's.
    static void init() noexcept {
        using namespace i2c_detail;
        reg(perip_clk_en0) = reg(perip_clk_en0) | Hw.gate_bit;
        reg(perip_rst_en0) = reg(perip_rst_en0) | Hw.gate_bit;
        reg(perip_rst_en0) = reg(perip_rst_en0) & ~Hw.gate_bit;
        at(clk_conf) = (timing.clkm_div - 1) | sclk_active;  // XTAL, divider (i2c_ll_set_source_clk/master_set_bus_timing)
        // i2c_hal_master_init: master, open drain, no arbitration, MSB first, FIFOs reset
        at(ctr) = ms_mode | sda_force_out | scl_force_out;
        at(fifo_conf) = fifo_conf_reset | rx_fifo_rst | tx_fifo_rst;
        at(fifo_conf) = fifo_conf_reset;
        at(filter_cfg) = Config.glitch_filter == 0
                             ? 0
                             : Config.glitch_filter | std::uint32_t{Config.glitch_filter} << sda_filter_thres_shift |
                                   scl_filter_en | sda_filter_en;
        at(scl_low_period) = timing.scl_low - 1;
        at(scl_high_period) = timing.scl_high | timing.scl_wait_high << scl_wait_high_shift;
        at(sda_hold) = timing.sda_hold - 1;
        at(sda_sample) = timing.sda_sample - 1;
        at(scl_rstart_setup) = timing.setup - 1;
        at(scl_stop_setup) = timing.setup - 1;
        at(scl_start_hold) = timing.hold - 1;
        at(scl_stop_hold) = timing.hold - 1;
        at(to) = timing.tout | time_out_en;
        at(int_ena) = 0;
        at(int_clr) = ~0u;
        at(ctr) = at(ctr) | conf_upgate;
    }

    /// Writes `tx` to the device at 7-bit `address`, then (repeated start) reads `rx`; either may
    /// be empty (an empty pair probes the address). At most 31 bytes out and 32 in (the FIFOs).
    static Result write_read(std::uint8_t address, std::span<const std::byte> tx, std::span<std::byte> rx,
                             std::uint32_t timeout_us = 10'000) noexcept {
        using namespace i2c_detail;
        contract_assert(tx.size() <= fifo_size - 1 && rx.size() <= fifo_size && address < 0x80);
        const std::uint32_t limit = timeout_us * (systimer::hz / 1'000'000);
        // the bus free before the next START (ESP-IDF waits too: i2c_master.c, s_i2c_send_command_async)
        if (!poll([] { return (at(sr) & bus_busy) == 0; }, &systimer::now32, limit)) {
            last_error_ = at(int_raw) | 1u << 30;
            recover();
            return Result::Timeout;
        }
        at(fifo_conf) = fifo_conf_reset | rx_fifo_rst | tx_fifo_rst;
        at(fifo_conf) = fifo_conf_reset;
        at(int_clr) = ~0u;
        std::array<std::uint32_t, 8> cmd{};
        std::size_t n = 0;
        const auto addr = static_cast<std::uint32_t>(address) << 1;
        if (!tx.empty() || rx.empty()) {
            cmd[n++] = command(op_rstart);
            at(data) = addr;
            for (const std::byte b : tx) {
                at(data) = std::to_integer<std::uint32_t>(b);
            }
            cmd[n++] = command(op_write, static_cast<std::uint32_t>(1 + tx.size()), ack_en);
        }
        if (!rx.empty()) {
            cmd[n++] = command(op_rstart);
            at(data) = addr | 1u;
            cmd[n++] = command(op_write, 1, ack_en);
            if (rx.size() > 1) {
                cmd[n++] = command(op_read, static_cast<std::uint32_t>(rx.size() - 1));  // ACK each
            }
            cmd[n++] = command(op_read, 1, ack_val);  // NACK the last byte
        }
        cmd[n++] = command(op_stop);
        for (std::size_t i = 0; i < n; ++i) {
            at(comd0 + 4 * i) = cmd[i];
        }
        at(ctr) = at(ctr) | conf_upgate;
        at(ctr) = at(ctr) | trans_start;

        constexpr std::uint32_t bus_errors = int_time_out | int_scl_st_to | int_scl_main_st_to;
        constexpr std::uint32_t errors = int_nack | int_arbitration_lost | bus_errors;
        std::uint32_t raw = 0;
        if (!poll([&raw] { return ((raw = at(int_raw)) & (int_trans_complete | errors)) != 0; }, &systimer::now32, limit)) {
            last_error_ = raw | 1u << 31;
            recover();
            return Result::Timeout;
        }
        if ((raw & errors) != 0) {
            last_error_ = raw;
            recover();
            return (raw & int_nack) != 0 ? Result::Nack
                   : (raw & int_arbitration_lost) != 0 ? Result::ArbitrationLost
                                                       : Result::BusError;
        }
        for (std::byte& b : rx) {
            b = static_cast<std::byte>(at(data) & 0xFF);
        }
        return Result::Ok;
    }

    static Result write(std::uint8_t address, std::span<const std::byte> tx, std::uint32_t timeout_us = 10'000) noexcept {
        return write_read(address, tx, {}, timeout_us);
    }
    static Result read(std::uint8_t address, std::span<std::byte> rx, std::uint32_t timeout_us = 10'000) noexcept {
        return write_read(address, {}, rx, timeout_us);
    }

    /// Does a device answer at `address`? (address + write, no data)
    static bool probe(std::uint8_t address, std::uint32_t timeout_us = 2'000) noexcept {
        return write_read(address, {}, {}, timeout_us) == Result::Ok;
    }

    /// Register read: the 8-bit register number, repeated start, read (at most 32 bytes).
    static Result read_register(std::uint8_t address, std::uint8_t reg, std::span<std::byte> rx,
                                std::uint32_t timeout_us = 10'000) noexcept {
        const std::byte r{reg};
        return write_read(address, std::span(&r, 1), rx, timeout_us);
    }

    /// Register write: the 8-bit register number followed by `data` (at most 30 bytes).
    static Result write_register(std::uint8_t address, std::uint8_t reg, std::span<const std::byte> data,
                                 std::uint32_t timeout_us = 10'000) noexcept {
        contract_assert(data.size() <= i2c_detail::fifo_size - 2);
        std::array<std::byte, i2c_detail::fifo_size - 1> frame{};
        frame[0] = std::byte{reg};
        for (std::size_t i = 0; i < data.size(); ++i) {
            frame[1 + i] = data[i];
        }
        return write(address, std::span<const std::byte>(frame.data(), data.size() + 1), timeout_us);
    }

    [[nodiscard]] static bool busy() noexcept { return (at(i2c_detail::sr) & i2c_detail::bus_busy) != 0; }

    /// Reset the controller and set it up again (a bus that hangs after an error; the ESP32-S3's
    /// FSM_RST is not reliable, ESP-IDF resets the whole peripheral, s_i2c_hw_fsm_reset). A slave
    /// holding SDA low needs nine SCL pulses on the pins - the board's job.
    static void recover() noexcept { init(); }

    /// INT_RAW of the last failed transfer (bit 31: the software timeout, bit 30: the bus stayed
    /// busy), for diagnosis.
    [[nodiscard]] static std::uint32_t last_error() noexcept { return last_error_; }

private:
    static volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
    static volatile std::uint32_t& at(std::uintptr_t offset) noexcept { return reg(Hw.base + offset); }

    static inline std::uint32_t last_error_ = 0;
};


struct I2cTargetConfig {
    std::uint8_t address;            ///< 7-bit target address
    std::uint8_t glitch_filter = 7;  ///< as I2cConfig
    std::uint8_t read_ahead = 4;     ///< bytes in the TX FIFO ahead of the controller's reads (1..16)
};

/// I2C target (slave) on controller Hw: the bus events go to a handler
/// (rtos::devices::I2cTargetHandler, e.g. EepromTarget); satisfies rtos::devices::I2cTargetDriver.
/// The application routes Hw.source to a level-1 CPU interrupt and calls on_interrupt() from it (as
/// the UART). SCL stretching: the controller holds the clock after a read's address
/// (STRETCH_CAUSE address match, the handler's start(true) runs and the TX FIFO is filled) and while
/// the TX FIFO is empty or the RX FIFO full, as ESP-IDF's i2c_slave.c uses it. Received bytes are
/// handed over when the RX FIFO reaches its threshold, at a read's address match (the write part of
/// a write-then-read) and at the end of the transfer. Sequence: i2c_slave.c (i2c_new_slave_device,
/// i2c_slave_isr_handler), i2c_hal_slave_init.
template <I2cHw Hw, I2cTargetConfig Config, devices::I2cTargetHandler Handler>
class I2cTarget {
    static_assert(Config.address < 0x80, "7-bit address");
    static_assert(Config.read_ahead >= 1 && Config.read_ahead <= 16, "read_ahead: 1..16 of the 32-byte FIFO");
    static_assert(Config.glitch_filter <= 15, "FILTER_THRES: 4 bits");

public:
    static constexpr std::uint8_t address = Config.address;
    static constexpr unsigned source = Hw.source;

    static void init(Handler& handler) noexcept {
        using namespace i2c_detail;
        handler_ = &handler;
        active_ = reading_ = false;
        reg(perip_clk_en0) = reg(perip_clk_en0) | Hw.gate_bit;
        reg(perip_rst_en0) = reg(perip_rst_en0) | Hw.gate_bit;
        reg(perip_rst_en0) = reg(perip_rst_en0) & ~Hw.gate_bit;
        at(clk_conf) = sclk_active;  // XTAL, undivided: the filter and the sampling run on it
        // i2c_hal_slave_init: slave, open drain, no arbitration, MSB first; the TX side starts
        // by itself when addressed for a read (i2c_ll_slave_enable_auto_start)
        at(ctr) = sda_force_out | scl_force_out | slv_tx_auto_start_en;
        at(fifo_conf) = fifo_prt_en | std::uint32_t{Config.read_ahead / 2} << txfifo_wm_thrhd_shift |
                        rx_threshold | rx_fifo_rst | tx_fifo_rst;
        at(fifo_conf) = fifo_prt_en | std::uint32_t{Config.read_ahead / 2} << txfifo_wm_thrhd_shift | rx_threshold;
        at(filter_cfg) = Config.glitch_filter == 0
                             ? 0
                             : Config.glitch_filter | std::uint32_t{Config.glitch_filter} << sda_filter_thres_shift |
                                   scl_filter_en | sda_filter_en;
        at(sda_hold) = 10;  // i2c_ll_set_sda_timing(10, 10), XTAL cycles
        at(sda_sample) = 10;
        at(to) = time_out_max | time_out_en;
        at(slave_addr) = Config.address;
        at(scl_stretch_conf) = stretch_protect_max | slave_scl_stretch_en;
        at(scl_stretch_conf) = stretch_protect_max | slave_scl_stretch_en | slave_scl_stretch_clr;
        at(int_clr) = ~0u;
        at(int_ena) = int_rxfifo_wm | int_trans_complete | int_slave_stretch;
        at(ctr) = at(ctr) | conf_upgate;
    }

    /// Off the bus: interrupts off, clock gated.
    static void disable() noexcept {
        using namespace i2c_detail;
        at(int_ena) = 0;
        at(int_clr) = ~0u;
        reg(perip_clk_en0) = reg(perip_clk_en0) & ~Hw.gate_bit;
    }

    static void on_interrupt() noexcept {
        using namespace i2c_detail;
        const std::uint32_t status = at(int_status);
        at(int_clr) = status;
        const std::uint32_t sr_now = at(sr);
        drain_rx();
        if ((status & int_trans_complete) != 0 && active_) {
            // STOP: what is left in the TX FIFO was read ahead and never sent
            const std::size_t unsent = reading_ ? (sr_now >> txfifo_cnt_shift) & txfifo_cnt_mask : 0;
            handler_->stop(unsent);
            if (reading_) {
                at(fifo_conf) = at(fifo_conf) | tx_fifo_rst;
                at(fifo_conf) = at(fifo_conf) & ~tx_fifo_rst;
                at(int_ena) = at(int_ena) & ~int_txfifo_wm;
            }
            active_ = reading_ = false;
        }
        if ((status & int_slave_stretch) != 0) {
            const std::uint32_t cause = (sr_now >> stretch_cause_shift) & stretch_cause_mask;
            if (cause == stretch_address_match) {
                const bool read = (sr_now & slave_rw) != 0;
                begin(read);
                if (read) {
                    fill_tx();
                    at(int_ena) = at(int_ena) | int_txfifo_wm;
                }
            } else if (cause == stretch_tx_empty) {
                fill_tx();
            }
            at(scl_stretch_conf) = stretch_protect_max | slave_scl_stretch_en | slave_scl_stretch_clr;
        }
        if ((status & int_txfifo_wm) != 0 && reading_) {
            fill_tx();
        }
    }

private:
    static constexpr std::uint32_t rx_threshold = 8;  // RXFIFO_WM_THRHD

    static void begin(bool read) noexcept {
        handler_->start(read);
        active_ = true;
        reading_ = read;
    }

    /// received bytes to the handler (a write transfer begins with the first of them)
    static void drain_rx() noexcept {
        using namespace i2c_detail;
        for (std::uint32_t n = (at(sr) >> rxfifo_cnt_shift) & rxfifo_cnt_mask; n != 0; --n) {
            const auto b = static_cast<std::byte>(at(data) & 0xFF);
            if (!active_ || reading_) {
                begin(false);
            }
            handler_->write(b);
        }
    }

    /// the TX FIFO up to read_ahead bytes
    static void fill_tx() noexcept {
        using namespace i2c_detail;
        for (std::uint32_t n = (at(sr) >> txfifo_cnt_shift) & txfifo_cnt_mask; n < Config.read_ahead; ++n) {
            at(data) = std::to_integer<std::uint32_t>(handler_->read());
        }
    }

    static volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
    static volatile std::uint32_t& at(std::uintptr_t offset) noexcept { return reg(Hw.base + offset); }

    static inline Handler* handler_ = nullptr;
    static inline bool active_ = false;
    static inline bool reading_ = false;
};

}  // namespace rtos::port::esp32s3
