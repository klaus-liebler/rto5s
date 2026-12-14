// SPDX-License-Identifier: MIT
// wolfCrypt's crypto callback device on the SHA and AES units: see wolfcrypt_accel.hpp.
#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/aes.h>
#include <wolfssl/wolfcrypt/cryptocb.h>
#include <wolfssl/wolfcrypt/error-crypt.h>
#include <wolfssl/wolfcrypt/sha.h>
#include <wolfssl/wolfcrypt/sha256.h>
#include <wolfssl/wolfcrypt/sha512.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "rtos/port/esp32s3/aes.hpp"
#include "rtos/port/esp32s3/sha.hpp"
#include "rtos/port/esp32s3/wolfcrypt_accel.hpp"

static_assert(sizeof(byte) == 1);

// wolfCrypt's GHASH (aes.c, the 4-bit table of wc_AesGcmSetKey): a C function, but aes.h declares
// it outside its extern "C" block. The asm label names the C symbol.
extern "C" void rtos_wolfcrypt_ghash(Gcm* gcm, const byte* a, word32 a_size, const byte* c, word32 c_size, byte* s,
                                     word32 s_size) __asm__("GHASH");

namespace rtos::port::esp32s3::wolfcrypt {

namespace {

/// The state of `digest` (H values in host order) as SHA_H's big-endian bytes, and back.
template <class Word>
void to_unit(const Word* digest, std::size_t words, std::byte* state) noexcept {
    for (std::size_t i = 0; i < words; ++i) {
        for (std::size_t b = 0; b < sizeof(Word); ++b) {
            state[i * sizeof(Word) + b] = static_cast<std::byte>(digest[i] >> (8 * (sizeof(Word) - 1 - b)));
        }
    }
}
template <class Word>
void from_unit(const std::byte* state, std::size_t words, Word* digest) noexcept {
    for (std::size_t i = 0; i < words; ++i) {
        Word w = 0;
        for (std::size_t b = 0; b < sizeof(Word); ++b) {
            w = static_cast<Word>((w << 8) | std::to_integer<Word>(state[i * sizeof(Word) + b]));
        }
        digest[i] = w;
    }
}

/// One update of a wolfCrypt hash object `h` (wc_Sha, wc_Sha256 or wc_Sha512), wolfCrypt's
/// Sha*Update with the unit as the transform.
template <sha::Mode M, std::size_t StateWords, class Hash>
int update(Hash* h, const byte* in, word32 len) noexcept {
    constexpr std::size_t block = sha::info(M).block_bytes;
    if (h->buffLen >= block) {
        return BUFFER_E;
    }
    const auto lo = h->loLen;  // AddLength: bytes, the carry into hiLen
    h->loLen += len;
    if (h->loLen < lo) {
        ++h->hiLen;
    }
    auto* local = reinterpret_cast<std::byte*>(h->buffer);
    std::array<std::byte, 64> state;
    bool loaded = false;
    const auto take = [&] {
        if (!loaded) {
            if (sha::owner.stream != nullptr) {
                sha::owner.save(sha::owner.stream);  // a ShaStream's state out of the unit
                sha::owner = {};
            }
            to_unit(h->digest, StateWords, state.data());
            sha::Unit::write_state(M, state.data());
            loaded = true;
        }
    };
    const auto* data = reinterpret_cast<const std::byte*>(in);
    if (h->buffLen > 0) {
        const word32 n = len < block - h->buffLen ? len : static_cast<word32>(block - h->buffLen);
        std::memcpy(local + h->buffLen, data, n);
        h->buffLen += n;
        data += n;
        len -= n;
        if (h->buffLen == block) {
            take();
            sha::Unit::block(M, local, false);
            h->buffLen = 0;
        }
    }
    while (len >= block) {
        take();
        sha::Unit::block(M, data, false);
        data += block;
        len -= static_cast<word32>(block);
    }
    if (len > 0) {
        std::memcpy(local, data, len);
        h->buffLen = len;
    }
    if (loaded) {
        sha::Unit::read_state(M, state.data());
        from_unit(state.data(), StateWords, h->digest);
    }
    return 0;
}

void inc32(aes::Block& b) noexcept {
    for (std::size_t i = 16; i-- > 12;) {
        b[i] = static_cast<std::byte>(std::to_integer<unsigned>(b[i]) + 1);
        if (b[i] != std::byte{0}) {
            break;
        }
    }
}

/// AES-GCM (NIST SP 800-38D 7.1/7.2) with the counter mode on the unit.
template <std::size_t KeyBytes>
int gcm(::Aes* a, bool encrypt, byte* out, const byte* in, word32 sz, const byte* iv, word32 iv_size, byte* tag_out,
        const byte* tag_in, word32 tag_size, const byte* aad, word32 aad_size) noexcept {
    const Aes<KeyBytes> cipher{std::span<const std::byte, KeyBytes>(reinterpret_cast<const std::byte*>(a->devKey), KeyBytes)};
    aes::Block j0{};
    if (iv_size == 12) {
        std::memcpy(j0.data(), iv, 12);
        j0[15] = std::byte{1};
    } else {
        rtos_wolfcrypt_ghash(&a->gcm, nullptr, 0, iv, iv_size, reinterpret_cast<byte*>(j0.data()), 16);
    }
    aes::Block ek0{}, s{};
    cipher.encrypt_block(j0, ek0);
    const auto tag = [&](const byte* ciphertext) {
        rtos_wolfcrypt_ghash(&a->gcm, aad, aad_size, ciphertext, sz, reinterpret_cast<byte*>(s.data()), 16);
        for (std::size_t i = 0; i < 16; ++i) {
            s[i] ^= ek0[i];
        }
    };
    if (!encrypt) {
        tag(in);
        unsigned diff = 0;  // constant time
        for (word32 i = 0; i < tag_size; ++i) {
            diff |= std::to_integer<unsigned>(s[i]) ^ tag_in[i];
        }
        if (diff != 0) {
            return AES_GCM_AUTH_E;
        }
    }
    inc32(j0);
    AesCtr<Aes<KeyBytes>> ctr{cipher, j0};
    ctr.apply({reinterpret_cast<const std::byte*>(in), sz}, {reinterpret_cast<std::byte*>(out), sz});
    if (encrypt) {
        tag(out);
        std::memcpy(tag_out, s.data(), tag_size);
    }
    return 0;
}

int gcm(::Aes* a, bool encrypt, byte* out, const byte* in, word32 sz, const byte* iv, word32 iv_size,
               byte* tag_out, const byte* tag_in, word32 tag_size, const byte* aad, word32 aad_size) noexcept {
    switch (a->keylen) {
        case 16: return gcm<16>(a, encrypt, out, in, sz, iv, iv_size, tag_out, tag_in, tag_size, aad, aad_size);
        case 32: return gcm<32>(a, encrypt, out, in, sz, iv, iv_size, tag_out, tag_in, tag_size, aad, aad_size);
        default: return CRYPTOCB_UNAVAILABLE;  // AES-192: not in the unit
    }
}

int callback(int, wc_CryptoInfo* info, void*) {
    if (info->algo_type == WC_ALGO_TYPE_HASH) {
        auto& h = info->hash;
        if (h.digest != nullptr || h.in == nullptr || h.ctx == nullptr) {
            return CRYPTOCB_UNAVAILABLE;  // final: wolfCrypt's padding in software
        }
        switch (h.type) {
            case WC_HASH_TYPE_SHA: return update<sha::Mode::Sha1, 5>(h.sha1, h.in, h.inSz);
#ifdef WOLFSSL_SHA224
            case WC_HASH_TYPE_SHA224: return update<sha::Mode::Sha256, 8>(h.sha224, h.in, h.inSz);
#endif
            case WC_HASH_TYPE_SHA256: return update<sha::Mode::Sha256, 8>(h.sha256, h.in, h.inSz);
#ifdef WOLFSSL_SHA384
            case WC_HASH_TYPE_SHA384: return update<sha::Mode::Sha512, 8>(h.sha384, h.in, h.inSz);
#endif
            case WC_HASH_TYPE_SHA512: return update<sha::Mode::Sha512, 8>(h.sha512, h.in, h.inSz);
            default: return CRYPTOCB_UNAVAILABLE;
        }
    }
    if (info->algo_type == WC_ALGO_TYPE_CIPHER && info->cipher.type == WC_CIPHER_AES_GCM) {
        if (info->cipher.enc != 0) {
            const auto& g = info->cipher.aesgcm_enc;
            return gcm(g.aes, true, g.out, g.in, g.sz, g.iv, g.ivSz, g.authTag, nullptr, g.authTagSz, g.authIn,
                       g.authInSz);
        }
        const auto& g = info->cipher.aesgcm_dec;
        return gcm(g.aes, false, g.out, g.in, g.sz, g.iv, g.ivSz, nullptr, g.authTag, g.authTagSz, g.authIn,
                   g.authInSz);
    }
    return CRYPTOCB_UNAVAILABLE;
}

int find(int, int) { return device_id; }

}  // namespace

/// Clocks the units and registers the device; after wolfSSL_Init (which clears the device table).
bool enable_accelerators() noexcept {
    sha::enable();
    aes::enable();
    if (wc_CryptoCb_RegisterDevice(device_id, &callback, nullptr) != 0) {
        return false;
    }
    wc_CryptoCb_SetDeviceFindCb(&find);
    return true;
}

}  // namespace rtos::port::esp32s3::wolfcrypt
