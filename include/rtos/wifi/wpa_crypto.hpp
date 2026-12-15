// SPDX-License-Identifier: MIT
//
// The primitives of WPA2-Personal (IEEE Std 802.11-2020): the PSK from a passphrase (J.4.1:
// PBKDF2-HMAC-SHA1, 4096 iterations, 256 bits), the PRF (12.7.1.2, HMAC-SHA1), the EAPOL-Key MIC
// of key descriptor version 2 (12.7.2: HMAC-SHA1, first 128 bits) and AES Key Wrap and Unwrap
// (RFC 3394) for the key data. On wolfCrypt's SHA-1 and AES (src/wifi/wpa_crypto.cpp); no heap: the hash
// and cipher states live on the stack.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace rtos::wifi {

using Pmk = std::array<std::uint8_t, 32>;

/// HMAC-SHA1 over the concatenation of `parts`.
[[nodiscard]] bool hmac_sha1(std::span<const std::uint8_t> key, std::span<const std::span<const std::uint8_t>> parts,
                             std::span<std::uint8_t, 20> out) noexcept;

/// The PSK of a passphrase (8..63 ASCII characters) for `ssid` (J.4.1). False for a passphrase
/// out of range.
[[nodiscard]] bool pmk_from_passphrase(std::string_view passphrase, std::string_view ssid, Pmk& out) noexcept;

/// PRF-n (12.7.1.2): `out.size()` bytes of HMAC-SHA1(key, label || 0 || data || i), i = 0, 1, ...
[[nodiscard]] bool prf_sha1(std::span<const std::uint8_t> key, std::string_view label,
                            std::span<const std::uint8_t> data, std::span<std::uint8_t> out) noexcept;

/// AES Key Unwrap (RFC 3394) with a 128-bit KEK: `in` is n+1 64-bit blocks, `out` gets n. False
/// if the integrity check fails or the sizes do not fit.
[[nodiscard]] bool aes_key_unwrap(std::span<const std::uint8_t, 16> kek, std::span<const std::uint8_t> in,
                                  std::span<std::uint8_t> out) noexcept;

/// AES Key Wrap (RFC 3394) with a 128-bit KEK: `in` is n >= 2 64-bit blocks, `out` gets n+1 (the
/// authenticator's key data, 12.7.2). False if the sizes do not fit.
[[nodiscard]] bool aes_key_wrap(std::span<const std::uint8_t, 16> kek, std::span<const std::uint8_t> in,
                                std::span<std::uint8_t> out) noexcept;

/// Overwrites key material.
void wipe(std::span<std::uint8_t> secret) noexcept;

}  // namespace rtos::wifi
