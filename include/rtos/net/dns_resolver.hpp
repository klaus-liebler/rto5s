// SPDX-License-Identifier: MIT
//
// DNS stub resolver (RFC 1035) for IPv4 and IPv6 addresses (A and AAAA records, RFC 3596).
//
//   start()                  once, before the first resolve() (NetRuntime::start)
//   resolve(name, callback, context, family)
//                            asks the configured servers (IPv4 from DHCP option 6, IPv6 from
//                            RDNSS or DHCPv6); the callback gets the address or nullopt
//                            (NXDOMAIN, no answer, timeout). Cache hits answer immediately.
//                            DnsFamily::any (default): AAAA first if the stack can reach global
//                            IPv6 destinations, else (or without an AAAA record) A.
//   lookup(name, family)     cache only
//
// Spoofing resistance (RFC 5452): every query uses a random 16-bit ID and its own
// random source port (49152..65535); a reply must come from the queried server's
// port 53, match ID and question, and is parsed with bounded name decompression.
// CNAME chains inside the answer are followed. Retries: 2 s per attempt, two
// attempts per server, alternating between up to two servers.
// Cache: positive entries for their TTL (clamped to 10 s .. 1 day), NXDOMAIN 30 s.
// Not implemented: TCP fallback for truncated replies (fails), DNSSEC, Happy Eyeballs (RFC 8305:
// `any` takes the AAAA answer without trying whether the path works).
#pragma once

#include <algorithm>
#include <array>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/time.hpp"
#include "rtos/net/dns.hpp"
#include "rtos/net/stack.hpp"

namespace rtos::net {

enum class DnsFamily : std::uint8_t { v4, v6, any };

template <class Stack, std::size_t CacheEntries = 4, std::size_t MaxQueries = 2>
class DnsResolver {
public:
    using NetParts = NetPartArray<UdpSocketSlot, MaxQueries>;  ///< a socket with a random port per query
    static constexpr std::size_t max_name = 127;
    static constexpr std::uint16_t server_port = 53;
    static constexpr std::uint32_t attempt_ms = 2000;
    static constexpr std::uint8_t attempts_per_server = 2;
    static constexpr std::uint32_t min_ttl_s = 10, max_ttl_s = 86'400, negative_ttl_s = 30;

    using Callback = void (*)(void* context, std::string_view name, std::optional<IpAddress> address) noexcept;

    explicit DnsResolver(Stack& stack) noexcept : stack_(stack) {
        for (auto& q : queries_) {
            q.owner = this;
            q.handler = {&q, &DnsResolver::received};
        }
    }

    DnsResolver(const DnsResolver&) = delete;
    DnsResolver& operator=(const DnsResolver&) = delete;

    /// Allows resolve(): the resolver is in the NetRuntime's list, its sockets are counted.
    void start(NetGrant<DnsResolver> grant) noexcept { grant_ = grant; }

    /// Up to two servers (both families); unspecified entries are ignored.
    void set_servers(std::span<const IpAddress> servers) noexcept {
        server_count_ = 0;
        for (const IpAddress& s : servers) {
            if (!s.is_unspecified() && server_count_ < servers_.size()) {
                servers_[server_count_++] = s;
            }
        }
    }
    void set_servers(std::span<const Ipv4Address> servers) noexcept {
        std::array<IpAddress, 2> all{};
        std::size_t n = 0;
        for (Ipv4Address s : servers) {
            if (n < all.size()) {
                all[n++] = s;
            }
        }
        set_servers(std::span<const IpAddress>(all.data(), n));
    }
    [[nodiscard]] std::size_t servers() const noexcept { return server_count_; }

    /// Cached address of `name` (nullopt: unknown, expired or cached NXDOMAIN).
    [[nodiscard]] std::optional<IpAddress> lookup(std::string_view name, DnsFamily family = DnsFamily::any) const noexcept {
        for (const std::uint16_t type : types(family)) {
            if (const CacheEntry* e = find(name, type); e != nullptr && !e->negative) {
                return e->address;
            }
        }
        return std::nullopt;
    }

    /// Resolve `name`; `callback` runs from service()/poll() (or right here for a cache
    /// hit). False if the name is invalid, no server is known or all query slots are busy.
    /// Before start() it is an error of the program.
    bool resolve(std::string_view name, Callback callback, void* context,
                 DnsFamily family = DnsFamily::any) noexcept {
        contract_assert(grant_);
        if (name.empty() || name.size() > max_name) {
            return false;
        }
        std::uint16_t ask = 0;  // the first type without a cache entry
        for (const std::uint16_t type : types(family)) {
            const CacheEntry* e = find(name, type);
            if (e == nullptr) {
                ask = type;
                break;
            }
            if (!e->negative) {
                callback(context, name, e->address);
                return true;
            }
            if (e->nxdomain) {
                break;  // the name does not exist (RFC 8020): for no type
            }
        }
        if (ask == 0) {
            callback(context, name, std::nullopt);
            return true;
        }
        if (server_count_ == 0 || !stack_.routable(servers_[0])) {
            return false;
        }
        for (auto& q : queries_) {
            if (!q.active) {
                q.name_len = name.size();
                std::copy(name.begin(), name.end(), q.name.begin());
                q.callback = callback;
                q.context = context;
                q.family = family;
                q.type = ask;
                q.attempt = 0;
                q.active = true;
                send(q);
                return true;
            }
        }
        return false;
    }

    void service() noexcept {
        for (auto& q : queries_) {
            if (q.active && rtos::reached(stack_.now_ms(), q.deadline_ms)) {
                if (q.attempt >= attempts_per_server * server_count_) {
                    finish(q, std::nullopt, 0);
                } else {
                    send(q);
                }
            }
        }
    }

    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        std::uint32_t best = 0;
        for (const auto& q : queries_) {
            if (q.active && (best == 0 || rtos::earlier(q.deadline_ms, best))) {
                best = q.deadline_ms;
            }
        }
        return best;
    }

private:
    static constexpr std::uint16_t type_cname = 5;

    /// The record types to ask for, in order. `any` asks for AAAA only when a global IPv6
    /// destination (2000::/3) has a route: on an IPv4-only network the AAAA round trip is wasted.
    [[nodiscard]] std::span<const std::uint16_t> types(DnsFamily family) const noexcept {
        static constexpr std::array<std::uint16_t, 2> both{dns::type_aaaa, dns::type_a};
        switch (family) {
            case DnsFamily::v4: return std::span(both).subspan(1);
            case DnsFamily::v6: return std::span(both).first(1);
            case DnsFamily::any: break;
        }
        return stack_.routable(IpAddress{Ipv6Address::from(0x2000, 0, 0, 0, 0, 0, 0, 1)}) ? std::span(both)
                                                                                             : std::span(both).subspan(1);
    }

    struct Query {
        DnsResolver* owner = nullptr;
        UdpHandler handler{};
        std::array<char, max_name> name{};
        std::size_t name_len = 0;
        Callback callback = nullptr;
        void* context = nullptr;
        std::uint16_t id = 0;
        std::uint16_t port = 0;   ///< 0: not bound
        std::uint16_t type = dns::type_a;
        DnsFamily family = DnsFamily::any;
        IpAddress server{};
        std::uint8_t attempt = 0;
        std::uint32_t deadline_ms = 0;
        bool active = false;
        [[nodiscard]] std::string_view view() const noexcept { return {name.data(), name_len}; }
    };

    struct CacheEntry {
        std::array<char, max_name> name{};
        std::size_t name_len = 0;
        IpAddress address{};
        std::uint32_t expires_ms = 0;
        std::uint16_t type = 0;
        bool negative = false;  ///< no such record (NODATA) or no such name
        bool nxdomain = false;
        bool valid = false;
    };

    static bool same_name(std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (dns::lower(a[i]) != dns::lower(b[i])) {
                return false;
            }
        }
        return true;
    }

    const CacheEntry* find(std::string_view name, std::uint16_t type) const noexcept {
        for (const auto& e : cache_) {
            if (e.valid && e.type == type && rtos::earlier(stack_.now_ms(), e.expires_ms) &&
                same_name({e.name.data(), e.name_len}, name)) {
                return &e;
            }
        }
        return nullptr;
    }

    void store(std::string_view name, std::uint16_t type, std::optional<IpAddress> address, bool nxdomain,
               std::uint32_t ttl_s) noexcept {
        CacheEntry* slot = &cache_[0];
        for (auto& e : cache_) {
            if (!e.valid || (e.type == type && same_name({e.name.data(), e.name_len}, name))) {
                slot = &e;
                break;
            }
            if (rtos::earlier(e.expires_ms, slot->expires_ms)) {
                slot = &e;  // evict the entry that expires first
            }
        }
        std::copy(name.begin(), name.end(), slot->name.begin());
        slot->name_len = name.size();
        slot->address = address.value_or(IpAddress{});
        slot->type = type;
        slot->negative = !address;
        slot->nxdomain = nxdomain;
        slot->expires_ms = stack_.now_ms() + std::clamp(ttl_s, min_ttl_s, max_ttl_s) * 1000;
        slot->valid = true;
    }

    void unbind(Query& q) noexcept {
        if (q.port != 0) {
            stack_.udp_unbind(q.port, q.handler);
            q.port = 0;
        }
    }

    void send(Query& q) noexcept {
        q.server = servers_[(q.attempt / attempts_per_server) % server_count_];
        ++q.attempt;
        q.deadline_ms = stack_.now_ms() + attempt_ms;
        // Fresh ID and source port for every attempt.
        unbind(q);
        for (int tries = 0; tries < 8 && q.port == 0; ++tries) {
            const auto port = static_cast<std::uint16_t>(49152 + stack_.random32() % 16384);
            if (stack_.udp_bind(grant_->part(UdpSocketSlot{}), port, q.handler)) {
                q.port = port;
            }
        }
        if (q.port == 0) {
            return;  // no free UDP socket: the attempt times out
        }
        q.id = static_cast<std::uint16_t>(stack_.random32());
        PacketRef p = stack_.allocate();
        if (!p) {
            return;
        }
        std::byte* h = p->append(dns::header_size);
        std::fill(h, h + dns::header_size, std::byte{0});
        store_be16(h, q.id);
        store_be16(h + 2, 0x0100);  // standard query, recursion desired
        store_be16(h + 4, 1);       // one question
        const std::size_t n = dns::write_name(p->data() + p->size(), p->tailroom(), q.view());
        if (n == 0) {
            return;
        }
        p->append(n);
        std::byte* t = p->append(4);
        store_be16(t, q.type);
        store_be16(t + 2, dns::class_in);
        stack_.udp_send(std::move(p), q.server, server_port, q.port);
    }

    /// `ttl_s` 0: no answer (timeout), nothing cached.
    void finish(Query& q, std::optional<IpAddress> address, std::uint32_t ttl_s, bool nxdomain = false) noexcept {
        if (address || ttl_s != 0) {
            store(q.view(), q.type, address, nxdomain, address ? ttl_s : negative_ttl_s);
        }
        if (!address && !nxdomain && ttl_s != 0 && q.type == dns::type_aaaa && q.family == DnsFamily::any) {
            q.type = dns::type_a;  // no AAAA record: ask for A
            q.attempt = 0;
            send(q);
            return;
        }
        unbind(q);
        q.active = false;
        q.callback(q.context, q.view(), address);
    }

    static void received(void* self, const UdpDatagram& d) noexcept {
        auto& q = *static_cast<Query*>(self);
        q.owner->reply(q, d);
    }

    void reply(Query& q, const UdpDatagram& d) noexcept {
        const auto m = d.payload;
        if (!q.active || d.source != q.server || d.source_port != server_port || m.size() < dns::header_size ||
            load_be16(m.data()) != q.id) {
            return;  // not the answer to this query: ignore (spoofing, late reply)
        }
        const std::uint16_t flags = load_be16(m.data() + 2);
        if ((flags & dns::flag_qr) == 0 || ((flags >> 11) & 0xF) != 0 || load_be16(m.data() + 4) != 1) {
            return;
        }
        // Question must be ours.
        const auto qend = dns::match_name(m, dns::header_size, q.view());
        if (!qend || *qend + 4 > m.size() || load_be16(m.data() + *qend) != q.type ||
            load_be16(m.data() + *qend + 2) != dns::class_in) {
            return;
        }
        const std::uint16_t rcode = flags & 0xF;
        if (rcode == 3) {
            finish(q, std::nullopt, negative_ttl_s, true);  // NXDOMAIN
            return;
        }
        if (rcode != 0 || (flags & 0x0200) != 0) {  // server failure, refused, truncated
            q.deadline_ms = stack_.now_ms();         // next attempt / server right away
            return;
        }
        // Answers: follow CNAMEs from the question name to an A record.
        std::array<char, max_name> target{};
        std::size_t target_len = q.name_len;
        std::copy(q.name.begin(), q.name.begin() + static_cast<std::ptrdiff_t>(q.name_len), target.begin());
        const std::uint16_t answers = load_be16(m.data() + 6);
        for (int pass = 0; pass < 8; ++pass) {
            bool followed = false;
            std::size_t pos = *qend + 4;
            for (std::uint16_t i = 0; i < answers; ++i) {
                const auto owner_end = dns::skip_name(m, pos);
                if (!owner_end || *owner_end + 10 > m.size()) {
                    return;
                }
                const std::size_t r = *owner_end;
                const std::uint16_t type = load_be16(m.data() + r);
                const std::uint16_t klass = load_be16(m.data() + r + 2);
                const std::uint32_t ttl = load_be32(m.data() + r + 4);
                const std::size_t rdlength = load_be16(m.data() + r + 8);
                const std::size_t rdata = r + 10;
                if (rdata + rdlength > m.size()) {
                    return;
                }
                const bool owner_matches = dns::match_name(m, pos, {target.data(), target_len}).has_value();
                if (owner_matches && klass == dns::class_in && type == q.type && type == dns::type_a &&
                    rdlength == 4) {
                    finish(q, IpAddress{Ipv4Address::load(m.data() + rdata)}, ttl);
                    return;
                }
                if (owner_matches && klass == dns::class_in && type == q.type && type == dns::type_aaaa &&
                    rdlength == 16) {
                    finish(q, IpAddress{Ipv6Address::load(m.data() + rdata)}, ttl);
                    return;
                }
                if (owner_matches && klass == dns::class_in && type == type_cname) {
                    const auto len = dns::read_name(m, rdata, target);
                    if (!len) {
                        return;
                    }
                    target_len = *len;
                    followed = true;
                    break;  // look for the new name from the start
                }
                pos = rdata + rdlength;
            }
            if (!followed) {
                break;
            }
        }
        finish(q, std::nullopt, negative_ttl_s);  // no record of this type (NODATA)
    }

    Stack& stack_;
    std::optional<NetGrant<DnsResolver>> grant_;  ///< from start()
    std::array<IpAddress, 2> servers_{};
    std::size_t server_count_ = 0;
    std::array<Query, MaxQueries> queries_{};
    std::array<CacheEntry, CacheEntries> cache_{};
};

}  // namespace rtos::net
