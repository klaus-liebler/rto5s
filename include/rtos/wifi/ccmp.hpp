// SPDX-License-Identifier: MIT
//
// CCMP-128 (IEEE Std 802.11-2020 12.5.3): AES-CCM with an 8-byte MIC over data frames. The CCMP
// header (8 bytes: PN0, PN1, reserved, ExtIV | key ID << 6, PN2..PN5) follows the MAC header;
// the nonce is priority (QoS TID) || A2 || PN (big endian); the additional authentication data
// is the MAC header with the mutable bits masked (12.5.3.3.3). Software AES-CCM on wolfCrypt
// (src/wifi/ccmp.cpp), no heap.
//
// CcmpKey keeps a key's transmit packet number and, per TID, the last packet number received:
// a frame whose PN is not larger is a replay and dropped (12.5.3.4.4).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace rtos::wifi {

inline constexpr std::size_t ccmp_header_bytes = 8;
inline constexpr std::size_t ccmp_mic_bytes = 8;
inline constexpr std::size_t ccmp_overhead = ccmp_header_bytes + ccmp_mic_bytes;

/// The length of a data frame's MAC header (addresses 4 with ToDS and FromDS, QoS control,
/// HT control with QoS and the order bit); 0 if `f` is no data frame or shorter.
[[nodiscard]] constexpr std::size_t data_header_bytes(std::span<const std::uint8_t> f) noexcept {
    if (f.size() < 24 || (f[0] & 0x0C) != 0x08) {
        return 0;
    }
    const bool qos = (f[0] & 0x80) != 0;
    std::size_t n = 24 + ((f[1] & 0x03) == 0x03 ? 6 : 0) + (qos ? 2 : 0) + (qos && (f[1] & 0x80) != 0 ? 4 : 0);
    return f.size() >= n ? n : 0;
}

/// Encrypts the data frame `plain` (MAC header and body) with `tk` and packet number `pn`
/// (48 bits) into `out`: header with the Protected bit, CCMP header, ciphertext, MIC. Returns
/// the length, 0 if `out` is too small or `plain` no data frame.
[[nodiscard]] std::size_t ccmp_encrypt(std::span<const std::uint8_t, 16> tk, std::uint64_t pn, std::uint8_t key_id,
                                       std::span<const std::uint8_t> plain, std::span<std::uint8_t> out) noexcept;

/// Decrypts the protected data frame `f` into `out` (MAC header without the Protected bit, then
/// the body). Returns the length, 0 if the MIC fails or the sizes do not fit; `pn` and `key_id`
/// get the frame's packet number and key ID.
[[nodiscard]] std::size_t ccmp_decrypt(std::span<const std::uint8_t, 16> tk, std::span<const std::uint8_t> f,
                                       std::span<std::uint8_t> out, std::uint64_t& pn, std::uint8_t& key_id) noexcept;

/// The packet number and key ID of a protected frame's CCMP header; false if there is none.
[[nodiscard]] constexpr bool ccmp_header(std::span<const std::uint8_t> f, std::uint64_t& pn, std::uint8_t& key_id) noexcept {
    const std::size_t h = data_header_bytes(f);
    if (h == 0 || (f[1] & 0x40) == 0 || f.size() < h + ccmp_overhead || (f[h + 3] & 0x20) == 0) {
        return false;
    }
    pn = std::uint64_t{f[h]} | std::uint64_t{f[h + 1]} << 8 | std::uint64_t{f[h + 4]} << 16 |
         std::uint64_t{f[h + 5]} << 24 | std::uint64_t{f[h + 6]} << 32 | std::uint64_t{f[h + 7]} << 40;
    key_id = static_cast<std::uint8_t>(f[h + 3] >> 6);
    return true;
}

/// A CCMP key with its packet number state.
class CcmpKey {
public:
    CcmpKey() noexcept = default;
    /// `rx_start`: the receive sequence counter from the handshake (the PN the AP's next frame
    /// may carry at least, as RSC); the transmit PN starts at 1.
    CcmpKey(std::span<const std::uint8_t, 16> tk, std::uint8_t key_id, std::uint64_t rx_start) noexcept : key_id_(key_id) {
        std::copy(tk.begin(), tk.end(), tk_.begin());
        last_rx_.fill(rx_start == 0 ? 0 : rx_start - 1);
        received_any_.fill(rx_start != 0);
        valid_ = true;
    }

    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] std::uint8_t key_id() const noexcept { return key_id_; }

    std::size_t encrypt(std::span<const std::uint8_t> plain, std::span<std::uint8_t> out) noexcept {
        if (!valid_ || tx_pn_ >= (std::uint64_t{1} << 48)) {
            return 0;
        }
        return ccmp_encrypt(tk_, tx_pn_++, key_id_, plain, out);
    }

    /// Decrypts and checks the replay counter of the frame's TID (0 for non-QoS frames).
    std::size_t decrypt(std::span<const std::uint8_t> f, std::span<std::uint8_t> out) noexcept {
        std::uint64_t pn = 0;
        std::uint8_t id = 0;
        if (!valid_ || !ccmp_header(f, pn, id) || id != key_id_) {
            return 0;
        }
        const std::size_t h = data_header_bytes(f);
        const std::size_t tid = (f[0] & 0x80) != 0 ? f[h - 2 - ((f[1] & 0x80) != 0 ? 4 : 0)] & 0x0F : 0;
        if (received_any_[tid] && pn <= last_rx_[tid]) {
            ++replays_;
            return 0;
        }
        const std::size_t n = ccmp_decrypt(tk_, f, out, pn, id);
        if (n != 0) {
            last_rx_[tid] = pn;
            received_any_[tid] = true;
        }
        return n;
    }

    [[nodiscard]] unsigned replays() const noexcept { return replays_; }
    /// The packet number the next encrypted frame gets (an access point announces it for the group
    /// key as RSC).
    [[nodiscard]] std::uint64_t next_tx_pn() const noexcept { return tx_pn_; }

private:
    std::array<std::uint8_t, 16> tk_{};
    std::uint8_t key_id_ = 0;
    bool valid_ = false;
    std::uint64_t tx_pn_ = 1;
    std::array<std::uint64_t, 16> last_rx_{};
    std::array<bool, 16> received_any_{};
    unsigned replays_ = 0;
};

}  // namespace rtos::wifi
