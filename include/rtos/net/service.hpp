// SPDX-License-Identifier: MIT
//
// Network services run "in process" by the network thread.
//
// A service is anything with
//     void service() noexcept                       do the work that is due
//     std::uint32_t next_deadline() const noexcept  absolute time (stack ms) it must run
//                                                    again without network events; 0 = none
// (DHCP, DNS, mDNS, SNTP, TcpServer-based servers such as HTTPS, later Modbus TCP and
// OPC UA, application tasks). Services receive network input through the stack's
// callbacks (UDP handlers, TCP events) during Stack::poll(), which runs in the same
// thread: no locks anywhere.
//
// NetRuntime is the loop body of that thread, made from the list of the application's services:
//
//     net::NetRuntime runtime{stack, net::service<"dhcp">(dhcp), net::service<"mdns">(mdns),
//                             net::service<"https">(server), net::service<"app">(app_tasks)};
//
//     if (!runtime.start<"dhcp">() || !runtime.start<"mdns">() || !runtime.start<"https">(443)) ...
//     for (;;) {
//         const auto wake = runtime.run_once(kernel.now());
//         kernel.notify_wait(slot, runtime.sleep_ms(wake, kernel.now()));
//     }
//
// The drivers' interrupts wake the thread (notify_from_isr); other threads that
// want a service to act (e.g. queue a message) wake it the same way.
//
// The list is the only place that names the services. They run in its order, and
// start<"name">(...) is the only way to start one (its start() wants a NetGrant, slots.hpp):
// a service that is not in the list does not compile when it is started. The places the
// services take in the stack's tables (TCP listeners, UDP sockets, event handlers) are summed
// up at compile time; if the stack's configuration has fewer, the error names both numbers.
// A service that is started several times (on disjoint interface sets) says so:
//     net::service<"modbus", 2>(modbus)
//     runtime.start<"modbus">(502, eth) ... runtime.start<"modbus", 1>(502, usb)
// The list is complete for one stack: do not give a stack two runtimes.
//
// Fairness in one thread. Work comes in two kinds:
//   * foreground: service() and the TCP/UDP callbacks during Stack::poll() - short
//     and bounded (answer a Modbus or OPC UA request, a WebSocket message, a timer);
//   * background (optional, BackgroundService): expensive work in bounded units -
//     a TLS handshake, the next record of a large download:
//         bool background_pending() const noexcept
//         void background_step() noexcept      one unit
// Each pass runs all foreground work and then ONE background step, round robin over
// the services that have some (TcpServer: round robin over its sessions). While
// background work is pending the loop does not sleep (sleep_ms() == 0), but every
// step is followed by a fresh Stack::poll(): a request waits for at most one step,
// however many downloads are running. Together with the TCP bulk budget
// (TcpConnectionBase::set_bulk) - downloads cannot take the transmit buffers the
// replies need - interactive latency stays independent of the background load.
//
// Measurement: with a cycle counter (set_cycle_counter) the runtime records per
// service the longest service() call and the longest background step (stats()).
#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

#include "rtos/net/slots.hpp"
#include "rtos/time.hpp"

namespace rtos::net {

template <class S>
concept NetService = requires(S& s, const S& cs) {
    { s.service() } noexcept;
    { cs.next_deadline() } noexcept -> std::convertible_to<std::uint32_t>;
};

template <class S>
concept BackgroundService = NetService<S> && requires(S& s, const S& cs) {
    { cs.background_pending() } noexcept -> std::same_as<bool>;
    { s.background_step() } noexcept;
};

/// Free-running cycle counter (DWT_CYCCNT on the target).
using CycleCounter = std::uint32_t (*)() noexcept;

struct ServiceStats {
    std::uint32_t max_service_cycles = 0;  ///< longest service() call
    std::uint32_t max_step_cycles = 0;     ///< longest background step
    std::uint32_t steps = 0;               ///< background steps run
};

/// Earliest of two absolute deadlines (0 = none), wrap-around safe.
[[nodiscard]] constexpr std::uint32_t earliest(std::uint32_t a, std::uint32_t b) noexcept {
    if (a == 0) {
        return b;
    }
    if (b == 0) {
        return a;
    }
    return rtos::earlier(a, b) ? a : b;
}

/// A service's name as a template argument (statistics, NetRuntime::start).
template <std::size_t N>
struct ServiceName {
    char text[N]{};
    consteval ServiceName(const char (&s)[N]) noexcept { std::copy_n(s, N, text); }  // NOLINT: implicit
    [[nodiscard]] constexpr std::string_view view() const noexcept { return {text, N - 1}; }
};

/// An entry of the NetRuntime's list, made by service<"name">(object).
template <ServiceName Name, NetService S, std::size_t Starts = 1>
struct ListedService {
    static_assert(Starts != 0);
    using Service = S;
    static constexpr std::string_view name = Name.view();
    static constexpr std::size_t starts = Starts;
    [[nodiscard]] static consteval NetSlots slots() noexcept { return Starts * net_slots_of<S>(); }
    S& object;
};

/// Lists `object` (it must outlive the runtime) as `Name`, started up to `Starts` times.
template <ServiceName Name, std::size_t Starts = 1, NetService S>
[[nodiscard]] constexpr ListedService<Name, S, Starts> service(S& object) noexcept {
    return {object};
}

namespace detail {

/// Text of a static_assert, put together at compile time.
struct StaticText {
    std::array<char, 640> text{};
    std::size_t length = 0;
    constexpr StaticText& add(std::string_view s) noexcept {
        for (const char c : s) {
            if (length < text.size()) {
                text[length++] = c;
            }
        }
        return *this;
    }
    constexpr StaticText& add(std::size_t v) noexcept {
        if (v >= 10) {
            add(v / 10);
        }
        const char digit = static_cast<char>('0' + v % 10);
        return add(std::string_view(&digit, 1));
    }
    [[nodiscard]] constexpr const char* data() const noexcept { return text.data(); }
    [[nodiscard]] constexpr std::size_t size() const noexcept { return length; }
};

/// "the services need 4 TCP listeners (https 2, modbus 1, opcua 1), the stack has 3: ..."
template <class... Listed>
[[nodiscard]] consteval StaticText too_few_slots(std::string_view what, std::string_view setting,
                                                 std::size_t NetSlots::*slot, std::size_t available) noexcept {
    StaticText t;
    t.add("rtos::net: the services need ").add((Listed::slots() + ...).*slot).add(" ").add(what).add(" (");
    bool first = true;
    const auto one = [&](std::string_view name, std::size_t n) {
        if (n != 0) {
            t.add(first ? "" : ", ").add(name).add(" ").add(n);
            first = false;
        }
    };
    (one(Listed::name, Listed::slots().*slot), ...);
    return t.add("), the stack has ").add(available).add(": raise ").add(setting).add(" in its configuration");
}

template <class... Listed>
[[nodiscard]] consteval StaticText not_listed(std::string_view name) noexcept {
    StaticText t;
    t.add("rtos::net: no service \"").add(name).add("\" in the NetRuntime's list (");
    bool first = true;
    ((t.add(first ? "" : ", ").add(Listed::name), first = false), ...);
    return t.add(")");
}

}  // namespace detail

template <class Stack, class... Listed>
class NetRuntime {
    static constexpr std::size_t count = sizeof...(Listed);
    static_assert(count != 0);

    [[nodiscard]] static consteval std::size_t index_of(std::string_view name) noexcept {
        std::size_t i = 0;
        (void)((Listed::name == name || (++i, false)) || ...);
        return i;
    }
    [[nodiscard]] static consteval bool names_differ() noexcept {
        std::size_t i = 0;
        return ((index_of(Listed::name) == i++) && ...);
    }
    static_assert(names_differ(), "rtos::net: two services in the NetRuntime's list have the same name");

public:
    /// Upper bound for one sleep (also the period without any deadline).
    static constexpr std::uint32_t max_sleep_ms = 1000;

    /// What the listed services take of the stack's tables.
    static constexpr NetSlots slots = (Listed::slots() + ...);
    static_assert(slots.tcp_listeners <= Stack::Config::tcp_listeners,
                  detail::too_few_slots<Listed...>("TCP listeners", "tcp_listeners", &NetSlots::tcp_listeners,
                                                   Stack::Config::tcp_listeners));
    static_assert(slots.udp_sockets <= Stack::Config::udp_sockets,
                  detail::too_few_slots<Listed...>("UDP sockets", "udp_sockets", &NetSlots::udp_sockets,
                                                   Stack::Config::udp_sockets));
    static_assert(slots.event_handlers <= Stack::Config::event_handlers,
                  detail::too_few_slots<Listed...>("event handlers", "event_handlers", &NetSlots::event_handlers,
                                                   Stack::Config::event_handlers));

    /// The services in the order they run, each as net::service<"name">(object).
    constexpr explicit NetRuntime(Stack& stack, Listed... services) noexcept
        : stack_(stack), self_{static_cast<void*>(&services.object)...} {}

    NetRuntime(const NetRuntime&) = delete;
    NetRuntime& operator=(const NetRuntime&) = delete;

    /// Calls start(grant, args...) of the service listed as `Name` and returns its result.
    /// `Start` numbers the starts of a service listed with more than one.
    template <ServiceName Name, std::size_t Start = 0, class... Args>
    [[nodiscard]] decltype(auto) start(Args&&... args) noexcept {
        constexpr std::size_t i = index_of(Name.view());
        static_assert(i < count, detail::not_listed<Listed...>(Name.view()));
        if constexpr (i < count) {
            using Entry = Listed...[i];
            static_assert(Start < Entry::starts,
                          "rtos::net: more starts than listed: net::service<\"name\", starts>(object)");
            using Service = typename Entry::Service;
            return static_cast<Service*>(self_[i])->start(NetGrant<Service>{}, std::forward<Args>(args)...);
        }
    }

    void set_cycle_counter(CycleCounter counter) noexcept { cycles_ = counter; }

    /// One pass: receive and process frames, run every service, then one background
    /// step. Returns the absolute time of the next pass needed without new frames
    /// (0 = none); busy() tells whether background work is waiting.
    std::uint32_t run_once(std::uint32_t now_ms) noexcept {
        stack_.poll(now_ms);
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint32_t t0 = cycles();
            calls[i].service(self_[i]);
            stats_[i].max_service_cycles = std::max(stats_[i].max_service_cycles, cycles() - t0);
        }
        busy_ = false;
        for (std::size_t k = 0; k < count; ++k) {
            const std::size_t i = (next_ + k) % count;
            if (pending(i)) {
                next_ = (i + 1) % count;
                const std::uint32_t t0 = cycles();
                calls[i].step(self_[i]);
                stats_[i].max_step_cycles = std::max(stats_[i].max_step_cycles, cycles() - t0);
                ++stats_[i].steps;
                break;
            }
        }
        stack_.flush();  // FINs, window updates the services caused: now, not next pass
        std::uint32_t wake = stack_.next_deadline();
        for (std::size_t i = 0; i < count; ++i) {
            wake = earliest(wake, calls[i].deadline(self_[i]));
            busy_ = busy_ || pending(i);
        }
        return wake;
    }

    /// Background work is waiting: run the next pass without sleeping.
    [[nodiscard]] bool busy() const noexcept { return busy_; }

    /// Milliseconds to sleep after run_once() returned `wake`: 0 while busy(), else
    /// until `wake` (at least 1, at most max_sleep_ms).
    [[nodiscard]] std::uint32_t sleep_ms(std::uint32_t wake, std::uint32_t now_ms) const noexcept {
        return busy_ ? 0 : timeout(wake, now_ms);
    }

    /// Milliseconds to sleep until `wake` (at least 1, at most max_sleep_ms).
    [[nodiscard]] static std::uint32_t timeout(std::uint32_t wake, std::uint32_t now_ms) noexcept {
        if (wake == 0) {
            return max_sleep_ms;
        }
        const auto left = static_cast<std::int32_t>(wake - now_ms);
        return left <= 0 ? 1 : std::min<std::uint32_t>(static_cast<std::uint32_t>(left), max_sleep_ms);
    }

    [[nodiscard]] static constexpr std::size_t size() noexcept { return count; }
    [[nodiscard]] static constexpr std::string_view name(std::size_t i) noexcept { return calls[i].name; }
    [[nodiscard]] const ServiceStats& stats(std::size_t i) const noexcept { return stats_[i]; }
    void reset_stats() noexcept { stats_ = {}; }

private:
    /// How the loop calls a service: constant, in flash.
    struct Calls {
        void (*service)(void*) noexcept;
        std::uint32_t (*deadline)(const void*) noexcept;
        bool (*pending)(const void*) noexcept;  ///< background (null: none)
        void (*step)(void*) noexcept;
        std::string_view name;
    };
    template <class S>
    [[nodiscard]] static consteval Calls calls_of(std::string_view name) noexcept {
        Calls c{[](void* s) noexcept { static_cast<S*>(s)->service(); },
                [](const void* s) noexcept -> std::uint32_t { return static_cast<const S*>(s)->next_deadline(); },
                nullptr, nullptr, name};
        if constexpr (BackgroundService<S>) {
            c.pending = [](const void* s) noexcept { return static_cast<const S*>(s)->background_pending(); };
            c.step = [](void* s) noexcept { static_cast<S*>(s)->background_step(); };
        }
        return c;
    }
    static constexpr std::array<Calls, count> calls{calls_of<typename Listed::Service>(Listed::name)...};

    [[nodiscard]] bool pending(std::size_t i) const noexcept {
        return calls[i].pending != nullptr && calls[i].pending(self_[i]);
    }
    [[nodiscard]] std::uint32_t cycles() const noexcept { return cycles_ != nullptr ? cycles_() : 0; }

    Stack& stack_;
    std::array<void*, count> self_;
    std::array<ServiceStats, count> stats_{};
    std::size_t next_ = 0;  ///< round robin of the background steps
    bool busy_ = false;
    CycleCounter cycles_ = nullptr;
};

}  // namespace rtos::net
