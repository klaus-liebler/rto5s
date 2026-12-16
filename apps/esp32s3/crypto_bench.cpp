// SPDX-License-Identifier: MIT
//
// ESP32-S3 crypto benchmark (docs/esp32s3.md): what a TLS 1.3 handshake of the web device costs
// in wolfCrypt's software on the Xtensa LX7 at 240 MHz, and the record ciphers per KB. Cycles
// from CCOUNT: real CPU cycles on the board (in QEMU they count instructions). It decides which
// accelerator (SHA, AES, MPI) is worth a driver for TLS. Runs without the kernel; ends with
//
//     BENCH DONE (errors: n)
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/aes.h>
#include <wolfssl/wolfcrypt/chacha20_poly1305.h>
#include <wolfssl/wolfcrypt/cryptocb.h>
#include <wolfssl/wolfcrypt/curve25519.h>
#include <wolfssl/wolfcrypt/error-crypt.h>
#include <wolfssl/wolfcrypt/ecc.h>
#include <wolfssl/wolfcrypt/memory.h>
#include <wolfssl/wolfcrypt/random.h>
#include <wolfssl/wolfcrypt/sha.h>
#include <wolfssl/wolfcrypt/sha256.h>
#include <wolfssl/wolfcrypt/sha512.h>

#include "rtos/net/tls.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/aes.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/mpi.hpp"
#include "rtos/port/esp32s3/sha.hpp"
#include "rtos/port/esp32s3/wolfcrypt_accel.hpp"
#include "rtos/port/xtensa/core.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;

namespace {

constexpr s3::clock::ClockTree clocks{};
unsigned errors = 0;

void check(int r) {
    if (r != 0) {
        ++errors;
        con::write("[bench] wolfCrypt error ");
        con::write_dec(static_cast<std::uint32_t>(-r));
        con::put('\n');
    }
}

std::uint32_t cycles() noexcept { return rtos::port::xtensa::read_ccount(); }

/// Best of `n` runs of `f`, in CPU cycles.
template <class F>
std::uint32_t best(int n, F f) {
    std::uint32_t m = ~0u;
    for (int i = 0; i < n; ++i) {
        const std::uint32_t t0 = cycles();
        f();
        const std::uint32_t d = cycles() - t0;
        m = d < m ? d : m;
    }
    return m;
}

void report(const char* name, std::uint32_t c) {
    con::write("[bench] ");
    con::write(name);
    con::write(": ");
    con::write_dec(c);
    con::write(" cycles = ");
    con::write_dec(c / (clocks.cpu_hz() / 1'000'000));
    con::write(" us\n");
}

// wolfCrypt's static pool (WOLFSSL_STATIC_MEMORY + WOLFSSL_NO_MALLOC), the web device's buckets
constexpr std::array<word32, 8> bucket_sizes{64, 128, 256, 512, 1024, 2176, 5632, 16704};
constexpr std::array<word32, 8> bucket_counts{40, 16, 24, 6, 4, 10, 3, 1};
alignas(16) std::array<unsigned char, 88 * 1024> pool;

/// wolfCrypt's seed: the RNG register (WDEV_RND_REG, soc/wdev_reg.h). Without the radio its
/// entropy is weak - irrelevant for timing, never for keys.
bool bench_entropy(std::span<std::byte> out) noexcept {
    for (std::byte& b : out) {
        b = static_cast<std::byte>(*reinterpret_cast<volatile std::uint32_t*>(0x6003'507C));
    }
    return true;
}

std::array<byte, 1024> data{};
std::array<byte, 1024 + 16> out{};

}  // namespace


int main() {
    s3::clock::configure<clocks>();
    con::write("\nrto5s crypto bench - ESP32-S3 at ");
    con::write_dec(clocks.cpu_hz() / 1'000'000);
    con::write(" MHz, wolfCrypt software\n");

    if (!rtos::net::TlsServerContext::initialize_library(
            &bench_entropy, []() noexcept -> std::uint32_t { return 0; }, []() noexcept { return cycles(); })) {
        ++errors;
    }
    WOLFSSL_HEAP_HINT* heap = nullptr;
    auto sizes = bucket_sizes;
    auto counts = bucket_counts;
    check(wc_LoadStaticMemory_ex(&heap, static_cast<unsigned int>(sizes.size()), sizes.data(), counts.data(),
                                 pool.data(), static_cast<unsigned int>(pool.size()), WOLFMEM_GENERAL, 1) == 0 ? 0 : -1);
    wolfSSL_SetGlobalHeapHint(heap);

    static WC_RNG rng;
    check(wc_InitRng_ex(&rng, heap, INVALID_DEVID));

    // ---- P-256: the certificate's ECDSA signature, ECDH fallback --------------------------
    static ecc_key key, peer;
    check(wc_ecc_init_ex(&key, heap, INVALID_DEVID));
    check(wc_ecc_init_ex(&peer, heap, INVALID_DEVID));
    report("P-256 make key", best(3, [&] { check(wc_ecc_make_key_ex(&rng, 32, &key, ECC_SECP256R1)); }));
    check(wc_ecc_make_key_ex(&rng, 32, &peer, ECC_SECP256R1));
    std::array<byte, 32> hash{};
    hash.fill(0x5A);
    std::array<byte, 80> sig{};
    word32 sig_len = 0;
    report("P-256 ECDSA sign", best(3, [&] {
               sig_len = sig.size();
               check(wc_ecc_sign_hash(hash.data(), hash.size(), sig.data(), &sig_len, &rng, &key));
           }));
    report("P-256 ECDSA verify", best(3, [&] {
               int ok = 0;
               check(wc_ecc_verify_hash(sig.data(), sig_len, hash.data(), hash.size(), &ok, &key));
               if (ok != 1) {
                   ++errors;
               }
           }));
    std::array<byte, 32> secret{};
    report("P-256 ECDH shared", best(3, [&] {
               word32 n = secret.size();
               check(wc_ecc_shared_secret(&key, &peer, secret.data(), &n));
           }));

    // ---- X25519: the browsers' key share ---------------------------------------------------
    static curve25519_key x, xp;
    check(wc_curve25519_init_ex(&x, heap, INVALID_DEVID));
    check(wc_curve25519_init_ex(&xp, heap, INVALID_DEVID));
    report("X25519 make key", best(3, [&] { check(wc_curve25519_make_key(&rng, 32, &x)); }));
    check(wc_curve25519_make_key(&rng, 32, &xp));
    report("X25519 shared", best(3, [&] {
               word32 n = secret.size();
               check(wc_curve25519_shared_secret(&x, &xp, secret.data(), &n));
           }));

    // ---- the MPI unit: one 256-bit modular multiplication (mod 2^255 - 19) ----------------
    // An X25519 on it (2815 of them) took 19 ms: the unit needs 600 cycles per operation plus 500
    // for its 32 register accesses; a software multiplication 1260 (docs/esp32s3.md)
    s3::mpi::enable();
    {
        using Mul = s3::mpi::ModMul<s3::mpi::montgomery(std::array<std::uint32_t, 8>{
            0xFFFF'FFEDu, 0xFFFF'FFFFu, 0xFFFF'FFFFu, 0xFFFF'FFFFu, 0xFFFF'FFFFu, 0xFFFF'FFFFu, 0xFFFF'FFFFu, 0x7FFF'FFFFu})>;
        std::array<std::uint32_t, 8> a{1, 2, 3, 4, 5, 6, 7, 8}, b{9, 9, 9, 9, 9, 9, 9, 0x1234}, r{};
        Mul::load();
        report("MPI 256-bit mod-mult", best(8, [&] { Mul::mul(r, a, b); }));
    }

    // ---- hashes and record ciphers, per KB --------------------------------------------------
    report("SHA-256 1 KB", best(8, [&] {
               wc_Sha256 sha;
               check(wc_InitSha256_ex(&sha, heap, INVALID_DEVID));
               check(wc_Sha256Update(&sha, data.data(), data.size()));
               check(wc_Sha256Final(&sha, hash.data()));
           }));
    s3::sha::enable();
    report("SHA-256 1 KB, SHA unit", best(8, [&] {
               s3::Sha256 h;
               h.update(std::as_bytes(std::span(data)));
               const auto d = h.finish();
               hash[0] = static_cast<byte>(d[0]);
           }));
    static Aes aes;
    std::array<byte, 16> aes_key{}, tag{};
    std::array<byte, 12> iv{};
    check(wc_AesInit(&aes, heap, INVALID_DEVID));
    check(wc_AesGcmSetKey(&aes, aes_key.data(), aes_key.size()));
    report("AES-128-GCM 1 KB", best(8, [&] {
               check(wc_AesGcmEncrypt(&aes, out.data(), data.data(), data.size(), iv.data(), iv.size(), tag.data(),
                                      tag.size(), nullptr, 0));
           }));
    {
        s3::aes::enable();
        const std::array<std::byte, 16> k{};
        const s3::Aes<16> hw{k};
        const std::array<std::byte, 16> ctr0{};
        report("AES-128-CTR 1 KB, AES unit", best(8, [&] {
                   s3::AesCtr ctr{hw, ctr0};
                   ctr.apply(std::as_bytes(std::span(data)), std::as_writable_bytes(std::span(out)));
               }));
    }
    std::array<byte, 32> cc_key{};
    report("ChaCha20-Poly1305 1 KB", best(8, [&] {
               check(wc_ChaCha20Poly1305_Encrypt(cc_key.data(), iv.data(), nullptr, 0, data.data(), data.size(),
                                                 out.data(), tag.data()));
           }));

    // ---- the same through wolfCrypt with the units as its callback device --------------------
    // Known answers: each result equals the software's above (odd piece sizes cross the blocks).
    std::array<byte, 64> sw_digest{}, hw_digest{};
    const auto hash_both = [&](auto init, auto upd, auto fin, auto* obj, std::size_t n, const char* name) {
        for (int pass = 0; pass < 2; ++pass) {
            auto& d = pass == 0 ? sw_digest : hw_digest;
            if (pass == 1 && !s3::wolfcrypt::enable_accelerators()) {
                ++errors;
            }
            check(init(obj, heap, INVALID_DEVID));
            std::size_t at = 0;
            for (std::size_t piece : {1u, 63u, 130u, 7u, 300u, 523u}) {
                check(upd(obj, data.data() + at, static_cast<word32>(piece)));
                at += piece;
            }
            check(fin(obj, d.data()));
            if (pass == 0) {
                wc_CryptoCb_UnRegisterDevice(s3::wolfcrypt::device_id);
            }
        }
        if (sw_digest != hw_digest) {
            ++errors;
            con::write("[bench] MISMATCH ");
            con::write(name);
            con::put('\n');
        }
        (void)n;
    };
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<byte>(i * 31 + (i >> 8));
    }
    wc_CryptoCb_UnRegisterDevice(s3::wolfcrypt::device_id);
    {
        static wc_Sha s1;
        hash_both(wc_InitSha_ex, wc_ShaUpdate, wc_ShaFinal, &s1, 20, "SHA-1");
        static wc_Sha256 s256;
        hash_both(wc_InitSha256_ex, wc_Sha256Update, wc_Sha256Final, &s256, 32, "SHA-256");
        static wc_Sha512 s512;
        hash_both(wc_InitSha512_ex, wc_Sha512Update, wc_Sha512Final, &s512, 64, "SHA-512");
    }
    report("SHA-256 1 KB, wolfCrypt on the unit", best(8, [&] {
               wc_Sha256 sha;
               check(wc_InitSha256_ex(&sha, heap, INVALID_DEVID));
               check(wc_Sha256Update(&sha, data.data(), data.size()));
               check(wc_Sha256Final(&sha, hash.data()));
           }));
    {
        // AES-GCM: software result first (device unregistered), then the unit's
        std::array<byte, 32> k32{};
        for (std::size_t i = 0; i < k32.size(); ++i) {
            k32[i] = static_cast<byte>(i * 7 + 1);
        }
        std::array<byte, 13> aad{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
        static std::array<byte, 1024> sw_out, hw_out, back;
        std::array<byte, 16> sw_tag{}, hw_tag{};
        for (std::size_t key_size : {16u, 32u}) {
            for (std::size_t iv_size : {12u, 16u}) {
                std::array<byte, 16> iv16{};
                iv16.fill(0xA5);
                const word32 n = 1000;  // not a multiple of 16
                wc_CryptoCb_UnRegisterDevice(s3::wolfcrypt::device_id);
                check(wc_AesGcmSetKey(&aes, k32.data(), static_cast<word32>(key_size)));
                check(wc_AesGcmEncrypt(&aes, sw_out.data(), data.data(), n, iv16.data(), static_cast<word32>(iv_size),
                                       sw_tag.data(), 16, aad.data(), aad.size()));
                if (!s3::wolfcrypt::enable_accelerators()) {
                    ++errors;
                }
                check(wc_AesGcmSetKey(&aes, k32.data(), static_cast<word32>(key_size)));
                check(wc_AesGcmEncrypt(&aes, hw_out.data(), data.data(), n, iv16.data(), static_cast<word32>(iv_size),
                                       hw_tag.data(), 16, aad.data(), aad.size()));
                check(wc_AesGcmDecrypt(&aes, back.data(), hw_out.data(), n, iv16.data(), static_cast<word32>(iv_size),
                                       hw_tag.data(), 16, aad.data(), aad.size()));
                hw_tag[3] ^= 1;
                if (wc_AesGcmDecrypt(&aes, back.data() + 0, hw_out.data(), n, iv16.data(),
                                     static_cast<word32>(iv_size), hw_tag.data(), 16, aad.data(),
                                     aad.size()) != AES_GCM_AUTH_E) {
                    ++errors;
                    con::write("[bench] GCM accepted a wrong tag\n");
                }
                hw_tag[3] ^= 1;
                if (std::memcmp(sw_out.data(), hw_out.data(), n) != 0 || sw_tag != hw_tag ||
                    std::memcmp(back.data(), data.data(), n) != 0) {
                    ++errors;
                    con::write("[bench] MISMATCH AES-GCM\n");
                }
            }
        }
        check(wc_AesGcmSetKey(&aes, aes_key.data(), aes_key.size()));
        report("AES-128-GCM 1 KB, wolfCrypt on the unit", best(8, [&] {
                   check(wc_AesGcmEncrypt(&aes, out.data(), data.data(), data.size(), iv.data(), iv.size(),
                                          tag.data(), tag.size(), nullptr, 0));
               }));
    }

    con::write("BENCH DONE (errors: ");
    con::write_dec(errors);
    con::write(")\n");
    for (;;) {
    }
}
