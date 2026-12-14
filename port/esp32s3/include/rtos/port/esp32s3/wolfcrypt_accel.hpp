// SPDX-License-Identifier: MIT
//
// The ESP32-S3's SHA and AES units under wolfCrypt (TLS, SSH): a crypto callback device
// (WOLF_CRYPTO_CB with WOLF_CRYPTO_CB_FIND in user_settings.h, so every wolfCrypt object reaches
// it whatever devId it was made with). After wolfSSL_Init (TlsServerContext::initialize_library):
//
//   rtos::port::esp32s3::wolfcrypt::enable_accelerators();
//
// SHA-1/224/256/384/512 updates: full blocks go through the unit, the state lives in wolfCrypt's
// own object (digest[], buffer[], lengths) exactly as its software keeps it - written into SHA_H
// before and read back after each update. The final padding stays wolfCrypt's software (one or
// two blocks), and copies of hash objects (transcript hashes) stay plain copies. SHA-224 and
// SHA-384 continue in the SHA-256/SHA-512 mode: the compression is the same, the initial value is
// the one in the object.
// AES-GCM (128/256-bit keys; AES-192 stays software): the counter mode on the unit, GHASH in
// wolfCrypt's software (the S3's AES unit has no GCM; its 4-bit table from wc_AesGcmSetKey).
// Decryption checks the tag before it writes plaintext.
//
// Byte order: SHA_H holds the state as the big-endian bytes of H0, H1, ... (sha.hpp). A callback
// call uses the units from start to end: one thread at a time (the network thread), as sha.hpp
// and aes.hpp; it saves a ShaStream that holds the SHA unit first.
#pragma once

namespace rtos::port::esp32s3::wolfcrypt {

/// The callback device's id (any value but INVALID_DEVID; the find callback maps every id to it).
inline constexpr int device_id = 0x5333;  // "S3"

/// Clocks the units and registers the device; after wolfSSL_Init (which clears the device table).
bool enable_accelerators() noexcept;

}  // namespace rtos::port::esp32s3::wolfcrypt
