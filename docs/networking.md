# Networking

The IP stack ([include/rtos/net](../include/rtos/net)) is a zero-copy dual stack (IPv4, and IPv6 with `Cfg::ipv6`: [ipv6.md](ipv6.md)) for one thread. It runs with several interfaces, and every service runs in the same network thread.

## Network thread

```
 network thread (one loop, no locks)
   NetRuntime::run_once(now)
     Stack::poll        frames of all interfaces, link changes, ARP, address checks, TCP timers
     services           AppTasks, DHCP, DNS, mDNS, SNTP, HTTPS, Modbus, OPC UA, USB ... (service / next_deadline)
     one background step   round robin: one TLS handshake flight, one download record, one RSA open
     Stack::flush       FINs, ACKs and windows the services triggered
   -> background work pending: next pass at once (no sleep),
      otherwise sleep until the earliest deadline or until a driver IRQ wakes the thread

 Stack ── interface 0: Ethernet (STM32H5 ETH)   own address, ARP, multicast, link
       └─ interface 1: e.g. USB CDC-NCM          own address, ARP, multicast, link
       shared: TCP, UDP, packet pool, routing (directly connected net, else the first interface with a gateway)
```

A **service** is anything with `void service() noexcept` and `std::uint32_t next_deadline() const noexcept` ([service.hpp](../include/rtos/net/service.hpp)). Services receive network input through the stack's callbacks during `Stack::poll()`, in the same thread. They react to address and link changes through `stack.subscribe()` instead of polling.

### The list of services

The application names its services once, as the arguments of the runtime. The order of the list is the order they run in:

```cpp
net::NetRuntime runtime{stack, net::service<"dhcp">(dhcp), net::service<"dns">(dns), net::service<"https">(server),
                        net::service<"modbus", 2>(modbus)};          // started twice, on different interfaces

// in the network thread
runtime.start<"dns">();
if (!runtime.start<"dhcp">() || !runtime.start<"https">(443) ||      // the arguments of the service's start()
    !runtime.start<"modbus">(502, InterfaceSet::of({eth})) || !runtime.start<"modbus", 1>(502, InterfaceSet::of({usb}))) ...
```

- **Places are counted at compile time.** Every service states which places of the stack it takes (`NetParts`, [slots.hpp](../include/rtos/net/slots.hpp)): TCP listeners, UDP sockets, event handlers. If the sum is larger than the stack's configuration, the build stops: `the services need 2 TCP listeners (modbus 1, server 1), the stack has 1: raise tcp_listeners in its configuration`. More places than needed are allowed.
- **A service that is not in the list cannot be started.** `start()` needs a `NetGrant`, which only the runtime makes. `Tcp::listen()`, `udp_bind()` and `subscribe()` need one too, and only for places the service has declared.
- `start()` returns `false` when the service could not start (for example, the port is in use); the result must not be ignored. A service without `start()` only stands in the list.
- As a member of a class, the type is written out: `NetRuntime<Stack, ListedService<"https", Server>, ...> runtime{stack, service<"https">(server), ...}`.
- The number of TCP connections is not checked: how many are open at once depends on the clients.
- Checked at run time only: `DnsResolver` must have been started before `resolve()` (a contract), and an entry started more often than the list says with the same index. Two runtimes on one stack are not added up.

## Protocols

| Protocol | File | Notes |
|---|---|---|
| ARP, IPv4, ICMP, UDP, TCP | [stack.hpp](../include/rtos/net/stack.hpp), [tcp.hpp](../include/rtos/net/tcp.hpp) | no Nagle: every write goes out at once with PSH; RFC 5961 checks, zero-window probes, SYN flood handling |
| DHCP client | [dhcp.hpp](../include/rtos/net/dhcp.hpp) | per interface: address, router, DNS and NTP servers, renewal at T1/T2. The address is used only after an ARP check (RFC 5227), with DHCPDECLINE on a conflict. INIT-REBOOT after a link change. |
| DHCP server | [dhcp_server.hpp](../include/rtos/net/dhcp_server.hpp) | for a point-to-point interface such as USB CDC-NCM; hands out no router |
| DNS resolver | [dns_resolver.hpp](../include/rtos/net/dns_resolver.hpp) | A records with CNAME, cache with TTL, random ID and source port per query (RFC 5452) |
| mDNS | [mdns.hpp](../include/rtos/net/mdns.hpp) | `<name>.local` on all interfaces, probing before use, renaming (`name-2`, …) on a conflict (RFC 6762) |
| SNTP | [sntp.hpp](../include/rtos/net/sntp.hpp) | Unix time in ms, server from DHCP option 42 or DNS |
| TLS 1.3 | [tls.hpp](../include/rtos/net/tls.hpp) | wolfSSL with a static pool; X25519/P-256, ChaCha20-Poly1305 (preferred: the H563 has no AES accelerator) and AES-128-GCM; Thumb-2 assembly for ECC, ChaCha20, Poly1305, SHA-2 |
| HTTP, WebSocket | [http.hpp](../include/rtos/net/http.hpp), [websocket.hpp](../include/rtos/net/websocket.hpp) | parsers checked by the fuzzer |
| HTTPS server | [https_server.hpp](../include/rtos/net/https_server.hpp) | static resources with content encoding, one WebSocket endpoint |
| Modbus TCP | [modbus_tcp_server.hpp](../include/rtos/net/modbus_tcp_server.hpp) | see [Modbus](modbus.md) |
| MQTT client | [mqtt_client.hpp](../include/rtos/net/mqtt_client.hpp) | see [MQTT](mqtt.md) |
| OPC UA | [opcua_server.hpp](../include/rtos/net/opcua_server.hpp) | see [OPC UA](opcua.md) |
| BACnet/IP | [bacnet_ip.hpp](../include/rtos/net/bacnet_ip.hpp) | UDP 47808, BBMD, foreign device; see [BACnet](bacnet.md) |

**Address conflicts (RFC 5227):** every new address is probed with ARP before use and announced afterwards, including a static fallback address. If another station uses the address, the device defends it once; if the conflict repeats within 10 s, it gives the address up.

**ARP hardening:** see [Security](security.md#arp-hardening).

## Packet buffers

- `PacketPool<N>` holds all frames of all interfaces. It lives in the non-cacheable DMA region (`RTOS_DMA_BUFFER`).
- Every transmit buffer comes from `Stack::allocate()` with 76 bytes of headroom. Ethernet, IPv6 and TCP need 74 bytes (IPv4: 54). Each layer only moves the start of the data forward (`push_front`) and writes its header there.
- TCP passes data without copies inside the stack. `read()`/`write()` copy once at the application boundary, so the application never holds pool buffers (the budget below stays a static check) and parsers see a contiguous stream. Data that is only passed on can skip that copy: `peek()` shows the oldest received segment in its buffer and `consume(n)` releases it (valid until the next call into the stack; never hold it across `service()`), and `allocate()` + `send()` build a segment in place. Which one fits (an upload to the SD card, a parser, generated data), and why the copy exists: [Performance](performance.md#tcp-comfort-and-performance-interfaces).
- Throughput is bounded by the window (`tcp_rx_segments`/`tcp_tx_segments` x MSS per round trip) and the transmit ring must hold a whole window: [Performance](performance.md#ethernet-throughput).
- Budget: the RX ring keeps its buffers, a receive reserve is for receiving only, and every TCP connection must be able to send at least one segment. The examples check this with a `static_assert`.

## HTTPS and WebSocket

```cpp
const std::array<net::HttpResource, 2> resources{{
    {"/", "text/html; charset=utf-8", "br", as_span(index_html_br)},   // path, type, encoding, data
    {"/blob", "application/octet-stream", "", as_span(test_blob)},
}};
const Server::WebSocketHandler ws{context, &on_opened, &on_message, &on_closed};
net::HttpsServer<Stack, 6> server{stack, tls_context, resources, "/ws", ws, {.ws_ping_interval_ms = 20'000}};
net::NetRuntime runtime{stack, net::service<"https">(server)};
if (!runtime.start<"https">(443)) ...
```

- **Records:** one `write()` makes one TLS record (at most 4 KB). A WebSocket message, header and payload together, is always exactly one record.
- **Sessions:** browsers keep keep-alive connections open for minutes and open spare connections. A new connection that finds no free session evicts the keep-alive session that has been idle the longest. WebSockets and running responses are never evicted.
- **Timeouts:** a session without a complete request closes after 10 s; an unfinished handshake is aborted after 10 s. After close_notify and FIN the session is free at once; TCP gives up FIN_WAIT_2 after 15 s.
- **WebSocket keep-alive:** a client that sent nothing for `ws_ping_interval_ms` gets a ping; if nothing comes back within `ws_pong_timeout_ms`, it is closed.
- **Origin check:** WebSocket upgrades from foreign origins are rejected with 403.
- **Measurements:** `TlsServerContext::stats()` holds the cycles of the last handshake and a per-record cost model (fixed + per byte, least-squares fit).
- **Single-page apps:** a resource with the path `"*"` answers every GET path that no other resource matches, so the app's client routes (`/system`, `/power`, …) survive a reload. Exact paths always win, wherever they are listed.

### WebSocket messages from other threads

The server belongs to the network thread. Other threads, such as a control loop that publishes its state or a log mirror, post their messages into a [`WebSocketOutbox`](../include/rtos/net/websocket_outbox.hpp), which the network thread delivers:

```cpp
rtos::net::WebSocketOutbox<Server, 2048, Kernel::Lock> outbox{server};
outbox.set_wake([](void*) noexcept { kernel.notify(net_tcb, slot_wake, 1, rtos::NotifyAction::SetBits); }, nullptr);
net::NetRuntime runtime{stack, net::service<"https">(server), net::service<"ws-outbox">(outbox)};

outbox.broadcast(status);        // any thread or kernel-aware ISR, never waits
outbox.send(session, reply);
```

Posting copies the message into a byte ring under one short lock. When the ring is full, the message is refused and counted (`stats().dropped`). At delivery, a session whose transmit queue is full misses the message (`stats().undelivered`): status messages are superseded by the next ones anyway.

## SSH log terminal

[log_terminal.hpp](../include/rtos/net/log_terminal.hpp) is an SSH server whose sessions show the log journal ([Logging](logging.md)): first the records the journal still holds (the boot log), then every new line, coloured by level. Ctrl-C, Ctrl-D or `q` end a session.

```
ssh -i certs/ssh_client.key.pem log@fcu.local       # any user name; the key decides
```

```cpp
net::SshServerContext ssh;                                  // host key, authorized keys, own pool
ssh.init(ssh_memory, {.host_key_der = host_key, .authorized_keys = keys}, 2, {sizes, counts});
net::LogTerminal<Stack, Journal, 2> terminal{stack, ssh, journal};
net::NetRuntime runtime{stack, net::service<"ssh">(terminal)};
if (!runtime.start<"ssh">(22)) ...
```

- **Optional** (CMake option `RTOS_SSH`, default `ON`): a product without the log terminal sets `RTOS_SSH` to `OFF` before `add_subdirectory(rto5s)`. Then neither wolfSSH nor `ssh.cpp` is built, and wolfSSL goes without Ed25519 and SHA-512, which only SSH needs: about 70 KB less flash (wolfSSL's certificate and key code links Ed25519 whenever it is configured, used or not).
- **wolfSSH 1.6.0** ([ssh.hpp](../include/rtos/net/ssh.hpp), [ssh.cpp](../src/net/ssh.cpp)) on rto5s' wolfSSL, archive pinned and its signature checked ([cmake/wolfssh.cmake](../cmake/wolfssh.cmake)). The I/O goes through rto5s' TCP connections; memory comes from a static pool of its own, so a terminal never takes memory from HTTPS.
- **Login by public key only**: the OpenSSH `authorized_keys` lines given at init (`ssh-ed25519`, `ecdsa-sha2-nistp256`). wolfSSH checks the signature, rto5s checks that the key is one of the list. No passwords.
- **Host key**: ECDSA P-256. `tools/make_certs.py` creates `certs/ssh_host.key.der` and a test client key (`ssh_client.key.pem`, `ssh_client.pub`) for the examples and tests.
- **Fairness**: the key exchange (ECDH, ECDSA signature) is background work; a pass writes at most 8 lines per terminal and only while wolfSSH holds no unsent data, so a slow client never makes the device buffer more than one SSH packet.
- Packets and window are small (2 KB, 8 KB): the terminal carries log lines and keystrokes. OpenSSH 10 warns that the key exchange is not post-quantum (no ML-KEM yet).

## Fairness in one thread

All servers share the network thread. A web app download must not delay the answer of a Modbus or OPC UA server. Three mechanisms ensure this ([service.hpp](../include/rtos/net/service.hpp)):

| Mechanism | Effect |
|---|---|
| **Background steps** (`BackgroundSession`: `background()`, `step()`) | Expensive phases work in bounded units: one TLS handshake flight, one download record (`bulk_quantum_bytes`, default 2 KB). TCP events of such sessions are only noted. Each pass runs exactly one step, round robin over all servers and sessions. The stack reads new frames in between, so a request waits at most one step. |
| **Bulk admission** (`set_bulk()`, `tcp_bulk_connections`) | At most N downloads send at the same time, each with a full window (a partial window would hit the client's 200 ms delayed ACK). The packet pool therefore always keeps buffers for interactive replies, however many downloads run. |
| **Handshake limit** (`max_handshakes`) | At most two TLS handshakes at the same time. Each one holds several KB of the wolfSSL pool between its flights. |

For a monitoring page, the HTTPS, Modbus TCP, OPC UA and BACnet/IP servers count the same four things per interface ([activity.hpp](../include/rtos/net/activity.hpp): messages received and sent, errors, the last message and its sender, `activity()[interface]`); the TCP servers also list their clients (`each_client()`).

What the links do is available as a trace ([trace.hpp](../include/rtos/trace.hpp)): with a `Sink` set by `set_trace()`, the Modbus (TCP, RTU), OPC UA, BACnet/IP and HTTPS servers, the MQTT client and the EtherCAT and CANopen slaves report every finished operation as numbers (function, object, value, result). Cyclic traffic and secrets are never reported. The application keeps or shows them; without a sink, nothing is recorded.

The runtime measures the longest `service()` call and the longest background step per service (`set_cycle_counter`, `stats()`). Single crypto operations cannot be split: a TLS handshake flight (ECDHE and an ECDSA signature) and the OPC UA OpenSecureChannel (two RSA-2048 decryptions, one signature). Both run as background steps and are measured.

The host test [https_fairness_test.cpp](../tests/https_fairness_test.cpp) lets real wolfSSL clients download over simulated TCP peers and checks the **order on the wire**: a request that arrives in the same receive batch as download ACKs or ClientHellos is answered before the next download record or handshake flight goes out. Every fairness rule is backed by such a test. The Renode test measures the WebSocket, Modbus and OPC UA response times during five parallel downloads.

## Interfaces

Which interfaces a service serves is an `InterfaceSet` ([interface.hpp](../include/rtos/net/interface.hpp)). The default is always "all":

| Service | Call | Default |
|---|---|---|
| TCP server, HTTPS, Modbus TCP, OPC UA | `runtime.start<"https">(443, set)` | all |
| UDP socket | `stack.udp_bind(grant, port, handler, set)` | all |
| mDNS | `runtime.start<"mdns">(set, ...)` | all |
| DHCP client, DHCP server | constructor with *one* `InterfaceId` | per interface |

A port may be bound more than once if the sets do not overlap, e.g. two different servers on port 80, one per interface. A SYN on an interface without a matching listener is answered with RST. Replies leave through the interface that owns the local address (strong host model).

### A second interface: USB CDC-NCM

1. **Driver:** [`usb::CdcNcm`](../include/rtos/usb/cdc_ncm.hpp) is a USB function and a `NetDriver` ([driver.hpp](../include/rtos/net/driver.hpp)) at the same time. It takes its buffers from the same packet pool as Ethernet.
2. **Attach:** `const auto usb = stack.attach(ncm, {192.168.7.1/24, no gateway});` (`Cfg::interfaces`, default 2).
3. **Addresses for the PC:** `net::DhcpServer<Stack> dhcpd{stack, usb, {.first = 192.168.7.10, .count = 2}};`, listed as `net::service<"dhcpd">(dhcpd)` and started with `runtime.start<"dhcpd">()`. The server hands out no router, so the PC does not route its internet traffic through the device.
4. **Automatic:** mDNS answers on the new interface with its address, and HTTPS, Modbus TCP and OPC UA are reachable there too.

## Your own server

A TCP server is just a session class. [`TcpServer`](../include/rtos/net/tcp_server.hpp) handles accepting, evicting idle connections, deadlines and cleanup. [modbus_tcp_server.hpp](../include/rtos/net/modbus_tcp_server.hpp) is a compact model:

```cpp
struct MySession {                            // one connection
    bool open(Connection& c, std::uint32_t now) noexcept;              // accepted
    void pump(Connection& c, std::uint32_t now, bool event) noexcept;  // read, answer
    void closed() noexcept;                   // connection gone
    bool finished() const noexcept;           // FIN sent: slot free
    bool evictable() const noexcept;          // idle: may be evicted
    std::uint32_t deadline() const noexcept;  // next deadline (0: none)
};
rtos::net::TcpServer<Stack, MySession, 4> my{stack};
net::NetRuntime runtime{stack, net::service<"my">(my)};
if (!runtime.start<"my">(5000, net::InterfaceSet::of({eth}))) ...  // Ethernet only; without a set: all
```

Keep `pump()` short and bounded. Expensive work becomes a background step (`BackgroundSession`), and large responses use `set_bulk()`. UDP services are services too ([dhcp.hpp](../include/rtos/net/dhcp.hpp), [mdns.hpp](../include/rtos/net/mdns.hpp)). They declare their socket and pass the grant on:

```cpp
struct Echo {
    using NetParts = net::NetPartList<net::UdpSocketSlot>;             // one UDP socket
    [[nodiscard]] bool start(net::NetGrant<Echo> grant) noexcept {
        return stack.udp_bind(grant.part(net::UdpSocketSlot{}), 7, on_datagram);
    }
    void service() noexcept;
    std::uint32_t next_deadline() const noexcept;
};
```
 [tcp_server_test.cpp](../tests/tcp_server_test.cpp) shows how to test a server on the host.

## Ethernet driver (STM32H5)

[ethernet.hpp](../port/stm32h563/include/rtos/port/stm32h5/ethernet.hpp) drives the EQoS MAC with RMII: DMA descriptor rings in the non-cacheable region, receive buffers taken directly from the packet pool (zero copy), MDIO for the PHY link (`poll_link()`), and an interrupt that wakes the network thread.

A chip without a MAC gets Ethernet from a [W5500 on SPI](w5500.md): the same driver interface, the same stack.

## Tests

Every level of the [test overview](test-overview.md) checks the network stack; the protocols above it
(Modbus, MQTT, OPC UA, BACnet) have their own sections. Counts: host test cases, as of 13.12.2026.

| Level | Test | What it checks |
|---|---|---|
| Host | [net_test.cpp](../tests/net_test.cpp) (64) | checksums (RFC 1071), ARP (spoofing defence, RFC 5227 probing, conflicts and their defence), malformed IPv4, UDP and TCP headers, routing and several interfaces, TCP server and client over simulated links: handshake and MSS, retransmission with backoff (and frames still held by the TX DMA), out-of-order segments, sequence number wrap, RFC 5961 challenge ACKs, zero-window probes, SYN flood, TIME_WAIT reuse, FIN after unread data; after every test all packet buffers must be back in the pool ([net_fixture.hpp](../tests/net_fixture.hpp)); cases after the lwIP, NetX Duo and FreeRTOS-Plus-TCP test suites |
| Host | [dhcp_dns_test.cpp](../tests/dhcp_dns_test.cpp) (24), [dhcp_server_test.cpp](../tests/dhcp_server_test.cpp) (7), [net_services_test.cpp](../tests/net_services_test.cpp) (18) | DHCP client (lease, retransmission, ARP check and DECLINE, T1/T2, truncated options, INIT-REBOOT), DHCP server for point-to-point links, DNS (CNAME, negative cache, spoofed replies, random ID and port, RFC 5452), DNS name compression and pointer loops, mDNS (probing, simultaneous probes, renaming, legacy unicast and QU questions), SNTP (delay compensation, wrong originate) |
| Host | [tls_test.cpp](../tests/tls_test.cpp) (12), [http_ws_test.cpp](../tests/http_ws_test.cpp) (18), [websocket_outbox_test.cpp](../tests/websocket_outbox_test.cpp) (5), [tcp_server_test.cpp](../tests/tcp_server_test.cpp) (5) | TLS 1.3 with a real wolfSSL client (chain and host name, pool high-water marks, records, KeyUpdate, close_notify, tampered records), HTTP parser (pipelining, request smuggling, oversized requests, Accept-Encoding), WebSocket (the RFC 6455 examples, fragmentation with interleaved ping, UTF-8, close frames, reserved opcodes, the length wrap), messages from other threads, the TCP server's session eviction |
| Host | [https_fairness_test.cpp](../tests/https_fairness_test.cpp) (18) | the order on the wire under load: a request is answered before the next download record or handshake flight; handshake limit, bulk admission, eviction of silent connections |
| Host | [ssh_test.cpp](../tests/ssh_test.cpp) (5) | the SSH log terminal: `authorized_keys` lines, a session with an authorized key, a refused key, output held while the transport is full |
| Fuzzing | [fuzz_test.cpp](../tests/fuzz_test.cpp) (host, fixed seed); AFL++ `http`, `websocket`, `dns`, `dhcp` ([fuzzing](fuzzing.md)) | the receive path with all services, the parsers; AFL++ found the WebSocket length wrap |
| Emulator | `net_renode` ([net_test.py](../emulation/net_test.py)), `fcu_net` on the H563 and on the FCU revision 3 in Renode over a TAP adapter | DHCP and renewal, DNS, ping (1472 bytes), mDNS, SNTP, TLS (RFC 5280 strict), the web app byte for byte, WebSocket, eviction, five parallel downloads with fairness, the wolfSSL pool ([Testing](testing.md#network-test-renode-over-tap)) |
| Conformance (board) | tlsfuzzer, testssl.sh, Autobahn\|Testsuite, ssh-audit ([conformance](conformance.md)) | TLS 1.3 (14 of 57 scripts fully green, the rest are features not offered by design or alerts missing in wolfSSL), TLS configuration grade A+ (96), WebSocket 240 of 247 cases (the 7 others: 64 KB messages, refused with 1009 by design), SSH algorithms |
| Hardware | `tools/hwtest`, part `net` ([hwtest](hwtest.md)) | the Renode checks against the real board over real Ethernet with its own clients on .NET's `SslStream` (Windows' TLS stack), the OPC Foundation's .NET stack and SSH.NET: 83 of 83 checks passed on 13.12.2026, including the latencies under load (WebSocket echo median 1.3 ms, maximum 8.1 ms during five downloads) and the network thread's stack (13016 of 20480 bytes) |

Findings of these tests that were fixed (each with a regression test): a failed TLS handshake ended
with RST, which discards the alert on Windows; wolfSSL closed silently on several record errors;
TIME_WAIT filled the connection table; data after our FIN could hold up the peer's FIN; the WebSocket
decoder had no UTF-8 check and accepted reserved opcodes; a WebSocket length near 2^64 wrapped the
size check (AFL++); silent TLS clients kept the web UI away ("slowloris", found by the FCU firmware's black-box test).
