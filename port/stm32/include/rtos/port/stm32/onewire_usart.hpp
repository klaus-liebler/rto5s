// SPDX-License-Identifier: MIT
//
// 1-Wire master on a USART (concept rtos::devices::onewire::OneWireMaster), after Maxim's application
// note 214 "Using a UART to Implement a 1-Wire Bus Master": the USART's TX pin in half-duplex mode
// (HDSEL) and open drain is the 1-Wire line, with the bus' external pull-up (DS18B20: 4.7 kOhm). A reset
// is the byte 0xF0 at 9600 baud, a time slot one byte at 115200 baud; the USART receives what is on the
// line, so the echo tells presence, the bits read, and whether the line followed. Timing, limits and
// sources: rtos/devices/onewire_line.hpp (rto5s_config::onewire sets the baud rates).
//
// The chips bind it (stm32h5/onewire.hpp, stm32g4, stm32h7; the first-generation USART of the STM32F1 and
// F4 uses the same driver with its register layout, namespace v1):
//
//   RTOS_DMA_BUFFER h5::OneWireBuffer buffer;      // memory the DMA reaches, not cached
//   using TxDma = h5::DmaChannel<{.channel = 0, .request = h5::DmaRequest::Uart5Tx,
//                                 .direction = h5::DmaDirection::MemoryToPeripheral}>;
//   using RxDma = h5::DmaChannel<{.channel = 1, .request = h5::DmaRequest::Uart5Rx,
//                                 .direction = h5::DmaDirection::PeripheralToMemory}>;
//   using Bus = h5::OneWireUart<h5::UsartId::Uart5, {.kernel_hz = board::clocks.pclk1_hz(),
//                                                    .pin = {GpioPort::C, 12}}, TxDma, RxDma, buffer, Wait>;
//   Bus::init();                                   // clock, pin, DMA; then enable both interrupts:
//   extern "C" void UART5_IRQHandler() noexcept { Bus::on_usart_irq(); }
//   extern "C" void GPDMA1_CH1_IRQHandler() noexcept { Bus::on_dma_irq(); }
//   rtos::devices::Ds18b20Bus<Bus, 4> sensors;
//
// One transfer is up to eight slots, moved by DMA in both directions; the calling thread sleeps in Wait
// (onewire::TransferWait) until the USART's transmission complete interrupt - the end of the last stop
// bit, so the line has been high for tRSTH after a reset and for tREC after a slot.
//   * on_usart_irq() (irq_usart) signals Wait: a kernel-aware priority.
//   * on_dma_irq() (irq_dma, the receive channel) only switches the strong pullup on and calls no
//     kernel service. The DS18B20 wants the power within 10 us after the command (tSPON); the interrupt
//     comes about 4 us before the end of the last slot (the middle of the stop bit). A priority above the
//     kernel's (zero latency) keeps that whatever else runs.
//
// Strong pullup (write_byte_power, for parasite-powered devices): the pin becomes a push-pull output that
// drives high, until the next reset or transfer. The USART itself cannot do it: in half-duplex mode it
// releases its pin whenever nothing is sent. The switch changes the GPIO port's mode registers from the
// interrupt: do not reconfigure other pins of that port meanwhile.
//
// Presence is sampled in the middle of the 104 us bits after the reset pulse (about 52, 156 and 260 us
// after the line's release; AN214): a device that waits the maximum 60 us and then pulls low only for the
// minimum 60 us would fall between two samples.
//
// Registers: SVD STM32H563, STM32G431, STM32H743 (CR1 TCIE, CR3 HDSEL, DMAR, DMAT, ISR TC, ICR TCCF),
// STM32F103, STM32F407 (the same bits in SR, CR1, CR3). The FIFO stays off.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

#include "rtos/devices/onewire.hpp"
#include "rtos/devices/onewire_line.hpp"
#include "rtos/port/cortex_m/irq_mask.hpp"
#include "rtos/port/cortex_m/registers.hpp"
#include "rtos/port/stm32/gpio.hpp"
#include "rtos/port/stm32/rcc.hpp"
#include "rtos/port/stm32/usart.hpp"
#include "rtos/port/stm32/usart_v1.hpp"

namespace rtos::port::stm32 {

/// The slots of one transfer; in memory the DMA reaches (RTOS_DMA_BUFFER on the H5 and H7).
struct OneWireBuffer {
    std::array<std::uint8_t, 8> tx, rx;
};

struct OneWireUartConfig {
    std::uint32_t kernel_hz;  ///< kernel clock of the USART (normally its PCLK)
    gpio::Pin pin;            ///< a TX pin of the USART
};

namespace onewire_detail {
inline constexpr std::uint32_t cr1_tcie = 1u << 6;  // both generations
inline constexpr std::uint32_t cr3_hdsel = 1u << 3, cr3_dmar = 1u << 6, cr3_dmat = 1u << 7;
inline constexpr std::uint32_t cr3_value = cr3_hdsel | cr3_dmar | cr3_dmat;
inline constexpr std::uint32_t cr1_re = 1u << 2, cr1_te = 1u << 3;
}  // namespace onewire_detail

/// The registers of the USART with ISR/ICR/RDR/TDR (STM32H5, G4, H7).
template <UsartHw Hw>
struct OneWireUsartRegisters {
    static constexpr std::uintptr_t base = Hw.base, receive_address = Hw.base + 0x24, transmit_address = Hw.base + 0x28;
    static constexpr std::uint8_t irq = Hw.irq;

    static void enable_clock() noexcept { rcc::enable(Hw.gate); }
    static void open(std::uint32_t brr) noexcept {
        CR1::write(0);
        BRR::write(brr);
        CR2::write(0);
        CR3::write(onewire_detail::cr3_value);
        CR1::write(onewire_detail::cr1_te | onewire_detail::cr1_re | ue);
    }
    /// No old byte, error or transmission complete flag.
    static void clear() noexcept {
        (void)RDR::read();
        ICR::write(tc | 0xFu);  // TCCF; PECF, FECF, NECF, ORECF
    }
    static void clear_complete() noexcept { ICR::write(tc); }
    [[nodiscard]] static bool complete() noexcept { return (ISR::read() & tc) != 0; }
    static void complete_irq(bool on) noexcept {
        CR1::write((CR1::read() & ~onewire_detail::cr1_tcie) | (on ? onewire_detail::cr1_tcie : 0u));
    }

private:
    static constexpr std::uint32_t ue = 1u << 0, tc = 1u << 6;
    using CR1 = cortex_m::Reg<Hw.base + 0x00>;
    using CR2 = cortex_m::Reg<Hw.base + 0x04>;
    using CR3 = cortex_m::Reg<Hw.base + 0x08>;
    using BRR = cortex_m::Reg<Hw.base + 0x0C>;
    using ISR = cortex_m::Reg<Hw.base + 0x1C>;
    using ICR = cortex_m::Reg<Hw.base + 0x20>;
    using RDR = cortex_m::Reg<Hw.base + 0x24>;
};

namespace v1 {
/// The registers of the first-generation USART (STM32F1, F4): SR and one DR for both directions.
template <UsartHw Hw>
struct OneWireUsartRegisters {
    static constexpr std::uintptr_t base = Hw.base, receive_address = Hw.base + 0x04, transmit_address = Hw.base + 0x04;
    static constexpr std::uint8_t irq = Hw.irq;

    static void enable_clock() noexcept { rcc::enable(Hw.gate); }
    static void open(std::uint32_t brr) noexcept {
        CR1::write(0);
        BRR::write(brr);
        CR2::write(0);
        CR3::write(onewire_detail::cr3_value);
        CR1::write(onewire_detail::cr1_te | onewire_detail::cr1_re | ue);
    }
    static void clear() noexcept {
        (void)SR::read();  // SR, then DR: clears RXNE and the error flags
        (void)DR::read();
        clear_complete();
    }
    static void clear_complete() noexcept { SR::write(~tc); }  // rc_w0: ones leave the other flags alone
    [[nodiscard]] static bool complete() noexcept { return (SR::read() & tc) != 0; }
    static void complete_irq(bool on) noexcept {
        CR1::write((CR1::read() & ~onewire_detail::cr1_tcie) | (on ? onewire_detail::cr1_tcie : 0u));
    }

private:
    static constexpr std::uint32_t ue = 1u << 13, tc = 1u << 6;
    using SR = cortex_m::Reg<Hw.base + 0x00>;
    using DR = cortex_m::Reg<Hw.base + 0x04>;
    using BRR = cortex_m::Reg<Hw.base + 0x08>;
    using CR1 = cortex_m::Reg<Hw.base + 0x0C>;
    using CR2 = cortex_m::Reg<Hw.base + 0x10>;
    using CR3 = cortex_m::Reg<Hw.base + 0x14>;
};
}  // namespace v1

/// The strong pullup on the GPIO port with MODER/OTYPER (STM32H5, G4, H7, F4).
template <gpio::GpioHw Hw, gpio::Pin Pin>
struct OneWirePin {
    /// Released open-drain output first, then push-pull: no glitch on the line.
    static void strong_pullup() noexcept {
        const std::uint32_t m = cortex_m::mask_irq();
        gpio::detail::reg<Hw>(Pin.port, 0x18) = 1u << Pin.number;  // BSRR: high
        mode(1);                                                   // output
        open_drain(false);
        cortex_m::restore_irq(m);
    }
    /// Open drain again, then back to the USART.
    static void release() noexcept {
        const std::uint32_t m = cortex_m::mask_irq();
        open_drain(true);
        mode(2);  // alternate function
        cortex_m::restore_irq(m);
    }

private:
    static void mode(std::uint32_t value) noexcept {
        auto& r = gpio::detail::reg<Hw>(Pin.port, 0x00);
        r = (r & ~(3u << (2 * Pin.number))) | value << (2 * Pin.number);
    }
    static void open_drain(bool on) noexcept {
        auto& r = gpio::detail::reg<Hw>(Pin.port, 0x04);
        r = (r & ~(1u << Pin.number)) | (on ? 1u : 0u) << Pin.number;
    }
};

/// The master. `Regs`: OneWireUsartRegisters of the instance; `Line`: the pin (init(), strong_pullup(),
/// release()); `TxDma`, `RxDma`: the chip's DmaChannel for the USART's two requests.
template <class Regs, std::uint32_t KernelHz, class Line, class TxDma, class RxDma, OneWireBuffer& Buffer,
          devices::onewire::TransferWait Wait>
class OneWireUsart {
    using Direction = std::remove_cvref_t<decltype(TxDma::config.direction)>;
    static_assert(TxDma::config.direction == Direction::MemoryToPeripheral &&
                      RxDma::config.direction == Direction::PeripheralToMemory,
                  "1-Wire: TxDma moves memory to the USART, RxDma the USART to memory");
    static_assert(TxDma::config.memory_bytes == 1 && TxDma::config.peripheral_bytes == 1 && TxDma::config.memory_increment &&
                      RxDma::config.memory_bytes == 1 && RxDma::config.peripheral_bytes == 1 && RxDma::config.memory_increment,
                  "1-Wire: the DMA moves bytes, the memory address increments");
    static constexpr std::uint32_t reset_baud = config::onewire::uart_reset_baud, slot_baud = config::onewire::uart_slot_baud;
    static constexpr std::uint32_t reset_brr = (KernelHz + reset_baud / 2) / reset_baud;
    static constexpr std::uint32_t slot_brr = (KernelHz + slot_baud / 2) / slot_baud;
    static_assert(slot_brr >= 16 && reset_brr <= 0xFFFF,
                  "1-Wire: the USART's kernel clock does not reach both baud rates with 16x oversampling");
    // the pulses with the rounded dividers (the actual rates) are still inside the limits
    static_assert(devices::onewire::uart_line_timing(KernelHz / reset_brr, KernelHz / slot_brr).valid(),
                  "1-Wire: this kernel clock divides to a slot outside the limits");

public:
    static constexpr std::uintptr_t base = Regs::base;  ///< the USART (resource checks: rtos/distinct.hpp)
    static constexpr std::uint8_t irq_usart = Regs::irq, irq_dma = RxDma::irq;

    /// Clock, pin and DMA channels. The caller sets the priorities of irq_usart and irq_dma and enables them.
    static void init() noexcept {
        Regs::enable_clock();
        Regs::open(slot_brr);
        brr_ = slot_brr;
        power_ = false;
        powered_ = false;
        Line::init();
        TxDma::init();
        RxDma::init();
    }

    /// Reset pulse; true: at least one device answered. Ends a strong pullup.
    [[nodiscard]] static bool reset() noexcept {
        Buffer.tx[0] = devices::onewire::uart_reset_byte;
        return transfer(1, reset_brr, reset_baud, false) && devices::onewire::uart_presence(Buffer.rx[0]);
    }
    /// False: the line did not follow (shorted, no pull-up) or the transfer did not finish.
    [[nodiscard]] static bool write_byte(std::uint8_t byte) noexcept { return write(byte, false); }
    /// write_byte, then the strong pullup until the next operation.
    [[nodiscard]] static bool write_byte_power(std::uint8_t byte) noexcept { return write(byte, true); }

    [[nodiscard]] static std::optional<std::uint8_t> read_byte() noexcept {
        Buffer.tx.fill(devices::onewire::uart_slot(true));
        if (!slots(8, false)) {
            return std::nullopt;
        }
        std::uint8_t byte = 0;
        for (unsigned i = 0; i < 8; ++i) {
            byte = static_cast<std::uint8_t>(byte | (devices::onewire::uart_read_bit(Buffer.rx[i]) ? 1u << i : 0u));
        }
        return byte;
    }

    /// Two read slots, then the write slot of the direction: the devices' bit where they agree, `direction`
    /// where both answer.
    [[nodiscard]] static std::optional<devices::onewire::Triplet> triplet(bool direction) noexcept {
        Buffer.tx[0] = Buffer.tx[1] = devices::onewire::uart_slot(true);
        if (!slots(2, false)) {
            return std::nullopt;
        }
        const bool id = devices::onewire::uart_read_bit(Buffer.rx[0]);
        const bool complement = devices::onewire::uart_read_bit(Buffer.rx[1]);
        const bool taken = (id || complement) ? id : direction;
        Buffer.tx[0] = devices::onewire::uart_slot(taken);
        if (!slots(1, false) || Buffer.rx[0] != Buffer.tx[0]) {
            return std::nullopt;
        }
        return devices::onewire::Triplet{.id_bit = id, .complement_bit = complement, .direction = taken};
    }

    /// The strong pullup is on (write_byte_power).
    [[nodiscard]] static bool powered() noexcept { return powered_; }

    // ---- interrupts ----------------------------------------------------------------------------------

    /// The receive channel: the last slot of a write_byte_power is in. Calls no kernel service.
    static void on_dma_irq() noexcept {
        const bool complete = RxDma::done();
        RxDma::clear();
        if (power_ && complete) {
            power_ = false;
            Line::strong_pullup();
            powered_ = true;
        }
    }
    /// The USART: the last stop bit is out.
    static void on_usart_irq() noexcept {
        if (!Regs::complete()) {
            return;
        }
        if (RxDma::remaining() != 0) {
            Regs::clear_complete();  // the idle frame after TE, or a gap before the next byte: more to come
            return;
        }
        Regs::complete_irq(false);
        Wait::signal();
    }

private:
    static bool write(std::uint8_t byte, bool power) noexcept {
        for (unsigned i = 0; i < 8; ++i) {
            Buffer.tx[i] = devices::onewire::uart_slot(((byte >> i) & 1u) != 0);
        }
        return slots(8, power) && (!power || powered_) && Buffer.rx == Buffer.tx;
    }

    static bool slots(std::size_t n, bool power) noexcept { return transfer(n, slot_brr, slot_baud, power); }

    static bool transfer(std::size_t n, std::uint32_t brr, std::uint32_t baud, bool power) noexcept {
        Wait::reset();
        end_power();
        if (brr != brr_) {
            Regs::open(brr);
            brr_ = brr;
        }
        Regs::clear();
        power_ = power;
        __asm volatile("dsb" ::: "memory");  // the slots are in memory before the DMA reads them
        const bool started = RxDma::start(Regs::receive_address, Buffer.rx.data(), n, power) &&
                             TxDma::start(Regs::transmit_address, Buffer.tx.data(), n);
        bool ok = false;
        if (started) {
            Regs::complete_irq(true);
            // the frames and the idle frame the transmitter sends first after TE, twice, and a millisecond
            const auto frames_us = static_cast<std::uint32_t>(std::uint64_t{n + 1} * 10'000'000 / baud);
            ok = Wait::wait(2 * frames_us + 1000);
        }
        __asm volatile("dsb" ::: "memory");  // read what the DMA wrote
        if (!ok) {
            Regs::complete_irq(false);
            TxDma::stop();
            RxDma::stop();
            power_ = false;
            end_power();
            brr_ = 0;  // open() the USART again before the next transfer
        }
        return ok;
    }

    static void end_power() noexcept {
        if (powered_) {
            Line::release();
            powered_ = false;
        }
    }

    static inline std::uint32_t brr_ = 0;
    static inline volatile bool power_ = false;    ///< the running transfer ends with the strong pullup
    static inline volatile bool powered_ = false;  ///< the strong pullup is on
};

}  // namespace rtos::port::stm32
