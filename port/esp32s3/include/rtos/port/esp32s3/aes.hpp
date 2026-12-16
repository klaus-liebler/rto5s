// SPDX-License-Identifier: MIT
//
// ESP32-S3 AES accelerator, "typical" mode (no DMA): one 16-byte block per operation with a
// 128- or 256-bit key (the S3 has no AES-192), encryption or decryption. Modes of operation on top
// of it: CTR (AesCtr, the same for encryption and decryption).
//
//   rtos::port::esp32s3::aes::enable();
//   rtos::port::esp32s3::Aes<16> aes{key};          // AES-128
//   aes.encrypt_block(in, out);
//
// The unit holds one key: an Aes object writes its key and mode only when the unit holds another
// object's key or the other direction (aes::loaded), so several keys may be in use; the unit has
// no lock (one thread uses it).
// Byte order: key, text in and text out words as they lie in memory (aes_ll_write_key,
// aes_ll_write_block and aes_ll_read_block copy them with memcpy).
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/include/soc/hwcrypto_reg.h (AES_*), reg_base.h
// (DR_REG_AES_BASE), register/soc/system_struct.h (PERIP_CLK_EN1/RST_EN1: CRYPTO_AES bit 1,
// CRYPTO_DS bit 4); sequence: esp_hal_security/esp32s3/include/hal/aes_ll.h (MODE = key bytes /
// 8 - 2, + 4 to decrypt; STATE 0 idle, 1 busy, 2 done), esp_hal_security/aes_hal.c
// (aes_hal_transform_block: text in, TRIGGER, wait for idle, text out).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace rtos::port::esp32s3 {

namespace aes {

namespace reg {
inline constexpr std::uintptr_t base = 0x6003'A000;  // DR_REG_AES_BASE
inline constexpr std::uintptr_t key = base + 0x00, text_in = base + 0x20, text_out = base + 0x30,
                                mode = base + 0x40, trigger = base + 0x48, state = base + 0x4C,
                                dma_enable = base + 0x90;
inline constexpr std::uintptr_t perip_clk_en1 = 0x600C'001C, perip_rst_en1 = 0x600C'0024;
inline constexpr std::uint32_t crypto_aes = 1u << 1, crypto_ds = 1u << 4;
}  // namespace reg

inline constexpr std::size_t block_bytes = 16;
using Block = std::array<std::byte, block_bytes>;

/// AES_MODE_REG for a key of `key_bytes` (16 or 32): aes_ll_set_mode.
[[nodiscard]] constexpr std::uint32_t mode(std::size_t key_bytes, bool decrypt) noexcept {
    return static_cast<std::uint32_t>(key_bytes / 8 - 2) + (decrypt ? 4u : 0u);
}

/// Whose key is in the unit, in which direction (an Aes object; nullptr: none).
struct Loaded {
    const void* cipher = nullptr;
    bool decrypt = false;
};
inline Loaded loaded{};

/// Clock on, out of reset (DS too: its reset holds the AES unit, aes_ll_reset_register).
inline void enable() noexcept {
    auto& clk = *reinterpret_cast<volatile std::uint32_t*>(reg::perip_clk_en1);
    auto& rst = *reinterpret_cast<volatile std::uint32_t*>(reg::perip_rst_en1);
    clk = clk | reg::crypto_aes;
    rst = rst | reg::crypto_aes;
    rst = rst & ~(reg::crypto_aes | reg::crypto_ds);
    *reinterpret_cast<volatile std::uint32_t*>(reg::dma_enable) = 0;  // typical mode
    loaded = {};
}

}  // namespace aes

/// AES with a `KeyBytes` key (16: AES-128, 32: AES-256) on the accelerator.
template <std::size_t KeyBytes>
class Aes {
    static_assert(KeyBytes == 16 || KeyBytes == 32, "the ESP32-S3's AES unit: 128- or 256-bit keys");

public:
    explicit Aes(std::span<const std::byte, KeyBytes> key) noexcept {
        for (std::size_t i = 0; i < KeyBytes / 4; ++i) {
            std::memcpy(&key_[i], key.data() + 4 * i, 4);
        }
    }
    Aes(const Aes&) = delete;
    Aes& operator=(const Aes&) = delete;
    ~Aes() {
        key_.fill(0);
        if (aes::loaded.cipher == this) {
            aes::loaded = {};
        }
    }

    void encrypt_block(std::span<const std::byte, 16> in, std::span<std::byte, 16> out) const noexcept {
        transform(in, out, false);
    }
    void decrypt_block(std::span<const std::byte, 16> in, std::span<std::byte, 16> out) const noexcept {
        transform(in, out, true);
    }

private:
    void transform(std::span<const std::byte, 16> in, std::span<std::byte, 16> out, bool decrypt) const noexcept {
        using namespace aes;
        if (loaded.cipher != this || loaded.decrypt != decrypt) {
            r(reg::mode) = mode(KeyBytes, decrypt);
            for (std::size_t i = 0; i < KeyBytes / 4; ++i) {
                r(reg::key + 4 * i) = key_[i];
            }
            loaded = {this, decrypt};
        }
        for (std::size_t i = 0; i < 4; ++i) {
            std::uint32_t w;
            std::memcpy(&w, in.data() + 4 * i, 4);
            r(reg::text_in + 4 * i) = w;
        }
        r(reg::trigger) = 1;
        while (r(reg::state) != 0) {
        }
        for (std::size_t i = 0; i < 4; ++i) {
            const std::uint32_t w = r(reg::text_out + 4 * i);
            std::memcpy(out.data() + 4 * i, &w, 4);
        }
    }

    static volatile std::uint32_t& r(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }

    std::array<std::uint32_t, KeyBytes / 4> key_{};
};

/// CTR mode (NIST SP 800-38A 6.5): the counter block is encrypted, the keystream XORed with the
/// data; the last 4 bytes of the counter count big-endian (as GCM's and TLS's counters).
template <class Cipher>
class AesCtr {
public:
    AesCtr(const Cipher& cipher, std::span<const std::byte, 16> initial_counter) noexcept : cipher_(cipher) {
        for (std::size_t i = 0; i < 16; ++i) {
            counter_[i] = initial_counter[i];
        }
    }

    /// Encrypts or decrypts `in` into `out` (same size; may be the same memory).
    void apply(std::span<const std::byte> in, std::span<std::byte> out) noexcept {
        for (std::size_t i = 0; i < in.size(); ++i) {
            if (used_ == 16) {
                cipher_.encrypt_block(counter_, stream_);
                used_ = 0;
                increment();
            }
            out[i] = in[i] ^ stream_[used_++];
        }
    }

private:
    void increment() noexcept {
        for (std::size_t i = 16; i-- > 12;) {
            counter_[i] = static_cast<std::byte>(std::to_integer<unsigned>(counter_[i]) + 1);
            if (counter_[i] != std::byte{0}) {
                break;
            }
        }
    }

    const Cipher& cipher_;
    aes::Block counter_{}, stream_{};
    std::size_t used_ = 16;
};

}  // namespace rtos::port::esp32s3
