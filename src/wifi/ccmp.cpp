// SPDX-License-Identifier: MIT
#include "rtos/wifi/ccmp.hpp"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/aes.h>

#include <algorithm>

namespace rtos::wifi {
namespace {

constexpr std::size_t max_header = 24 + 6 + 2 + 4;

/// The additional authentication data (12.5.3.3.3): frame control with subtype bits 4..6,
/// Retry, PwrMgt and MoreData masked and Protected set; A1..A3; sequence control with the
/// sequence number masked; A4; QoS control with only the TID. Returns its length.
std::size_t aad(std::span<const std::uint8_t> f, std::size_t header, std::array<std::uint8_t, max_header>& out) noexcept {
    const bool qos = (f[0] & 0x80) != 0;
    std::size_t n = 0;
    out[n++] = static_cast<std::uint8_t>(f[0] & 0x8F);
    // the order bit stays only for non-QoS frames (12.5.3.3.3)
    out[n++] = static_cast<std::uint8_t>((f[1] & (qos ? 0x47 : 0xC7)) | 0x40);
    std::copy_n(f.begin() + 4, 18, out.begin() + n);
    n += 18;
    out[n++] = static_cast<std::uint8_t>(f[22] & 0x0F);
    out[n++] = 0;
    std::size_t at = 24;
    if ((f[1] & 0x03) == 0x03) {
        std::copy_n(f.begin() + 24, 6, out.begin() + n);
        n += 6;
        at += 6;
    }
    if (qos) {
        out[n++] = static_cast<std::uint8_t>(f[at] & 0x0F);
        out[n++] = 0;
    }
    (void)header;
    return n;
}

/// The nonce (12.5.3.3.4): priority (the TID; 0 without QoS), A2, PN5..PN0.
std::array<std::uint8_t, 13> nonce(std::span<const std::uint8_t> f, std::uint64_t pn) noexcept {
    std::array<std::uint8_t, 13> n{};
    const bool qos = (f[0] & 0x80) != 0;
    if (qos) {
        n[0] = static_cast<std::uint8_t>(f[24 + ((f[1] & 0x03) == 0x03 ? 6 : 0)] & 0x0F);
    }
    std::copy_n(f.begin() + 10, 6, n.begin() + 1);
    for (std::size_t i = 0; i < 6; ++i) {
        n[7 + i] = static_cast<std::uint8_t>(pn >> (8 * (5 - i)));
    }
    return n;
}

}  // namespace

std::size_t ccmp_encrypt(std::span<const std::uint8_t, 16> tk, std::uint64_t pn, std::uint8_t key_id,
                         std::span<const std::uint8_t> plain, std::span<std::uint8_t> out) noexcept {
    const std::size_t h = data_header_bytes(plain);
    if (h == 0 || out.size() < plain.size() + ccmp_overhead) {
        return 0;
    }
    std::array<std::uint8_t, max_header> a;
    const std::size_t a_len = aad(plain, h, a);
    const auto n = nonce(plain, pn);
    std::copy_n(plain.begin(), h, out.begin());
    out[1] = static_cast<std::uint8_t>(out[1] | 0x40);
    const std::array<std::uint8_t, ccmp_header_bytes> ccmp{
        static_cast<std::uint8_t>(pn), static_cast<std::uint8_t>(pn >> 8), 0,
        static_cast<std::uint8_t>(0x20 | (key_id & 3) << 6), static_cast<std::uint8_t>(pn >> 16),
        static_cast<std::uint8_t>(pn >> 24), static_cast<std::uint8_t>(pn >> 32), static_cast<std::uint8_t>(pn >> 40)};
    std::copy(ccmp.begin(), ccmp.end(), out.begin() + static_cast<std::ptrdiff_t>(h));
    const std::size_t body = plain.size() - h;
    std::uint8_t* const ct = out.data() + h + ccmp_header_bytes;
    Aes aes;
    const bool ok = wc_AesInit(&aes, nullptr, INVALID_DEVID) == 0 && wc_AesCcmSetKey(&aes, tk.data(), 16) == 0 &&
                    wc_AesCcmEncrypt(&aes, ct, plain.data() + h, static_cast<word32>(body), n.data(), n.size(), ct + body,
                                     ccmp_mic_bytes, a.data(), static_cast<word32>(a_len)) == 0;
    wc_AesFree(&aes);
    return ok ? h + ccmp_header_bytes + body + ccmp_mic_bytes : 0;
}

std::size_t ccmp_decrypt(std::span<const std::uint8_t, 16> tk, std::span<const std::uint8_t> f,
                         std::span<std::uint8_t> out, std::uint64_t& pn, std::uint8_t& key_id) noexcept {
    if (!ccmp_header(f, pn, key_id)) {
        return 0;
    }
    const std::size_t h = data_header_bytes(f);
    const std::size_t body = f.size() - h - ccmp_overhead;
    if (out.size() < h + body) {
        return 0;
    }
    std::array<std::uint8_t, max_header> a;
    const std::size_t a_len = aad(f, h, a);
    const auto n = nonce(f, pn);
    const std::uint8_t* const ct = f.data() + h + ccmp_header_bytes;
    Aes aes;
    const bool ok = wc_AesInit(&aes, nullptr, INVALID_DEVID) == 0 && wc_AesCcmSetKey(&aes, tk.data(), 16) == 0 &&
                    wc_AesCcmDecrypt(&aes, out.data() + h, ct, static_cast<word32>(body), n.data(), n.size(), ct + body,
                                     ccmp_mic_bytes, a.data(), static_cast<word32>(a_len)) == 0;
    wc_AesFree(&aes);
    if (!ok) {
        std::fill_n(out.begin() + static_cast<std::ptrdiff_t>(h), body, 0);
        return 0;
    }
    std::copy_n(f.begin(), h, out.begin());
    out[1] = static_cast<std::uint8_t>(out[1] & ~0x40);
    return h + body;
}

}  // namespace rtos::wifi
