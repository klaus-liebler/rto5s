// SPDX-License-Identifier: MIT
//
// I2C target (slave) mode, chip-independent: the chip drivers (stm32::I2cTarget,
// stm32::v1::I2cTarget, esp32s3::I2cTarget) report the bus events of their own address to a
// handler; what the target does with them is the handler's. One interface on every chip, as the
// master's rtos::devices::I2cController.
//
// Events, in interrupt context, with the clock stretched while the handler runs (keep them short):
//   start(read)     the controller addressed us; read: it is going to read
//   write(byte)     a byte the controller wrote
//   read() -> byte  the next byte to send; the chips fetch it ahead of the clock (a TX register or
//                   FIFO), so the controller may end the read before it is sent:
//   stop(unsent)    end of the transfer (STOP, or a repeated START to another transfer: then start()
//                   follows) with the number of bytes read() supplied that never went out
//
// EepromTarget: the chip behaves like an I2C EEPROM (24Cxx): a write sets the memory address (1 or
// 2 bytes) and stores the bytes behind it, a read returns bytes from the address on; the address
// counts up and wraps at the end of the memory. Two hooks for the application:
//   pre_read(memory, address)          before the first byte of a read is sent: refresh the memory
//                                      from the live values (still clock-stretched)
//   post_write(memory, address, length) after a write with data: the bytes are in the memory
// (`memory` is the whole memory; a write longer than it wraps, `length` is then capped.)
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

namespace rtos::devices {

/// What a chip's I2C target driver calls.
template <class H>
concept I2cTargetHandler = requires(H& h, bool read, std::byte b, std::size_t unsent) {
    { h.start(read) } noexcept;
    { h.write(b) } noexcept;
    { h.read() } noexcept -> std::same_as<std::byte>;
    { h.stop(unsent) } noexcept;
};

/// The common interface of the chips' target drivers (the 7-bit address and the pins are in the
/// driver's configuration): init(handler) sets the controller up and enables its interrupt,
/// on_interrupt() is the interrupt handler, disable() lets go of the bus.
template <class T, class H>
concept I2cTargetDriver = I2cTargetHandler<H> && requires(H& handler) {
    T::init(handler);
    T::on_interrupt();
    T::disable();
};

/// The default hooks: nothing to do.
struct NoEepromHooks {
    void pre_read(std::span<std::byte>, std::uint16_t) noexcept {}
    void post_write(std::span<std::byte>, std::uint16_t, std::size_t) noexcept {}
};

template <class H>
concept EepromHooks = requires(H& h, std::span<std::byte> memory, std::uint16_t address, std::size_t length) {
    { h.pre_read(memory, address) } noexcept;
    { h.post_write(memory, address, length) } noexcept;
};

/// An I2C EEPROM of `Size` bytes with `AddressBytes` (1 or 2, big-endian) of memory address.
template <std::size_t Size, std::size_t AddressBytes = 1, EepromHooks Hooks = NoEepromHooks>
class EepromTarget {
    static_assert(AddressBytes == 1 || AddressBytes == 2);
    static_assert(Size >= 1 && Size <= (AddressBytes == 1 ? 256u : 65536u), "the address bytes must reach the whole memory");

public:
    constexpr EepromTarget() noexcept = default;
    constexpr explicit EepromTarget(Hooks hooks) noexcept : hooks_(hooks) {}

    /// The memory: the application fills it (best in pre_read) and reads what was written.
    [[nodiscard]] std::span<std::byte, Size> memory() noexcept { return memory_; }
    [[nodiscard]] std::span<const std::byte, Size> memory() const noexcept { return memory_; }
    [[nodiscard]] Hooks& hooks() noexcept { return hooks_; }
    /// The address the next byte is read from or written to.
    [[nodiscard]] std::uint16_t address() const noexcept { return pointer_; }

    // ---- I2cTargetHandler ----
    void start(bool read) noexcept {
        finish_write();
        reading_ = read;
        address_bytes_seen_ = 0;
        written_ = 0;
        if (read) {
            hooks_.pre_read(memory_, pointer_);
        }
    }

    void write(std::byte b) noexcept {
        if (address_bytes_seen_ < AddressBytes) {
            const auto v = std::to_integer<std::uint16_t>(b);
            new_address_ = static_cast<std::uint16_t>(address_bytes_seen_ == 0 ? v : (new_address_ << 8) | v);
            if (++address_bytes_seen_ == AddressBytes) {
                pointer_ = static_cast<std::uint16_t>(new_address_ % Size);
                write_start_ = pointer_;
            }
            return;
        }
        memory_[pointer_] = b;
        advance();
        ++written_;
    }

    [[nodiscard]] std::byte read() noexcept {
        const std::byte b = memory_[pointer_];
        advance();
        return b;
    }

    void stop(std::size_t unsent) noexcept {
        if (reading_) {
            // bytes fetched ahead that the controller did not read: the address stays behind the
            // last byte it got
            pointer_ = static_cast<std::uint16_t>((pointer_ + Size - unsent % Size) % Size);
        }
        finish_write();
        reading_ = false;
        address_bytes_seen_ = 0;
    }

private:
    void advance() noexcept { pointer_ = static_cast<std::uint16_t>(pointer_ + 1 == Size ? 0 : pointer_ + 1); }

    /// a write transfer ends (STOP or repeated START): report the data it stored
    void finish_write() noexcept {
        if (!reading_ && written_ != 0) {
            hooks_.post_write(memory_, write_start_, written_ < Size ? written_ : Size);
        }
        written_ = 0;
    }

    std::array<std::byte, Size> memory_{};
    [[no_unique_address]] Hooks hooks_{};
    std::uint16_t pointer_ = 0;
    std::uint16_t new_address_ = 0;
    std::uint16_t write_start_ = 0;
    std::size_t written_ = 0;
    std::uint8_t address_bytes_seen_ = 0;
    bool reading_ = false;
};

}  // namespace rtos::devices
