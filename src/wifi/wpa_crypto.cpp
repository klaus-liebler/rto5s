// SPDX-License-Identifier: MIT
#include "rtos/wifi/wpa_crypto.hpp"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/aes.h>
#include <wolfssl/wolfcrypt/sha.h>

#include <algorithm>

namespace rtos::wifi {
namespace {

constexpr std::size_t block = WC_SHA_BLOCK_SIZE;  // 64
constexpr std::size_t digest = WC_SHA_DIGEST_SIZE;  // 20

/// HMAC-SHA1 with the inner and outer hash states after the padded key (RFC 2104), so that
/// PBKDF2's 8192 HMACs per block hash the key only once.
class Hmac {
public:
    explicit Hmac(std::span<const std::uint8_t> key) noexcept {
        std::array<std::uint8_t, block> k{};
        if (key.size() > block) {
            wc_Sha s;
            ok_ = wc_InitSha_ex(&s, nullptr, INVALID_DEVID) == 0 &&
                  wc_ShaUpdate(&s, key.data(), static_cast<word32>(key.size())) == 0 && wc_ShaFinal(&s, k.data()) == 0;
            wc_ShaFree(&s);
        } else {
            std::copy(key.begin(), key.end(), k.begin());
        }
        std::array<std::uint8_t, block> pad;
        for (std::size_t i = 0; i < block; ++i) pad[i] = k[i] ^ 0x36;
        ok_ = ok_ && wc_InitSha_ex(&inner_, nullptr, INVALID_DEVID) == 0 && wc_ShaUpdate(&inner_, pad.data(), block) == 0;
        for (std::size_t i = 0; i < block; ++i) pad[i] = k[i] ^ 0x5C;
        ok_ = ok_ && wc_InitSha_ex(&outer_, nullptr, INVALID_DEVID) == 0 && wc_ShaUpdate(&outer_, pad.data(), block) == 0;
        wipe(k);
        wipe(pad);
    }
    ~Hmac() {
        wc_ShaFree(&inner_);
        wc_ShaFree(&outer_);
    }
    Hmac(const Hmac&) = delete;
    Hmac& operator=(const Hmac&) = delete;

    bool mac(std::span<const std::span<const std::uint8_t>> parts, std::uint8_t* out) noexcept {
        if (!ok_) {
            return false;
        }
        wc_Sha s;
        std::array<std::uint8_t, digest> h;
        bool ok = wc_ShaCopy(&inner_, &s) == 0;
        for (const auto p : parts) {
            ok = ok && wc_ShaUpdate(&s, p.data(), static_cast<word32>(p.size())) == 0;
        }
        ok = ok && wc_ShaFinal(&s, h.data()) == 0;
        wc_ShaFree(&s);
        ok = ok && wc_ShaCopy(&outer_, &s) == 0 && wc_ShaUpdate(&s, h.data(), digest) == 0 && wc_ShaFinal(&s, out) == 0;
        wc_ShaFree(&s);
        wipe(h);
        return ok;
    }

private:
    wc_Sha inner_{};
    wc_Sha outer_{};
    bool ok_ = true;
};

}  // namespace

void wipe(std::span<std::uint8_t> secret) noexcept {
    auto* v = static_cast<volatile std::uint8_t*>(secret.data());
    for (std::size_t i = 0; i < secret.size(); ++i) {
        v[i] = 0;
    }
}

bool hmac_sha1(std::span<const std::uint8_t> key, std::span<const std::span<const std::uint8_t>> parts,
               std::span<std::uint8_t, 20> out) noexcept {
    Hmac h(key);
    return h.mac(parts, out.data());
}

bool pmk_from_passphrase(std::string_view passphrase, std::string_view ssid, Pmk& out) noexcept {
    if (passphrase.size() < 8 || passphrase.size() > 63 || ssid.size() > 32) {
        return false;
    }
    Hmac h(std::span(reinterpret_cast<const std::uint8_t*>(passphrase.data()), passphrase.size()));
    const std::span<const std::uint8_t> salt(reinterpret_cast<const std::uint8_t*>(ssid.data()), ssid.size());
    // PBKDF2 (RFC 8018 5.2): T_i = U_1 ^ ... ^ U_4096, U_1 = HMAC(P, S || INT(i)), two blocks
    for (std::uint8_t i = 1; i <= 2; ++i) {
        const std::array<std::uint8_t, 4> index{0, 0, 0, i};
        std::array<std::uint8_t, digest> u, t;
        const std::array<std::span<const std::uint8_t>, 2> first{salt, index};
        if (!h.mac(first, u.data())) {
            return false;
        }
        t = u;
        for (unsigned n = 1; n < 4096; ++n) {
            const std::array<std::span<const std::uint8_t>, 1> next{u};
            if (!h.mac(next, u.data())) {
                return false;
            }
            for (std::size_t k = 0; k < digest; ++k) t[k] ^= u[k];
        }
        const std::size_t at = (i - 1) * digest;
        std::copy_n(t.begin(), std::min(digest, out.size() - at), out.begin() + static_cast<std::ptrdiff_t>(at));
        wipe(u);
        wipe(t);
    }
    return true;
}

bool prf_sha1(std::span<const std::uint8_t> key, std::string_view label, std::span<const std::uint8_t> data,
              std::span<std::uint8_t> out) noexcept {
    Hmac h(key);
    const std::span<const std::uint8_t> l(reinterpret_cast<const std::uint8_t*>(label.data()), label.size());
    const std::array<std::uint8_t, 1> zero{0};
    for (std::size_t done = 0, i = 0; done < out.size(); ++i) {
        const std::array<std::uint8_t, 1> counter{static_cast<std::uint8_t>(i)};
        const std::array<std::span<const std::uint8_t>, 4> parts{l, zero, data, counter};
        std::array<std::uint8_t, digest> r;
        if (!h.mac(parts, r.data())) {
            return false;
        }
        const std::size_t n = std::min(digest, out.size() - done);
        std::copy_n(r.begin(), n, out.begin() + static_cast<std::ptrdiff_t>(done));
        done += n;
        wipe(r);
    }
    return true;
}

bool aes_key_unwrap(std::span<const std::uint8_t, 16> kek, std::span<const std::uint8_t> in,
                    std::span<std::uint8_t> out) noexcept {
    if (in.size() < 24 || in.size() % 8 != 0 || out.size() < in.size() - 8) {
        return false;
    }
    Aes aes;
    bool ok = wc_AesInit(&aes, nullptr, INVALID_DEVID) == 0 &&
              wc_AesSetKey(&aes, kek.data(), static_cast<word32>(kek.size()), nullptr, AES_DECRYPTION) == 0 &&
              wc_AesKeyUnWrap_ex(&aes, in.data(), static_cast<word32>(in.size()), out.data(),
                                 static_cast<word32>(out.size()), nullptr) == static_cast<int>(in.size() - 8);
    wc_AesFree(&aes);
    return ok;
}

bool aes_key_wrap(std::span<const std::uint8_t, 16> kek, std::span<const std::uint8_t> in,
                  std::span<std::uint8_t> out) noexcept {
    if (in.size() < 16 || in.size() % 8 != 0 || out.size() < in.size() + 8) {
        return false;
    }
    Aes aes;
    bool ok = wc_AesInit(&aes, nullptr, INVALID_DEVID) == 0 &&
              wc_AesSetKey(&aes, kek.data(), static_cast<word32>(kek.size()), nullptr, AES_ENCRYPTION) == 0 &&
              wc_AesKeyWrap_ex(&aes, in.data(), static_cast<word32>(in.size()), out.data(),
                               static_cast<word32>(out.size()), nullptr) == static_cast<int>(in.size() + 8);
    wc_AesFree(&aes);
    return ok;
}

}  // namespace rtos::wifi
