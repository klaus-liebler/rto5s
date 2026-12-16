// SPDX-License-Identifier: MIT
//
// SHA-256, incremental, on wolfCrypt (src/update/sha256.cpp; on the ESP32-S3 the SHA unit through
// wolfSSL's crypto callback). The state is opaque here: the header stays free of wolfSSL's macros.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace rtos::update {

class Sha256 {
public:
    Sha256() noexcept { reset(); }
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    void reset() noexcept;
    void update(std::span<const std::byte> data) noexcept;
    /// The digest, or nothing if wolfCrypt reported an error; the object starts over afterwards.
    [[nodiscard]] std::optional<std::array<std::uint8_t, 32>> finish() noexcept;

private:
    alignas(8) std::array<std::byte, 192> state_{};
    bool ok_ = true;
    bool initialized_ = false;
};

}  // namespace rtos::update
