// SPDX-License-Identifier: MIT
//
// Registers as MQTT topics: the variables of a modbus::RegisterMap behind an MqttClient. One service
// for the network thread, the client included (docs/mqtt.md has the topics with examples).
//
//   we publish                                       we subscribe to
//     <base>/value/<Name>  {"value":5,"time":...}       <base>/set/<Name>  5, true or {"value":5}
//     <base>/error         {"name":...,"error":...}     <base>/set         {"<Name>":5,...}
//     <base>/status        online / offline (retained)  <base>/get/<Name>  (payload ignored)
//                                                       <base>/get         empty: all, or ["<Name>",...]
//
//   * A selected variable (select()) is published when it changed, looked at every interval_ms, and
//     once after every connect. A value that changes faster is published with its latest value; no
//     change is kept for later.
//   * get publishes the value once, selected or not.
//   * set goes through RegisterMap::write: what refuses a Modbus client refuses an MQTT client too.
//     An object is checked completely before anything is written.
//   * Retained commands are refused: the broker would repeat them after every connect.
#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/json/json.hpp"
#include "rtos/modbus/modbus.hpp"
#include "rtos/net/mqtt_client.hpp"
#include "rtos/net/service.hpp"

namespace rtos::net {

struct MqttVariable {
    std::string_view name;
    modbus::Table table{};
    std::uint16_t address = 0;
    std::uint8_t words = 1;  ///< 1 or 2 (high word first)
    bool is_signed = false;
    bool writable = false;   ///< only in Table::Holding
};

inline constexpr std::size_t mqtt_max_base = 48, mqtt_max_name = 64;

/// A part of a topic we can publish to: no wildcards, no control characters.
[[nodiscard]] constexpr bool valid_mqtt_topic(std::string_view s, std::size_t max) noexcept {
    return !s.empty() && s.size() <= max &&
           std::ranges::none_of(s, [](char c) { return c == '+' || c == '#' || static_cast<unsigned char>(c) < 0x20 || c == 0x7F; });
}

/// For a static_assert on the table: names unique and valid, sizes supported.
[[nodiscard]] constexpr bool valid_mqtt_variables(std::span<const MqttVariable> v) noexcept {
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (!valid_mqtt_topic(v[i].name, mqtt_max_name) || v[i].name.contains('/') || v[i].words < 1 || v[i].words > 2 ||
            (v[i].writable && v[i].table != modbus::Table::Holding)) {
            return false;
        }
        for (std::size_t k = 0; k < i; ++k) {
            if (v[k].name == v[i].name) {
                return false;
            }
        }
    }
    return true;
}

/// The views must stay valid until stop(). The will is ours.
struct MqttRegistersConfig {
    MqttClientConfig client{};
    std::string_view base;  ///< valid_mqtt_topic(base, mqtt_max_base)
    std::uint32_t interval_ms = 100;
};

template <class Stack, std::size_t N, class Client = MqttClient<Stack>>
class MqttRegisters {
public:
    using NetParts = NetPartList<Client>;
    using Selection = std::bitset<N>;
    /// Unix time in ms, 0: unknown (then the messages have no "time").
    using Clock = std::uint64_t (*)() noexcept;

    /// The variables must exist in `map`.
    template <class Dns>
    MqttRegisters(Stack& stack, Dns& dns, modbus::RegisterMap& map, std::span<const MqttVariable, N> variables,
                  Clock clock = nullptr) noexcept
        : stack_(stack), map_(map), variables_(variables), clock_(clock),
          client_(stack, dns, {this, &MqttRegisters::on_online, &MqttRegisters::on_received}) {}

    MqttRegisters(const MqttRegisters&) = delete;
    MqttRegisters& operator=(const MqttRegisters&) = delete;

    void start(NetGrant<MqttRegisters> grant, const MqttRegistersConfig& config) noexcept {
        contract_assert(valid_mqtt_topic(config.base, mqtt_max_base) && config.interval_ms != 0);
        stop();
        config_ = config;
        status_topic_size_ = topic(status_topic_, "/status").size();
        config_.client.connect.will = {.topic = status_topic(), .payload = "offline", .retain = true};
        client_.start(grant.part(client_), config_.client);
    }

    void stop() noexcept {
        (void)client_.publish({.topic = status_topic(), .payload = "offline", .retain = true});
        client_.stop();
    }

    /// Variables to publish when they change (bit = index in the table).
    void select(const Selection& selection) noexcept {
        pending_ |= selection & ~selected_;
        selected_ = selection;
    }
    [[nodiscard]] const Selection& selection() const noexcept { return selected_; }

    [[nodiscard]] const Client& client() const noexcept { return client_; }
    /// Of the client (trace.hpp).
    void set_trace(const trace::Sink& sink) noexcept { client_.set_trace(sink); }

    // ---- NetService ------------------------------------------------------------------------------

    void service() noexcept {
        client_.service();
        if (!client_.online()) {
            return;
        }
        greeted_ = greeted_ || greet();
        if (greeted_) {
            scan();
            publish_pending();
        }
        client_.flush();
    }

    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        return earliest(client_.next_deadline(), client_.online() && selected_.any() ? next_scan_ms_ : 0);
    }

private:
    using Topic = std::array<char, mqtt_max_base + 8 + mqtt_max_name>;

    [[nodiscard]] std::string_view status_topic() const noexcept { return {status_topic_.data(), status_topic_size_}; }

    std::string_view topic(Topic& out, std::string_view kind, std::string_view name = {}) const noexcept {
        char* p = out.data();
        for (const std::string_view part : {config_.base, kind, name}) {
            p = std::ranges::copy(part, p).out;
        }
        return {out.data(), p};
    }

    // ---- publishing --------------------------------------------------------------------------------

    static void on_online(void* self) noexcept {
        auto& r = *static_cast<MqttRegisters*>(self);
        r.greeted_ = false;
        r.pending_ = r.selected_;
        r.next_scan_ms_ = r.stack_.now_ms() + r.config_.interval_ms;
    }

    /// The start of a session; repeated as a whole if there was no room for a part of it.
    bool greet() noexcept {
        [[indeterminate]] Topic set, get;
        return client_.subscribe(topic(set, "/set/#")) && client_.subscribe(topic(get, "/get/#")) &&  // "x/#" includes "x"
               client_.publish({.topic = status_topic(), .payload = "online", .retain = true});
    }

    [[nodiscard]] std::uint32_t read(std::size_t i) noexcept {
        const MqttVariable& v = variables_[i];
        std::array<std::uint16_t, 2> w{};
        (void)map_.read(v.table, v.address, std::span(w).first(v.words));
        return v.words == 2 ? std::uint32_t{w[0]} << 16 | w[1]
               : v.is_signed ? static_cast<std::uint32_t>(static_cast<std::int16_t>(w[0]))
                             : w[0];
    }

    void scan() noexcept {
        const std::uint32_t now = stack_.now_ms();
        if (!rtos::reached(now, next_scan_ms_)) {
            return;
        }
        next_scan_ms_ = now + config_.interval_ms;
        for (std::size_t i = 0; i < N; ++i) {
            if (selected_[i] && !pending_[i] && read(i) != published_[i]) {
                pending_.set(i);
            }
        }
    }

    /// As many values as there is room for, round robin: the rest follows in later passes.
    void publish_pending() noexcept {
        for (std::size_t k = 0; k < N && pending_.any(); ++k, next_ = (next_ + 1) % N) {
            if (!pending_[next_]) {
                continue;
            }
            const std::uint32_t value = read(next_);
            [[indeterminate]] Topic t;
            [[indeterminate]] std::array<char, 64> text;
            json::Writer w{text};
            w.begin_object();
            if (variables_[next_].is_signed) {
                w.member("value", static_cast<std::int32_t>(value));
            } else {
                w.member("value", value);
            }
            if (const std::uint64_t time = clock_ != nullptr ? clock_() : 0; time != 0) {
                w.member("time", time);
            }
            if (!client_.publish({.topic = topic(t, "/value/", variables_[next_].name), .payload = w.end_object().text()})) {
                return;
            }
            published_[next_] = value;
            pending_.reset(next_);
        }
    }

    /// Dropped without room: the sender sees the missing effect.
    void report(std::string_view name, std::string_view error) noexcept {
        [[indeterminate]] Topic t;
        [[indeterminate]] std::array<char, 256> text;
        json::Writer w{text};
        w.begin_object().member("name", name.substr(0, mqtt_max_name)).member("error", error).end_object();
        if (w.ok()) {
            (void)client_.publish({.topic = topic(t, "/error"), .payload = w.text()});
        }
    }

    // ---- commands ----------------------------------------------------------------------------------

    static void on_received(void* self, const mqtt::Message& m) noexcept { static_cast<MqttRegisters*>(self)->received(m); }

    void received(const mqtt::Message& m) noexcept {
        std::string_view t = m.topic;
        if (!t.starts_with(config_.base)) {
            return;
        }
        t.remove_prefix(config_.base.size());
        const bool is_set = t.starts_with("/set");
        if (!is_set && !t.starts_with("/get")) {
            return;
        }
        t.remove_prefix(4);
        const bool one = t.starts_with('/');
        t.remove_prefix(one);
        if (m.retain) {
            report(t, "retained command ignored");
        } else if (is_set) {
            one ? set(t, m.payload) : set_several(m.payload);
        } else {
            one ? get(t) : get_several(m.payload);
        }
    }

    /// Index of the variable `name` (a text or a JSON string); N: none, reported.
    template <class Name>
    std::size_t find(const Name& name) noexcept {
        for (std::size_t i = 0; i < N; ++i) {
            if (name == variables_[i].name) {
                return i;
            }
        }
        if constexpr (std::same_as<Name, json::Value>) {
            [[indeterminate]] std::array<char, mqtt_max_name> text;
            report(name.string(text).value_or(""), "unknown variable");
        } else {
            report(name, "unknown variable");
        }
        return N;
    }

    void get(std::string_view name) noexcept {
        if (const std::size_t i = find(name); i != N) {
            pending_.set(i);
        }
    }

    void get_several(std::string_view payload) noexcept {
        if (payload.empty()) {
            pending_.set();
            return;
        }
        const auto names = json::parse(payload);
        if (!names || names->kind() != json::Kind::Array) {
            report("", "expected an array of names");
            return;
        }
        for (const json::Value name : names->elements()) {
            if (const std::size_t i = find(name); i != N) {
                pending_.set(i);
            }
        }
    }

    /// The registers for `value`; nullopt: not possible, reported.
    std::optional<std::uint32_t> convert(std::size_t i, const json::Value& value) noexcept {
        const MqttVariable& v = variables_[i];
        if (!v.writable) {
            report(v.name, "read only");
            return std::nullopt;
        }
        const auto flag = value.boolean();
        const auto number = flag ? std::optional<std::int64_t>(*flag) : value.integer<std::int64_t>();
        const int bits = 16 * v.words;
        const std::int64_t lowest = v.is_signed ? -(std::int64_t{1} << (bits - 1)) : 0;
        if (!number || *number < lowest || *number >= lowest + (std::int64_t{1} << bits)) {
            report(v.name, "value out of range");
            return std::nullopt;
        }
        return static_cast<std::uint32_t>(*number);
    }

    void write(std::size_t i, std::uint32_t value) noexcept {
        const MqttVariable& v = variables_[i];
        const std::array<std::uint16_t, 2> w{static_cast<std::uint16_t>(value >> 16), static_cast<std::uint16_t>(value)};
        if (map_.write(v.address, std::span(w).last(v.words)) != modbus::Exception::None) {
            report(v.name, "write refused");
        }
    }

    void set(std::string_view name, std::string_view payload) noexcept {
        const std::size_t i = find(name);
        if (i == N) {
            return;
        }
        auto value = json::parse(payload);
        if (value && value->kind() == json::Kind::Object) {
            value = value->find("value");
        }
        if (!value) {
            report(name, "expected a number");
        } else if (const auto registers = convert(i, *value)) {
            write(i, *registers);
        }
    }

    void set_several(std::string_view payload) noexcept {
        const auto object = json::parse(payload);
        if (!object || object->kind() != json::Kind::Object) {
            report("", "expected an object");
            return;
        }
        for (const json::Member m : object->members()) {
            if (const std::size_t i = find(m.name); i == N || !convert(i, m.value)) {
                return;
            }
        }
        for (const json::Member m : object->members()) {
            const std::size_t i = find(m.name);
            write(i, *convert(i, m.value));
        }
    }

    Stack& stack_;
    modbus::RegisterMap& map_;
    std::span<const MqttVariable, N> variables_;
    Clock clock_;
    MqttRegistersConfig config_{};
    Selection selected_{};
    Selection pending_{};                      ///< to be published
    std::array<std::uint32_t, N> published_{};  ///< the last value sent
    std::size_t next_ = 0;
    std::uint32_t next_scan_ms_ = 0;
    bool greeted_ = false;
    Topic status_topic_{};
    std::size_t status_topic_size_ = 0;
    Client client_;
};

}  // namespace rtos::net
