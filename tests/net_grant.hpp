// SPDX-License-Identifier: MIT
//
// Starts a service, or takes a slot of the stack, without a NetRuntime: tests of a single service.
//     ASSERT_TRUE(mdns.start(granted(mdns)));
//     ASSERT_TRUE(stack.udp_bind(granted(UdpSocketSlot{}), 7, handler));
// Applications have no such way: there the NetRuntime's list counts the slots (rtos/net/slots.hpp).
#pragma once

#include "rtos/net/slots.hpp"

namespace rtos::net {

struct NetGrantForTests {
    template <class S>
    [[nodiscard]] static constexpr NetGrant<S> make() noexcept {
        return NetGrant<S>{};
    }
};

template <class S>
[[nodiscard]] constexpr NetGrant<S> granted(const S&) noexcept {
    return NetGrantForTests::make<S>();
}

}  // namespace rtos::net
