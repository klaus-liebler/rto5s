// SPDX-License-Identifier: MIT
//
// ESP32-S3 RSA accelerator (MPI): modular multiplication Z = X * Y mod M of 32..4096-bit numbers
// in a fixed time. The modulus is a template argument: its Montgomery constants (M' = -M^-1 mod
// 2^32, R^2 mod M with R = 2^(32 * words)) are computed at compile time. One operation: X, Y and
// R^2 (in the Z block, which the result overwrites) into the memory blocks, MOD_MULT_START, wait
// for the done flag, Z out. The hardware's Montgomery step with R^2 returns X * Y mod M itself.
//
// The unit has no owner here: a caller loads its modulus (load()) before a series of operations
// and runs them without another user in between (one thread: the network thread's TLS).
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/include/soc/hwcrypto_reg.h (RSA_*), reg_base.h
// (DR_REG_RSA_BASE), register/soc/system_reg.h (clock gate, reset, memory power); sequence:
// esp_hal_security/esp32s3/include/hal/mpi_ll.h, esp_hal_security/mpi_hal.c and
// mbedtls/port/bignum/bignum_alt.c (esp_mpi_mul_mpi_mod_hw_op: length = words - 1).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace rtos::port::esp32s3::mpi {

namespace reg {
inline constexpr std::uintptr_t base = 0x6003'C000;          // DR_REG_RSA_BASE
inline constexpr std::uintptr_t mem_m = base + 0x000;         // RSA_MEM_M_BLOCK_BASE
inline constexpr std::uintptr_t mem_z = base + 0x200;         // RSA_MEM_Z_BLOCK_BASE (= RB)
inline constexpr std::uintptr_t mem_y = base + 0x400;         // RSA_MEM_Y_BLOCK_BASE
inline constexpr std::uintptr_t mem_x = base + 0x600;         // RSA_MEM_X_BLOCK_BASE
inline constexpr std::uintptr_t m_dash = base + 0x800;        // RSA_M_DASH_REG
inline constexpr std::uintptr_t length = base + 0x804;        // RSA_LENGTH_REG: words - 1
inline constexpr std::uintptr_t query_clean = base + 0x808;   // 1: memory initialised after power-up
inline constexpr std::uintptr_t mod_mult_start = base + 0x810;
inline constexpr std::uintptr_t query_interrupt = base + 0x818;  // 1: operation done
inline constexpr std::uintptr_t clear_interrupt = base + 0x81C;
inline constexpr std::uintptr_t constant_time = base + 0x820;
inline constexpr std::uintptr_t search_open = base + 0x824;
inline constexpr std::uintptr_t interrupt_ena = base + 0x82C;
// SYSTEM (system_reg.h)
inline constexpr std::uintptr_t perip_clk_en1 = 0x600C'001C;
inline constexpr std::uintptr_t perip_rst_en1 = 0x600C'0024;
inline constexpr std::uintptr_t rsa_pd_ctrl = 0x600C'0040;
inline constexpr std::uint32_t crypto_rsa = 1u << 3;  // SYSTEM_CRYPTO_RSA_CLK_EN / _RST
inline constexpr std::uint32_t crypto_ds = 1u << 4;   // SYSTEM_CRYPTO_DS_RST: holds the RSA unit in reset too
inline constexpr std::uint32_t rsa_mem_pd = 1u << 0;  // SYSTEM_RSA_MEM_PD
}  // namespace reg

inline constexpr std::size_t max_words = 128;  // 4096 bits

/// A modulus with its Montgomery constants for the hardware.
template <std::size_t Words>
struct Modulus {
    std::array<std::uint32_t, Words> m{};   ///< little-endian words, odd
    std::uint32_t m_prime = 0;              ///< -m^-1 mod 2^32
    std::array<std::uint32_t, Words> r2{};  ///< R^2 mod m, R = 2^(32 * Words)
};

/// Not constexpr: a call in montgomery() stops the compilation with this name in the message.
void the_mpi_modulus_must_be_odd_and_use_its_top_word();

/// The constants of `m` (odd, top word not 0), at compile time.
template <std::size_t Words>
consteval Modulus<Words> montgomery(const std::array<std::uint32_t, Words>& m) {
    static_assert(Words >= 1 && Words <= max_words);
    if ((m[0] & 1u) == 0 || m[Words - 1] == 0) {
        the_mpi_modulus_must_be_odd_and_use_its_top_word();
    }
    Modulus<Words> r{.m = m};
    // m^-1 mod 2^32 by Newton's iteration (each step doubles the correct bits)
    std::uint32_t inv = 1;
    for (int i = 0; i < 5; ++i) {
        inv *= 2u - m[0] * inv;
    }
    r.m_prime = 0u - inv;
    // R^2 mod m: start at 1, double 2 * 32 * Words times, reducing after each doubling
    std::array<std::uint32_t, Words> x{};
    x[0] = 1;
    for (std::size_t bit = 0; bit < 64 * Words; ++bit) {
        std::uint32_t carry = 0;
        for (std::size_t i = 0; i < Words; ++i) {
            const std::uint32_t top = x[i] >> 31;
            x[i] = (x[i] << 1) | carry;
            carry = top;
        }
        // x >= m (or it overflowed): x -= m
        bool ge = carry != 0;
        if (!ge) {
            ge = true;
            for (std::size_t i = Words; i-- > 0;) {
                if (x[i] != m[i]) {
                    ge = x[i] > m[i];
                    break;
                }
            }
        }
        if (ge) {
            std::uint64_t borrow = 0;
            for (std::size_t i = 0; i < Words; ++i) {
                const std::uint64_t d = std::uint64_t{x[i]} - m[i] - borrow;
                x[i] = static_cast<std::uint32_t>(d);
                borrow = (d >> 32) & 1u;
            }
        }
    }
    r.r2 = x;
    return r;
}

/// Clock on, out of reset, memory powered and initialised.
inline void enable() noexcept {
    const auto r = [](std::uintptr_t a) -> volatile std::uint32_t& { return *reinterpret_cast<volatile std::uint32_t*>(a); };
    r(reg::perip_clk_en1) = r(reg::perip_clk_en1) | reg::crypto_rsa;
    r(reg::perip_rst_en1) = r(reg::perip_rst_en1) | reg::crypto_rsa;
    r(reg::perip_rst_en1) = r(reg::perip_rst_en1) & ~(reg::crypto_rsa | reg::crypto_ds);
    r(reg::rsa_pd_ctrl) = r(reg::rsa_pd_ctrl) & ~reg::rsa_mem_pd;
    while (r(reg::query_clean) == 0) {
    }
    r(reg::interrupt_ena) = 0;  // polled
}

/// Z = X * Y mod M on the unit, for the modulus `M`.
template <auto M>
struct ModMul {
    static constexpr std::size_t words = M.m.size();

    /// The modulus into the unit: before a series of mul() calls.
    static void load() noexcept {
        write(reg::mem_m, M.m);
        at(reg::m_dash) = M.m_prime;
        at(reg::length) = static_cast<std::uint32_t>(words - 1);
        at(reg::constant_time) = 1;  // mod-mult always is; the setting is ModExp's
        at(reg::search_open) = 0;
    }

    static constexpr std::array<std::uint32_t, words> modulus() noexcept { return M.m; }

    /// r = a * b mod M (a, b < M; r may be a or b)
    static void mul(std::array<std::uint32_t, words>& r, const std::array<std::uint32_t, words>& a,
                    const std::array<std::uint32_t, words>& b) noexcept {
        write(reg::mem_x, a);
        write(reg::mem_y, b);
        write(reg::mem_z, M.r2);
        at(reg::clear_interrupt) = 1;
        at(reg::mod_mult_start) = 1;
        while (at(reg::query_interrupt) == 0) {
        }
        at(reg::clear_interrupt) = 1;
        for (std::size_t i = 0; i < words; ++i) {
            r[i] = at(reg::mem_z + 4 * i);
        }
    }

private:
    static volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
    static void write(std::uintptr_t block, const std::array<std::uint32_t, words>& v) noexcept {
        for (std::size_t i = 0; i < words; ++i) {
            at(block + 4 * i) = v[i];
        }
    }
};

}  // namespace rtos::port::esp32s3::mpi
