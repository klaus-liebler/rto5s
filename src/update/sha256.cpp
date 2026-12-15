// SPDX-License-Identifier: MIT
#include "rtos/update/sha256.hpp"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

namespace rtos::update {

namespace {
wc_Sha256* sha(std::array<std::byte, 192>& s) noexcept { return reinterpret_cast<wc_Sha256*>(s.data()); }
}  // namespace

static_assert(sizeof(wc_Sha256) <= 192, "Sha256::state_ too small for wc_Sha256");

Sha256::~Sha256() {
    if (initialized_) {
        wc_Sha256Free(sha(state_));
    }
}

void Sha256::reset() noexcept {
    if (initialized_) {
        wc_Sha256Free(sha(state_));
    }
    ok_ = wc_InitSha256(sha(state_)) == 0;
    initialized_ = true;
}

void Sha256::update(std::span<const std::byte> data) noexcept {
    if (ok_ && !data.empty()) {
        ok_ = wc_Sha256Update(sha(state_), reinterpret_cast<const byte*>(data.data()), static_cast<word32>(data.size())) == 0;
    }
}

std::optional<std::array<std::uint8_t, 32>> Sha256::finish() noexcept {
    std::array<std::uint8_t, 32> d{};
    const bool ok = ok_ && wc_Sha256Final(sha(state_), d.data()) == 0;
    reset();
    if (!ok) {
        return std::nullopt;
    }
    return d;
}

}  // namespace rtos::update
