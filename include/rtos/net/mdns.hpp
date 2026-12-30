// SPDX-License-Identifier: MIT
//
// mDNS responder (RFC 6762) for one host name on every interface of the stack:
// answers A and AAAA queries for "<hostname>.local" with the addresses of the interface
// the query arrived on - over IPv4 (224.0.0.251) and, with Cfg::ipv6, over IPv6 (ff02::fb).
// The IPv6 records are the interface's usable addresses (link-local and global). The
// records asked for are answers, the other family's go into the additional section (6.2).
//
//   * probing (8.1): before an interface uses the name - and again whenever one of its
//     addresses changes (stack events) - three probes 250 ms apart (QU query for the
//     name, our address records in the authority section)
//   * simultaneous probes (8.2): another host probing the same name with a
//     lexicographically later record set wins (compared: the lowest record of each);
//     we probe again after one second
//   * conflict (9): a response claiming the name for an address not ours renames the
//     host to "<hostname>-2", "-3", ... and probes again on all interfaces
//   * announcing (8.3): two unsolicited responses one second apart, on each family the
//     interface has an address of
//   * multicast queries                -> multicast response to the group of the query's
//                                         family (ID 0, cache-flush bit)
//   * QU questions (unicast-response)  -> unicast response to the querier, port 5353
//   * legacy unicast (src port != 5353)-> unicast response with the query ID and the
//                                         question repeated, no cache-flush bit (6.7)
// Not implemented: known-answer suppression, services (DNS-SD), NSEC for the missing family.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/time.hpp"
#include "rtos/net/dns.hpp"
#include "rtos/net/stack.hpp"

namespace rtos::net {

inline constexpr std::uint16_t mdns_port = 5353;
inline constexpr Ipv4Address mdns_group = Ipv4Address::from(224, 0, 0, 251);
inline constexpr Ipv6Address mdns_group6 = Ipv6Address::from(0xff02, 0, 0, 0, 0, 0, 0, 0xfb);

template <class Stack>
class MdnsResponder {
public:
    using NetParts = NetPartList<UdpSocketSlot, EventHandlerSlot>;
    static constexpr std::size_t max_name = 64;
    static constexpr std::uint32_t probe_interval_ms = 250;
    static constexpr std::uint32_t announce_interval_ms = 1000;
    static constexpr std::uint32_t defer_ms = 1000;  ///< lost a simultaneous probe
    static constexpr std::uint8_t probes = 3, announcements = 2;

    /// Notified when a conflict renamed the host (e.g. to log the new name).
    using RenameCallback = void (*)(void* context, std::string_view name) noexcept;

    /// `hostname` without ".local"; the object stores a copy.
    MdnsResponder(Stack& stack, std::string_view hostname, std::uint32_t ttl_s = Stack::Config::mdns_ttl_s) noexcept
        : stack_(stack), ttl_s_(ttl_s) {
        base_len_ = std::min(hostname.size(), max_name - 12);  // room for "-NN.local"
        std::copy_n(hostname.begin(), base_len_, base_.begin());
        make_name();
    }

    MdnsResponder(const MdnsResponder&) = delete;
    MdnsResponder& operator=(const MdnsResponder&) = delete;

    /// Answer on the interfaces in `on` (default: all): join the group there and start
    /// probing where an address exists.
    [[nodiscard]] bool start(NetGrant<MdnsResponder> grant, InterfaceSet on = InterfaceSet::all(),
                             RenameCallback renamed = nullptr, void* context = nullptr) noexcept {
        on_ = on;
        renamed_ = renamed;
        rename_context_ = context;
        for (std::size_t n = 0; n < stack_.interface_count(); ++n) {
            const auto id = static_cast<InterfaceId>(n);
            if (on_.contains(id)) {
                if (!stack_.join(id, mdns_group)) {
                    return false;
                }
                if constexpr (Stack::has_ipv6) {
                    if (!stack_.ipv6().join(id, mdns_group6)) {
                        return false;
                    }
                }
                restart(id, 0);
            }
        }
        return stack_.udp_bind(grant.part(UdpSocketSlot{}), mdns_port, udp_handler_, on_) &&
               stack_.subscribe(grant.part(EventHandlerSlot{}), events_);
    }

    void service() noexcept {
        const std::uint32_t now = stack_.now_ms();
        for (std::size_t n = 0; n < stack_.interface_count(); ++n) {
            const auto id = static_cast<InterfaceId>(n);
            State& s = states_[n];
            if ((s.phase != Phase::Probing && s.phase != Phase::Announcing) ||
                !rtos::reached(now, s.next_ms)) {
                continue;
            }
            if (s.phase == Phase::Probing) {
                if (s.sent < probes) {
                    send_probe(id, s.sent == 0);
                    ++s.sent;
                    s.next_ms = now + probe_interval_ms;
                    continue;
                }
                s.phase = Phase::Announcing;  // nobody objected: the name is ours here
                s.sent = 0;
            }
            announce(id);
            s.next_ms = now + announce_interval_ms;
            if (++s.sent == announcements) {
                s.phase = Phase::Ready;
            }
        }
    }

    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        std::uint32_t best = 0;
        for (std::size_t n = 0; n < stack_.interface_count(); ++n) {
            const State& s = states_[n];
            if ((s.phase == Phase::Probing || s.phase == Phase::Announcing) &&
                (best == 0 || rtos::earlier(s.next_ms, best))) {
                best = s.next_ms;
            }
        }
        return best;
    }

    [[nodiscard]] std::string_view name() const noexcept { return {name_.data(), name_len_}; }
    /// The name is probed and in use on interface `id`.
    [[nodiscard]] bool ready(InterfaceId id) const noexcept { return states_[id].phase == Phase::Ready; }
    [[nodiscard]] std::uint32_t answered() const noexcept { return answered_; }
    [[nodiscard]] std::uint32_t conflicts() const noexcept { return conflicts_; }

private:
    enum class Phase : std::uint8_t { Idle, Probing, Announcing, Ready };
    struct State {
        Phase phase = Phase::Idle;
        std::uint8_t sent = 0;
        std::uint32_t next_ms = 0;
    };

    /// An address record of ours: type A or AAAA and its data.
    struct Record {
        std::uint16_t type = 0;
        std::uint8_t size = 0;
        std::array<std::byte, 16> data{};
        [[nodiscard]] std::span<const std::byte> rdata() const noexcept { return {data.data(), size}; }
        /// The order of 8.2: class (all IN), type, then the data bytes.
        [[nodiscard]] bool before(std::uint16_t other_type, std::span<const std::byte> other) const noexcept {
            if (type != other_type) {
                return type < other_type;
            }
            return std::lexicographical_compare(rdata().begin(), rdata().end(), other.begin(), other.end());
        }
    };
    static constexpr std::size_t max_records = 1 + (Stack::has_ipv6 ? Stack::ipv6_address_slots : 0);
    struct Records {
        std::array<Record, max_records> list{};
        std::size_t count = 0;
        [[nodiscard]] std::span<const Record> view() const noexcept { return {list.data(), count}; }
        [[nodiscard]] bool contains(std::uint16_t type, std::span<const std::byte> rdata) const noexcept {
            return std::ranges::any_of(view(), [&](const Record& r) {
                return r.type == type && std::ranges::equal(r.rdata(), rdata);
            });
        }
        [[nodiscard]] bool has(std::uint16_t type) const noexcept {
            return std::ranges::any_of(view(), [&](const Record& r) { return r.type == type; });
        }
    };

    /// The address records of interface `id`: its IPv4 address, its usable IPv6 addresses.
    [[nodiscard]] Records records_of(InterfaceId id) const noexcept {
        Records out;
        if (stack_.configured(id)) {
            Record& r = out.list[out.count++];
            r.type = dns::type_a;
            r.size = 4;
            stack_.local_address(id).store(r.data.data());
        }
        if constexpr (Stack::has_ipv6) {
            using Layer = typename Stack::Ipv6Layer;
            std::array<typename Layer::AddressInfo, Stack::ipv6_address_slots> addresses{};
            const std::size_t n = stack_.ipv6().addresses(id, addresses);
            for (std::size_t i = 0; i < n; ++i) {
                if (addresses[i].state == Layer::AddressState::Preferred ||
                    addresses[i].state == Layer::AddressState::Deprecated) {
                    Record& r = out.list[out.count++];
                    r.type = dns::type_aaaa;
                    r.size = 16;
                    addresses[i].address.store(r.data.data());
                }
            }
        }
        return out;
    }

    /// One of our own addresses (our multicast packets may come back).
    [[nodiscard]] bool ours(const IpAddress& a, InterfaceId id) const noexcept {
        if (a.is_v4()) {
            return a.v4() == stack_.local_address(id);
        }
        if constexpr (Stack::has_ipv6) {
            return stack_.ipv6().owner_of(a.v6()) != any_interface;
        }
        return false;
    }

    void make_name() noexcept {
        std::size_t n = base_len_;
        std::copy_n(base_.begin(), base_len_, name_.begin());
        if (suffix_ > 1) {  // "-2", "-3", ...
            name_[n++] = '-';
            std::array<char, 10> digits{};
            std::size_t d = 0;
            for (std::uint32_t v = suffix_; v != 0; v /= 10) {
                digits[d++] = static_cast<char>('0' + v % 10);
            }
            while (d != 0) {
                name_[n++] = digits[--d];
            }
        }
        for (char c : std::string_view(".local")) {
            name_[n++] = c;
        }
        name_len_ = n;
    }

    /// (Re)start probing on `id` after `delay_ms` (Idle without an address).
    void restart(InterfaceId id, std::uint32_t delay_ms) noexcept {
        State& s = states_[id];
        s.sent = 0;
        if (!on_.contains(id) || records_of(id).count == 0) {
            s.phase = Phase::Idle;
            return;
        }
        s.phase = Phase::Probing;
        s.next_ms = stack_.now_ms() + delay_ms + stack_.random32() % probe_interval_ms;
    }

    void rename() noexcept {
        ++conflicts_;
        ++suffix_;
        make_name();
        if (renamed_ != nullptr) {
            renamed_(rename_context_, name());
        }
        for (std::size_t n = 0; n < stack_.interface_count(); ++n) {
            restart(static_cast<InterfaceId>(n), 0);
        }
    }

    static void on_address(void* self, InterfaceId id, const Ipv4Config&) noexcept {
        static_cast<MdnsResponder*>(self)->restart(id, 0);
    }
    static void on_ipv6_address(void* self, InterfaceId id, const Ipv6Address&, ip6::AddressEvent e) noexcept {
        if (e != ip6::AddressEvent::Duplicate) {
            static_cast<MdnsResponder*>(self)->restart(id, 0);
        }
    }

    static void received(void* self, const UdpDatagram& d) noexcept { static_cast<MdnsResponder*>(self)->input(d); }

    void input(const UdpDatagram& d) noexcept {
        const auto msg = d.payload;
        if (msg.size() < dns::header_size || d.interface >= stack_.interface_count() || ours(d.source, d.interface)) {
            return;  // malformed, or our own packet looped back
        }
        const std::uint16_t flags = load_be16(msg.data() + 2);
        if (((flags >> 11) & 0xF) != 0) {
            return;  // non-standard opcode
        }
        if ((flags & dns::flag_qr) != 0) {
            response(d);
        } else {
            query(d);
        }
    }

    /// Iterate over the resource records of a message from section `first`
    /// (0 answers, 1 authority, 2 additional) on; f(owner offset, type, rdata span)
    /// returns false to stop. Returns false on a malformed message.
    template <class F>
    static bool records(std::span<const std::byte> msg, int first, F&& f) noexcept {
        std::size_t pos = dns::header_size;
        for (std::uint16_t q = 0; q < load_be16(msg.data() + 4); ++q) {
            const auto after = dns::skip_name(msg, pos);
            if (!after || *after + 4 > msg.size()) {
                return false;
            }
            pos = *after + 4;
        }
        for (int section = 0; section < 3; ++section) {
            const std::uint16_t count = load_be16(msg.data() + 6 + 2 * section);
            for (std::uint16_t r = 0; r < count; ++r) {
                const auto after = dns::skip_name(msg, pos);
                if (!after || *after + 10 > msg.size()) {
                    return false;
                }
                const std::size_t length = load_be16(msg.data() + *after + 8);
                if (*after + 10 + length > msg.size()) {
                    return false;
                }
                if (section >= first &&
                    !f(pos, load_be16(msg.data() + *after), msg.subspan(*after + 10, length))) {
                    return true;
                }
                pos = *after + 10 + length;
            }
        }
        return true;
    }

    /// Another host answers for our name: a conflict unless it has our address.
    void response(const UdpDatagram& d) noexcept {
        const State& s = states_[d.interface];
        if (s.phase == Phase::Idle) {
            return;
        }
        const Records mine = records_of(d.interface);
        bool conflict = false;
        records(d.payload, 0, [&](std::size_t owner, std::uint16_t type, std::span<const std::byte> rdata) noexcept {
            if (!dns::match_name(d.payload, owner, name())) {
                return true;
            }
            // While probing any record for the name counts (8.1); afterwards only an
            // address that is not ours (9).
            conflict = s.phase == Phase::Probing || !mine.contains(type, rdata);
            return !conflict;
        });
        if (conflict) {
            rename();
        }
    }

    void query(const UdpDatagram& d) noexcept {
        const auto msg = d.payload;
        State& s = states_[d.interface];
        if (s.phase == Phase::Probing && load_be16(msg.data() + 8) != 0) {
            // Simultaneous probe (8.2): compare the lowest records of the authority sections.
            const Records mine = records_of(d.interface);
            const Record* lowest = nullptr;
            for (const Record& r : mine.view()) {
                if (lowest == nullptr || r.before(lowest->type, lowest->rdata())) {
                    lowest = &r;
                }
            }
            bool theirs = false;
            std::uint16_t their_type = 0;
            std::span<const std::byte> their_data{};
            records(msg, 1, [&](std::size_t owner, std::uint16_t type, std::span<const std::byte> rdata) noexcept {
                if (dns::match_name(msg, owner, name())) {
                    const bool lower = type < their_type || (type == their_type && std::lexicographical_compare(
                                                                                       rdata.begin(), rdata.end(),
                                                                                       their_data.begin(), their_data.end()));
                    if (!theirs || lower) {
                        theirs = true;
                        their_type = type;
                        their_data = rdata;
                    }
                }
                return true;
            });
            const bool lost = theirs && lowest != nullptr && lowest->before(their_type, their_data);
            if (lost) {
                restart(d.interface, defer_ms);
            }
            return;
        }
        if (s.phase != Phase::Announcing && s.phase != Phase::Ready) {
            return;
        }
        const std::uint16_t id = load_be16(msg.data());
        const std::uint16_t questions = load_be16(msg.data() + 4);
        std::size_t pos = dns::header_size;
        for (std::uint16_t q = 0; q < questions; ++q) {
            const auto matched = dns::match_name(msg, pos, name());
            const auto after = matched ? matched : dns::skip_name(msg, pos);
            if (!after || *after + 4 > msg.size()) {
                return;
            }
            const std::uint16_t type = load_be16(msg.data() + *after);
            const std::uint16_t klass = load_be16(msg.data() + *after + 2);
            const Records mine = records_of(d.interface);
            const bool have = type == dns::type_any ? mine.count != 0 : mine.has(type);
            if (matched && have && (type == dns::type_a || type == dns::type_aaaa || type == dns::type_any) &&
                (klass & dns::class_mask) == dns::class_in) {
                ++answered_;
                const bool legacy = d.source_port != mdns_port;
                const IpAddress group = d.source.is_v4() ? IpAddress{mdns_group} : IpAddress{mdns_group6};
                if (legacy) {
                    send_answer(d.interface, d.source, d.source_port, type, true, id, msg.subspan(pos, *after + 4 - pos));
                } else if ((klass & 0x8000) != 0) {  // QU
                    send_answer(d.interface, d.source, mdns_port, type, false, 0, {});
                } else {
                    send_answer(d.interface, group, mdns_port, type, false, 0, {});
                }
                return;
            }
            pos = *after + 4;
        }
    }

    /// Our address records of `id` whose type `answer(type)` selects: the first with the name at
    /// `name_at` (0: written in full, its offset is returned there), the rest compressed.
    template <class Select>
    std::uint16_t append_records(PacketBuffer& p, const Records& mine, bool cache_flush, std::size_t& name_at,
                                 Select select) noexcept {
        std::uint16_t count = 0;
        for (const Record& r : mine.view()) {
            if (!select(r.type)) {
                continue;
            }
            if (name_at == 0) {
                const std::size_t n = dns::write_name(p.data() + p.size(), p.tailroom() > 26 ? p.tailroom() - 26 : 0, name());
                if (n == 0) {
                    return count;
                }
                name_at = p.size();
                p.append(n);
            } else {
                if (p.tailroom() < std::size_t{12} + r.size) {
                    return count;
                }
                std::byte* n = p.append(2);
                n[0] = std::byte{static_cast<std::uint8_t>(0xC0 | (name_at >> 8))};
                n[1] = std::byte{static_cast<std::uint8_t>(name_at)};
            }
            std::byte* rr = p.append(10);
            store_be16(rr, r.type);
            store_be16(rr + 2, cache_flush ? static_cast<std::uint16_t>(dns::class_in | 0x8000) : dns::class_in);
            store_be32(rr + 4, ttl_s_);
            store_be16(rr + 8, r.size);
            p.append(r.rdata());
            ++count;
        }
        return count;
    }

    void send_probe(InterfaceId id, bool unicast_response) noexcept {
        const Records mine = records_of(id);
        if (mine.count == 0) {
            return;
        }
        // The probe goes out on each family the interface has an address of.
        for (int family = 0; family < 2; ++family) {
            const bool v6 = family == 1;
            if (v6 ? !mine.has(dns::type_aaaa) : !mine.has(dns::type_a)) {
                continue;
            }
            PacketRef p = stack_.allocate();
            if (!p) {
                return;
            }
            std::byte* h = p->append(dns::header_size);
            std::fill(h, h + dns::header_size, std::byte{0});
            store_be16(h + 4, 1);  // one question
            const std::size_t n = dns::write_name(p->data() + p->size(), p->tailroom() - 4, name());
            if (n == 0) {
                return;
            }
            p->append(n);
            std::byte* q = p->append(4);
            store_be16(q, dns::type_any);
            store_be16(q + 2, unicast_response ? static_cast<std::uint16_t>(dns::class_in | 0x8000) : dns::class_in);
            std::size_t name_at = dns::header_size;
            const std::uint16_t proposed = append_records(*p, mine, false, name_at, [](std::uint16_t) { return true; });
            store_be16(p->data() + 8, proposed);  // the authority section
            send(id, std::move(p), v6 ? IpAddress{mdns_group6} : IpAddress{mdns_group}, mdns_port);
        }
    }

    void announce(InterfaceId id) noexcept {
        const Records mine = records_of(id);
        if (mine.has(dns::type_a)) {
            send_answer(id, mdns_group, mdns_port, dns::type_any, false, 0, {});
        }
        if (mine.has(dns::type_aaaa)) {
            send_answer(id, mdns_group6, mdns_port, dns::type_any, false, 0, {});
        }
    }

    /// A response with the records of `type` (any: all) as answers and the others as additional
    /// records (6.2).
    void send_answer(InterfaceId id, const IpAddress& to, std::uint16_t port, std::uint16_t type, bool legacy,
                     std::uint16_t query_id, std::span<const std::byte> question) noexcept {
        const Records mine = records_of(id);
        if (mine.count == 0) {
            return;
        }
        PacketRef p = stack_.allocate();
        if (!p) {
            return;
        }
        std::byte* h = p->append(dns::header_size);
        std::fill(h, h + dns::header_size, std::byte{0});
        store_be16(h, query_id);
        store_be16(h + 2, dns::flag_qr | dns::flag_aa);
        store_be16(h + 4, question.empty() ? 0 : 1);
        std::size_t name_at = 0;
        if (!question.empty()) {
            if (question.size() > p->tailroom()) {
                return;
            }
            p->append(question);
            name_at = dns::header_size;  // the question's name
        }
        const auto answer = [type](std::uint16_t t) { return type == dns::type_any || t == type; };
        const std::uint16_t answers = append_records(*p, mine, !legacy, name_at, answer);
        const std::uint16_t additional =
            append_records(*p, mine, !legacy, name_at, [&](std::uint16_t t) { return !answer(t); });
        store_be16(p->data() + 6, answers);
        store_be16(p->data() + 10, additional);
        send(id, std::move(p), to, port);
    }

    void send(InterfaceId id, PacketRef p, const IpAddress& to, std::uint16_t port) noexcept {
        if constexpr (!Stack::has_ipv6) {
            if (!to.is_v4()) {
                return;
            }
        }
        stack_.udp_send_on(id, std::move(p), to, port, mdns_port);
    }

    Stack& stack_;
    std::array<char, max_name> base_{};
    std::size_t base_len_ = 0;
    std::array<char, max_name> name_{};
    std::size_t name_len_ = 0;
    std::uint32_t suffix_ = 1;
    std::uint32_t ttl_s_;
    std::array<State, Stack::max_interfaces> states_{};
    std::uint32_t answered_ = 0;
    std::uint32_t conflicts_ = 0;
    InterfaceSet on_ = InterfaceSet::none();
    RenameCallback renamed_ = nullptr;
    void* rename_context_ = nullptr;
    UdpHandler udp_handler_{this, &MdnsResponder::received};
    NetEventHandler events_{this, nullptr, &MdnsResponder::on_address, nullptr, &MdnsResponder::on_ipv6_address};
};

}  // namespace rtos::net
