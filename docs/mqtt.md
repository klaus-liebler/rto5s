# MQTT

An MQTT 3.1.1 client, and a gateway that makes the registers of a device (the same ones Modbus and OPC UA serve) available as topics.

| Part | File | Contents |
|---|---|---|
| Packets | [packet.hpp](../include/rtos/mqtt/packet.hpp) | encoders and parsers of the control packets, pure functions |
| Client | [mqtt_client.hpp](../include/rtos/net/mqtt_client.hpp) | `MqttClient`: one connection to a broker, reconnects by itself |
| Registers | [mqtt_registers.hpp](../include/rtos/net/mqtt_registers.hpp) | `MqttRegisters`: variables of a `modbus::RegisterMap` as topics with JSON values |
| JSON | [json.hpp](../include/rtos/json/json.hpp) | parser and writer without heap, usable on their own |

## Registers as topics

```cpp
constexpr std::array<net::MqttVariable, 2> variables{{
    {.name = "Led", .table = modbus::Table::Holding, .address = 0, .writable = true},
    {.name = "Uptime", .table = modbus::Table::Input, .address = 0, .words = 2},   // u32, high word first
}};
static_assert(net::valid_mqtt_variables(variables));

net::MqttRegisters<Stack, variables.size()> mqtt{stack, dns, registers, variables, &unix_ms};
mqtt.select(0b01);                                              // publish Led when it changes
net::NetRuntime runtime{stack, net::service<"dns">(dns), net::service<"mqtt">(mqtt)};  // the client included
runtime.start<"dns">();
runtime.start<"mqtt">(net::MqttRegistersConfig{
    .client = {.host = "broker.example", .connect = {.client_id = "fcu"}}, .base = "fcu"});
```

`select()` may be called at any time. `start()` with another configuration replaces the connection. The text in the configuration must stay valid until `stop()`.

| Topic | Direction | Payload |
|---|---|---|
| `fcu/value/Led` | from the device | `{"value":1,"time":1700000000123}`; `time` is the Unix time in ms, missing while the clock is not synchronised |
| `fcu/set/Led` | to the device | `1`, `true` or `{"value":1}` |
| `fcu/set` | to the device | `{"Led":1,"Speed":200}`: everything is checked first, then written |
| `fcu/get/Led` | to the device | anything: the current value is published once, selected or not |
| `fcu/get` | to the device | empty: all variables; `["Led","Uptime"]`: these |
| `fcu/error` | from the device | `{"name":"Uptime","error":"read only"}`: why a command had no effect |
| `fcu/status` | from the device, retained | `online`, `offline` (also sent by the broker when the device disappears) |

With mosquitto's tools:

```
mosquitto_sub -h broker.example -t 'fcu/#' -v
mosquitto_pub -h broker.example -t fcu/set/Led -m 1
mosquitto_pub -h broker.example -t fcu/get -n
```

- **Changes:** the selected variables are compared with the last published value every `interval_ms` (default 100). A value that changes faster is published with its latest value. After every connect all selected values are published.
- **Writing** goes through `RegisterMap::write`, like a Modbus or OPC UA client: its write filter and write hook apply.
- **Retained commands are refused.** The broker would repeat them after every connect, and an old `set` would overwrite the current state.

## Client

- **Connection:** host name (DNS) or IPv4 address, user name and password, last will. After a lost connection the client tries again after 1 s, then 2, 4, … up to 64 s, plus up to 1 s at random.
- **Quality of service:** outgoing QoS 0, incoming up to QoS 1. Commands can arrive twice: make them idempotent.
- **Output** is written straight into packet buffers; everything published in one pass of the network thread leaves in one TCP segment. `publish()` returns false when there is no room: keep the value and try again.
- **Limits:** a message we send fits one TCP segment. Received packets larger than `RxBytes` (512) are skipped (`stats().oversized`).
- **No TLS:** the password and all values are readable in the network. Use it in a trusted network only, and limit what the device's account may do on the broker.

## JSON

```cpp
if (const auto v = json::parse(text)) {                            // the whole text is checked once
    const auto [host, port] = v->find("host", "port");             // several members in one pass
    const int p = port ? port->integer<int>().value_or(1883) : 1883;
}
json::Writer w{buffer};
w.begin_object().member("value", 1).end_object();                  // {"value":1}
```

Values are views into the text: no nodes, no heap, nesting up to 32.

## Tests

Levels as in the [test overview](test-overview.md); counts are host test cases (13.12.2026).

| Level | Test | What it checks |
|---|---|---|
| Host | [mqtt_test.cpp](../tests/mqtt_test.cpp) (28) | the packets (fixed header, CONNECT, PUBLISH, everything else refused), the client against a scripted broker over the stack: packets split anywhere, acknowledgments, oversized packets skipped, keep-alive and a silent broker, reconnects with growing pauses, a refused CONNECT, malformed packets, DNS names; the gateway: announcement and will, get, set and refused sets, publishing only changed variables, the selection again after a reconnect |
| Host | [json_test.cpp](../tests/json_test.cpp) (13) | the grammar, exact integers in every spelling, doubles, escapes, nesting limit, the writer; [JSONTestSuite](https://github.com/nst/JSONTestSuite) and cases of RapidJSON ([json_suite.tsv](../tests/json_suite.tsv), 478 cases, imported by [import_json_suites.py](../tools/import_json_suites.py)) |
| Fuzzing | AFL++ harnesses `json` and `mqtt` ([fuzzing](fuzzing.md)) | the parser, the client with whatever a broker sends |
| Emulator | `net_renode` ([net_test.py](../emulation/net_test.py)) | the test script is the broker of `fcu_net`: status, get, set, publishing on change, errors |
| Conformance (board) | Eclipse Paho MQTT test broker ([paho_interop.py](../emulation/conformance/paho_interop.py), [conformance](conformance.md)) | 6 of 6 scenarios, none of the 31 normative statements the broker checked violated |
| Hardware | `tools/hwtest`, part `net` ([hwtest](hwtest.md)) | the PC is the broker (the runner's own): online status retained, get with time, set, set with an object, a read-only variable reports an error; 13.12.2026: all passed |
