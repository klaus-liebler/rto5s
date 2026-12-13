// SPDX-License-Identifier: MIT
//
// ESP32-S3 SHA accelerator: SHA-1, SHA-224, SHA-256, SHA-384, SHA-512 in hardware, one block at
// a time ("typical" mode, no DMA). The unit hashes blocks; padding and the message length are the
// software's (ShaStream, a constexpr template over the unit, host-tested with a recording unit).
//
//   rtos::port::esp32s3::sha::enable();
//   rtos::port::esp32s3::Sha256 h;
//   h.update(data);
//   std::array<std::byte, 32> digest = h.finish();
//
// Byte order: the message words go into SHA_TEXT as they lie in memory and the digest comes out
// of SHA_H the same way (the unit swaps internally; ESP-IDF's PSA driver copies both with memcpy).
// Several hashes at once: the unit holds one state. A stream that takes the unit from another one
// has that one save its state (SHA_H read out) first; the other one writes it back before its
// next block (SHA_H writable, "resume", SOC_SHA_SUPPORT_RESUME). One stream alone never waits for
// the unit except before the next block (the CPU fills nothing while the unit works).
// The unit has no lock: one thread uses it (as the MPI).
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/include/soc/hwcrypto_reg.h (SHA_*), reg_base.h
// (DR_REG_SHA_BASE), register/soc/system_struct.h (PERIP_CLK_EN1/RST_EN1: CRYPTO_SHA bit 2,
// CRYPTO_DS bit 4, CRYPTO_HMAC bit 5); sequence: esp_hal_security/esp32s3/include/hal/sha_ll.h,
// esp_hal_security/sha_hal.c (sha_ll_load is empty on the S3: the digest is in SHA_H when BUSY
// drops), modes from esp_rom/esp32s3/include/esp32s3/rom/sha.h (SHA_TYPE).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace rtos::port::esp32s3 {

namespace sha {

namespace reg {
inline constexpr std::uintptr_t base = 0x6003'B000;  // DR_REG_SHA_BASE
inline constexpr std::uintptr_t mode = base + 0x00, start = base + 0x10, continue_ = base + 0x14,
                                busy = base + 0x18, h = base + 0x40, text = base + 0x80;
inline constexpr std::uintptr_t perip_clk_en1 = 0x600C'001C, perip_rst_en1 = 0x600C'0024;
inline constexpr std::uint32_t crypto_sha = 1u << 2, crypto_ds = 1u << 4, crypto_hmac = 1u << 5;
}  // namespace reg

/// SHA_MODE_REG values (SHA_TYPE).
enum class Mode : std::uint32_t { Sha1 = 0, Sha224 = 1, Sha256 = 2, Sha384 = 3, Sha512 = 4 };

struct ModeInfo {
    std::size_t block_bytes, length_bytes, state_bytes, digest_bytes;
};
[[nodiscard]] constexpr ModeInfo info(Mode m) noexcept {
    switch (m) {
        case Mode::Sha1: return {64, 8, 20, 20};
        case Mode::Sha224: return {64, 8, 32, 28};
        case Mode::Sha256: return {64, 8, 32, 32};
        case Mode::Sha384: return {128, 16, 64, 48};
        case Mode::Sha512: return {128, 16, 64, 64};
    }
    return {};
}

/// Clock on, out of reset (DS and HMAC too: their reset holds the SHA unit, sha_ll_reset_register).
inline void enable() noexcept {
    auto& clk = *reinterpret_cast<volatile std::uint32_t*>(reg::perip_clk_en1);
    auto& rst = *reinterpret_cast<volatile std::uint32_t*>(reg::perip_rst_en1);
    clk = clk | reg::crypto_sha;
    rst = rst | reg::crypto_sha;
    rst = rst & ~(reg::crypto_sha | reg::crypto_ds | reg::crypto_hmac);
}

/// The hardware unit: ShaStream's engine.
struct Unit {
    static void wait() noexcept {
        while (r(reg::busy) != 0) {
        }
    }
    /// One block of info(m).block_bytes; `first`: the unit starts from the initial hash value.
    static void block(Mode m, const std::byte* data, bool first) noexcept {
        wait();
        r(reg::mode) = static_cast<std::uint32_t>(m);
        const std::size_t words = info(m).block_bytes / 4;
        for (std::size_t i = 0; i < words; ++i) {
            std::uint32_t w;
            std::memcpy(&w, data + 4 * i, 4);
            r(reg::text + 4 * i) = w;
        }
        r(first ? reg::start : reg::continue_) = 1;
    }
    static void read_state(Mode m, std::byte* state) noexcept {
        wait();
        for (std::size_t i = 0; i < info(m).state_bytes / 4; ++i) {
            const std::uint32_t w = r(reg::h + 4 * i);
            std::memcpy(state + 4 * i, &w, 4);
        }
    }
    static void write_state(Mode m, const std::byte* state) noexcept {
        wait();
        for (std::size_t i = 0; i < info(m).state_bytes / 4; ++i) {
            std::uint32_t w;
            std::memcpy(&w, state + 4 * i, 4);
            r(reg::h + 4 * i) = w;
        }
    }

private:
    static volatile std::uint32_t& r(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
};

/// The stream whose state is in the unit, and how it saves that state before another stream
/// takes the unit.
struct Owner {
    void* stream = nullptr;
    void (*save)(void*) noexcept = nullptr;
};
inline Owner owner{};

}  // namespace sha

/// A hash over a message given in pieces: buffers up to one block, pads at finish() (FIPS 180-4
/// 5.1: 0x80, zeros, the length in bits big-endian), hands full blocks to `Engine`.
template <sha::Mode M, class Engine = sha::Unit>
class ShaStream {
public:
    static constexpr sha::ModeInfo mode_info = sha::info(M);
    static constexpr std::size_t block_bytes = mode_info.block_bytes, digest_bytes = mode_info.digest_bytes;
    using Digest = std::array<std::byte, digest_bytes>;

    constexpr ShaStream() noexcept = default;
    ShaStream(const ShaStream&) = delete;
    ShaStream& operator=(const ShaStream&) = delete;
    constexpr ~ShaStream() {
        if !consteval {
            release();
        }
    }

    constexpr void update(std::span<const std::byte> data) noexcept {
        total_ += data.size();
        while (!data.empty()) {
            const std::size_t n = data.size() < block_bytes - fill_ ? data.size() : block_bytes - fill_;
            for (std::size_t i = 0; i < n; ++i) {
                buffer_[fill_ + i] = data[i];
            }
            fill_ += n;
            data = data.subspan(n);
            if (fill_ == block_bytes) {
                push();
            }
        }
    }

    /// Pads, hashes the last block(s) and returns the digest; the stream starts over.
    [[nodiscard]] constexpr Digest finish() noexcept {
        const std::uint64_t bits = total_ * 8;
        buffer_[fill_++] = std::byte{0x80};
        if (fill_ > block_bytes - mode_info.length_bytes) {
            while (fill_ < block_bytes) {
                buffer_[fill_++] = std::byte{0};
            }
            push();
        }
        while (fill_ < block_bytes - 8) {  // the length field's upper bytes stay 0 (< 2^64 bits)
            buffer_[fill_++] = std::byte{0};
        }
        for (int i = 7; i >= 0; --i) {
            buffer_[fill_++] = static_cast<std::byte>(bits >> (8 * i));
        }
        push();
        std::array<std::byte, mode_info.state_bytes> state{};
        Engine::read_state(M, state.data());
        Digest d{};
        for (std::size_t i = 0; i < digest_bytes; ++i) {
            d[i] = state[i];
        }
        total_ = 0;
        blocks_ = 0;
        if !consteval {
            release();
        }
        return d;
    }

private:
    constexpr void push() noexcept {
        if !consteval {
            if (sha::owner.stream != this) {
                if (sha::owner.stream != nullptr) {
                    sha::owner.save(sha::owner.stream);  // the other stream's state out of the unit
                }
                if (blocks_ != 0) {
                    Engine::write_state(M, state_.data());  // ours back in
                }
                sha::owner = {this, &save};
            }
        }
        Engine::block(M, buffer_.data(), blocks_ == 0);
        ++blocks_;
        fill_ = 0;
    }

    static void save(void* stream) noexcept {
        auto* self = static_cast<ShaStream*>(stream);
        Engine::read_state(M, self->state_.data());
    }

    void release() noexcept {
        if (sha::owner.stream == this) {
            sha::owner = {};
        }
    }

    std::array<std::byte, block_bytes> buffer_{};
    std::array<std::byte, mode_info.state_bytes> state_{};
    std::size_t fill_ = 0;
    std::uint64_t total_ = 0;
    std::uint64_t blocks_ = 0;
};

using Sha1 = ShaStream<sha::Mode::Sha1>;
using Sha224 = ShaStream<sha::Mode::Sha224>;
using Sha256 = ShaStream<sha::Mode::Sha256>;
using Sha384 = ShaStream<sha::Mode::Sha384>;
using Sha512 = ShaStream<sha::Mode::Sha512>;

}  // namespace rtos::port::esp32s3
