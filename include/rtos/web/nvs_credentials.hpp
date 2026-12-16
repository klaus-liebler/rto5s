// SPDX-License-Identifier: MIT
//
// The Wi-Fi manager's credential store (concept CredentialStore, wifi_manager.hpp) in the
// settings store rtos::storage::Nvs: one value "wifi.sta" (WifiCredentials, 97 bytes).
//
//   rtos::storage::Nvs<Flash> nvs{flash}; nvs.mount();
//   rtos::web::NvsCredentialStore<decltype(nvs)> store{nvs};
#pragma once

#include "rtos/storage/nvs.hpp"
#include "rtos/web/wifi_manager.hpp"

namespace rtos::web {

static_assert(storage::NvsValue<WifiCredentials>);

template <class NvsT>
class NvsCredentialStore {
public:
    static constexpr storage::NvsKey<WifiCredentials> key{"wifi.sta"};

    explicit NvsCredentialStore(NvsT& nvs) noexcept : nvs_(nvs) {}

    bool load(WifiCredentials& out) noexcept {
        out = nvs_.get(key);
        return !out.empty();
    }
    bool save(const WifiCredentials& in) noexcept { return nvs_.set(key, in) == storage::NvsStatus::Ok; }
    bool erase() noexcept { return nvs_.erase(key) == storage::NvsStatus::Ok; }

private:
    NvsT& nvs_;
};

}  // namespace rtos::web
