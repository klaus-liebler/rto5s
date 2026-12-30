# IPv6 - plan and state

State (14.12.2026): phases 1 to 5 are done. `IpAddress` runs through TCP, UDP and the services;
`include/rtos/net/ipv6.hpp` (`Cfg::ipv6`) has the IPv6 header with its extension headers,
ICMPv6, Neighbor Discovery, link-local addresses with RFC 7217 identifiers and DAD, router
discovery, SLAAC with lifetimes and the two-hour rule, RDNSS, static addresses and routers, and
the MLDv2 listener (with MLDv1 compatibility), a destination cache with Path MTU (RFC 8201) and
Redirects, source fragmentation and reassembly. Phase 5: the DNS resolver asks for AAAA and A
(`DnsFamily`), SNTP and MQTT take IPv6 servers, mDNS answers A and AAAA over both families
(ff02::fb), and the stateless DHCPv6 client (`dhcpv6.hpp`) fetches DNS and SNTP servers when an RA
sets O. `fcu_net` runs dual stack: +20.7 KB flash and
+2.2 KB RAM for two interfaces (H563 build, `arm-none-eabi-size`). `emulation/net_test.py` has
the PC ping the firmware in Renode over its link-local address and fetch its web page over
HTTPS/TCP/IPv6. Host tests: `tests/ipv6_test.cpp`.

Phase 6 (conformance tooling), state 14.12.2026:
- AFL++ harness `tests/fuzz/ipv6.cpp` with 14 seeds; `fuzz_replay_ipv6` passes under ASan.
- scapy suite `emulation/conformance/ipv6/core.py`: 28 cases of the Core test specification
  (Host) by RFC section. All pass against `fcu_net` of the FCU revision 3 in Renode over TAP and
  against `apps/net_tap` (the stack on a Linux TAP device, ASan) in the `rto5s-fuzz` container.
- Robustness, `emulation/conformance/ipv6/run_tap.sh robust`: ipv6toolkit (NS/NA/RA floods from
  2000 random sources, fragment floods, the reassembly policy probe, SYN and Packet Too Big
  floods) and THC-IPv6 (router, neighbor, MLD and redirect floods, `fuzz_ip6`, DAD denial,
  `implementation6`). After each the target must still answer and ASan must stay quiet.
  Three findings, each fixed with a regression test: a lone first fragment held the only
  reassembly slot for 60 s (the oldest datagram now gives way); a Hop-by-Hop header behind a
  Fragment header was taken for a first one after reassembly; and during a SYN flood from
  random sources the neighbor cache always evicted the same entry, so a real peer's pending
  resolution was lost and it got no answer until the flood's retransmissions ended (now the
  oldest unconfirmed entry goes, routers' entries last).
- AFL++ campaign on the IPv6 input path: 30 min, 4 instances, 27 million executions, no crash
  or hang.
- TAHI v6eval is not run (decision Klaus, 14.12.2026): it supports only FreeBSD/i386, Self_Test
  5.0.9 needs v6eval 3.3.5, and the only Linux backport (3.3.3) does not build with a current
  compiler. Worth it only for an IPv6 Ready Logo application.

`implementation6` reports "FAILED" for every case without an echo reply; for most that is
right (bad lengths and checksums, AH/ESP, routing type 0, Node Information). By design not
answered: datagrams that reassemble to more than 1482 bytes of fragmentable part (one packet
buffer; RFC 8200 5 asks for 1500 bytes including the IPv6 header, which fits).

Running the TAP suites (Docker Desktop, image from `tools/fuzz/Dockerfile`):

    docker run --rm --cap-add NET_ADMIN --device /dev/net/tun -v <rto5s>:/src -w /src rto5s-fuzz emulation/conformance/ipv6/run_tap.sh all

Running the scapy suite against the firmware in Renode (Python with scapy; on Windows Npcap,
as administrator):

    python emulation/net_test.py --browser build/arm-h743/apps/stm32h743/net/fcu_net.elf C:/opt/renode/renode.exe --resc fcu_rev3-net.resc --mcu STM32H743 --mhz 400
    python emulation/conformance/ipv6/core.py --iface rtoos-tap --tcp-port 443 --each [--slow]

The suite plays two hosts and a router with link-local addresses of its own and answers the
target's neighbor solicitations itself; what the target keeps from a run (path MTU, prefix,
redirect) is per run, so it can run again against the same target. Renode 1.17's TAP bridge
dies on a short UDP datagram to port 7 or 9 (PacketDotNet parses it as Wake-on-LAN), so no case
sends one.

Deviations from the plan, open points:
- `Stack::headroom` is 76, not 80: Ethernet + IPv6 + TCP = 74, and 76 + MSS 1460 fills a
  1536-byte buffer exactly.
- Redirect and Path MTU moved to phase 4: both need a destination cache, and Path MTU needs
  source fragmentation (TCP retransmits segments built for the old MSS).
- Router Advertisements create the router's neighbor entry from their source link-layer
  option also in the hardened mode: that is how a host learns its routers. Against rogue RAs
  only RA Guard in the switch helps (RFC 6105).
- After a link-down only the static configuration stays: routers, prefixes and DNS servers
  learned from RAs are forgotten (another network may be behind the link).
- UDP over IPv6 to a closed port is answered with Port Unreachable; IPv4 still is not.
- Reassembly uses one packet buffer per slot (`Cfg::ipv6_reassembly`, default 1) instead of a
  3 KB block: datagrams up to 1482 bytes of fragmentable part, which is what the IPv6 minimum
  MTU and the Ethernet MTU need; larger ones are dropped. A fragment that is not the first is
  never taken for an ICMPv6 error (its bytes are no ICMPv6 header).
- Path MTU: a Packet Too Big lowers the MTU of the destination (not below 1280, never raised by a
  Packet Too Big), TCP lowers the MSS of its connections to that peer, and after 10 minutes the
  link MTU is tried again (RFC 8201 5.3). Segments already built for the old MSS go out in
  fragments.
- The RFC 7217 secret falls back to the MAC; the boards should set one from their unique ID
  (`stack.ipv6().set_secret()`).

## Goals

- Dual stack, selectable per build: `Cfg::ipv4`, `Cfg::ipv6` (`if constexpr`; an IPv4-only
  build such as the F103's pays nothing in code, IPv6-only becomes possible).
- Heap-free with fixed tables (sizes in the stack `Cfg`), zero copy as today, one network thread.
- Conformance to the IPv6 Ready Logo Phase-2 **Core Protocols, Host** profile as the target: the
  test specification of the IPv6 Forum / UNH-IOL / TAHI (sections 1 RFC 8200, 2 RFC 4861,
  3 RFC 4862, 4 RFC 8201, 5 RFC 4443) is the checklist for features and tests.
- Hardened defaults where the RFCs allow a choice (as with ARP), each with a `Cfg` switch.

## Design

### Addresses (`address.hpp`)

- `Ipv6Address`: 16 bytes, network order; scope (link-local, unique-local, global, multicast
  and its scope), solicited-node group, multicast MAC (33:33 + low 32 bits, RFC 2464).
- `IpAddress`: one 16-byte value for both families, IPv4 as IPv4-mapped (`::ffff:a.b.c.d`,
  RFC 4291 2.5.5.2). No variant, no family tag to keep in sync; `is_v4()` / `v4()` / `v6()`.
  TCP connections, `UdpDatagram`, listeners, DNS results and the services carry `IpAddress`.
- Text: `parse_ipv6` (RFC 4291 2.2, incl. embedded IPv4, zone index `%n` = InterfaceId) and
  `format` in the RFC 5952 canonical form; `constexpr`, host tests with the RFC 5952 examples.
- Per interface (`Cfg::ipv6_addresses`, default 4): link-local + SLAAC/static/DHCPv6 addresses,
  each with state (tentative, preferred, deprecated), lifetimes and prefix length.

### IPv6 layer (`stack.hpp`, new `ipv6.hpp` / `ndp.hpp` / `mld.hpp` for the parts)

- Input: version, payload length, hop limit; extension header chain (Hop-by-Hop with Router
  Alert and PadN/Pad1, Destination Options, Routing type 0 refused (RFC 5095), Fragment);
  unknown option types act on their two high bits (RFC 8200 4.2), unknown next header ->
  ICMPv6 Parameter Problem. Atomic fragments (RFC 6946) are accepted.
- Reassembly: `Cfg::ipv6_reassembly` slots (default 1) of fixed size (e.g. 3 KB, from the
  block pool, not the packet pool); overlapping fragments drop the whole datagram (RFC 5722),
  60 s timeout with Time Exceeded. The logo requires reassembly; IPv4 stays without.
- Output: 40-byte header, flow label 0 or a hash of the 5-tuple (RFC 6437), source address
  selection (RFC 6724, reduced to: same scope, preferred over deprecated, longest prefix).
  `Stack::headroom` grows from 64 to 76 (14 + 40 + 20, aligned); TCP MSS 1440 over IPv6.
- ICMPv6 (RFC 4443): echo, Destination Unreachable, Packet Too Big, Time Exceeded, Parameter
  Problem; token-bucket rate limit for errors; never an error for an error or a multicast
  (except Packet Too Big / Parameter Problem code 2).
- Path MTU (RFC 8201): `Cfg::pmtu_entries` destinations, minimum 1280, aged after 10 min.

### Neighbor Discovery (RFC 4861) and SLAAC (RFC 4862)

- Neighbor cache per interface (`Cfg::neighbor_entries`, default 8) with the states INCOMPLETE,
  REACHABLE, STALE, DELAY, PROBE, one parked packet per entry (like ARP today), reachable
  time from the RA with the random factor, NUD confirmed by TCP progress.
- Router discovery: Router Solicitation at link-up (with delay and retries), default router
  list (`Cfg::default_routers`, 2), prefix list (`Cfg::prefixes`, 4), on-link determination,
  Redirect, MTU option, RDNSS/DNSSL (RFC 8106) for the DNS resolver.
- Addresses: link-local at link-up, DAD for every address (RFC 4862 5.4, Optimistic DAD not
  implemented), SLAAC from Prefix Information with `A` flag, the 2-hour rule for valid
  lifetimes. Interface identifiers: stable and opaque (RFC 7217, RFC 8064) from a per-device
  secret (the board's unique ID) instead of EUI-64; temporary addresses (RFC 8981) are not
  needed by a server and are left out.
- Events: `address_changed` gets the IPv6 address set; DAD failure -> `address_conflict`.
- Hardening (decision, see below): solicited Neighbor Advertisements are always learned; NS and
  unsolicited NA may create/update STALE entries only with `Cfg::nd_trust_unsolicited`.

### MLD (RFC 3810, MLDv2 listener; MLDv1 compatibility mode RFC 3810 8)

- Reports for the solicited-node groups of every address, all-nodes is implicit, plus the
  joined groups (mDNS `ff02::fb`). Unsolicited reports at join, answers to queries with the
  random delay. Needed so that MLD-snooping switches forward NS to us.
- Drivers: the STM32 Ethernet passes all multicast (`MACPFR.PM`), USB CDC-NCM carries
  everything; the ESP32-S3 Wi-Fi station must pass 33:33:xx (to check when it is attached).

### Transport and services

- UDP: checksum mandatory over IPv6 (zero checksum dropped), pseudo header RFC 8200 8.1.
  `udp_bind` unchanged; `udp_send` takes an `IpAddress`.
- TCP: connections and the listeners are family-independent (a listener accepts both);
  pseudo header, MSS per family; ISN (RFC 6528) over the full addresses.
- `TcpServer`, HTTPS, WebSocket, SSH, Modbus TCP, OPC UA: listen dual stack without change of
  their code beyond the address type; logs and UI print RFC 5952 text.
- DNS resolver: AAAA queries, server addresses from RDNSS/DHCPv6, RFC 6724 order of results.
- mDNS: `ff02::fb`, AAAA records for the host name, answers over the family they came in on.
- SNTP and the MQTT client: server as `IpAddress` or name.
- DHCPv6 (RFC 8415): phase 1 stateless (Information-Request, when the RA sets `O`); stateful
  IA_NA (`M` flag) later and only if a network needs it. The DHCPv4 server stays IPv4.
- BACnet/IP stays IPv4; BACnet/IPv6 (Annex U, its own BVLC) is a separate project.

### TLS certificates (decision, see below)

Decided (Klaus, 14.12.2026): a new CA generation. `rtoosCA2` (`tools/make_ca.py`, CN "rto5s FCU
development CA G2") permits `fd00::/8` (unique local) and `fe80::/10` (link-local) next to
`.local` and the private IPv4 nets; `CMakePresets.json` uses it. `make_certs.py --ip6` (CMake:
`rtos_certificates(... IP6 <address>...)`) puts IPv6 addresses into the HTTPS certificate. The PCs
need rtoosCA2 as a new trust anchor. Access by name (`fcu.local` over IPv6) needs no IPv6 SAN.

## Tests

Host tests (GoogleTest, `tests/ipv6_test.cpp`, `net_fixture.hpp` with the MockDriver), named
after the section of the IPv6 Ready Core test specification they cover:

- address parsing/formatting (RFC 5952 examples), scopes, solicited-node, multicast MAC;
- header and extension header processing incl. every Parameter Problem case, Hop limit 0/1;
- fragments: in-order, reverse, overlapping, timeout, too many, atomic fragment;
- ICMPv6 errors and rate limit, echo with maximal payload, no error for errors/multicast;
- NDP: every neighbor cache transition of RFC 4861 Appendix C, router/prefix lists, lifetimes,
  Redirect, RA option validation (hop limit 255, link-local source, ICMP code 0);
- SLAAC + DAD incl. collisions, the 2-hour rule, RFC 7217 stability;
- MLDv2 reports and query handling (general and per group), leaving a group, MLDv1 fallback;
- the stack polled only at `next_deadline()`: DAD, solicitations, reports and lifetimes on time.
  A lifetime counts from the arrival of its frame, also when the thread slept for minutes before;
- TCP/UDP over IPv6, dual-stack listener, PMTU;
- AFL++ harness `tests/fuzz/ipv6.cpp` (Linux preset) for the input path.

External, independent of our own reading of the RFCs:

| Suite | What | How it reaches the stack |
|---|---|---|
| TAHI v6eval + Core scripts (IPv6 Ready Logo Phase-2 Core, ~450 tests) | the logo's conformance tests | not run (FreeBSD only, see above); for a logo application |
| own scapy suite `emulation/conformance/ipv6/` | the Core test spec's cases we can script, runs without TAHI's FreeBSD-era setup | same TAP target, and `net_renode` targets in Renode over TAP |
| SI6 ipv6toolkit (ns6, na6, ra6, frag6, flow6, tcp6) | robustness: floods, fragment attacks, RA floods (fixed tables must degrade cleanly) | TAP target |
| THC-IPv6 (`dos-new-ip6`, `fake_router6`, `flood_router26`) | DAD-DoS, rogue RAs | TAP target |
| Linux/Windows peers | interop: ping -6, curl -6, ssh -6, OPC UA client over IPv6 | Renode over TAP, real FCU |

The IPv6 Ready Logo itself is an application at an accredited lab (UNH-IOL, BII); the TAHI
tool lets us run the same tests before that.

## Phases and estimate

Rough sizes (code without tests, from comparable parts of `stack.hpp`/`dhcp.hpp`):

| Phase | Content | Size |
|---|---|---|
| 1 | `Ipv6Address`/`IpAddress`, parse/format, checksum; `IpAddress` through TCP, UDP and all services (IPv4 behaviour unchanged) | ~800 lines (done) |
| 2 | IPv6 input/output, extension headers, ICMPv6, neighbor cache, link-local + DAD, MLDv2, static IPv6 config, headroom 76; ping and TCP over link-local | ~1500 lines (done) |
| 3 | Router discovery, prefixes, SLAAC (RFC 7217), lifetimes, RDNSS | ~500 lines (done) |
| 4 | Destination cache, Path MTU (RFC 8201) with source fragmentation, fragment reassembly, Redirect | ~600 lines (done) |
| 5 | DNS AAAA, mDNS v6, SNTP/MQTT over v6, stateless DHCPv6 | ~600 lines (done) |
| 6 | Linux TAP target, scapy suite, ipv6toolkit/THC robustness, AFL harness, Renode test (TAHI dropped) | ~1500 lines of tests and tooling (done) |

RAM per interface with the defaults: ~1 KB (addresses, neighbor cache, routers, prefixes, MLD
state); TCP connections grow by 24 bytes each (two 16-byte addresses instead of 4-byte ones).
Flash on Cortex-M: estimated +15-20 KB for phases 2-5 (to be measured, `size` of `fcu_net`).

## Decisions (Klaus, 14.12.2026)

1. NDP learning like ARP: only solicited NAs create entries by default
   (`Cfg::nd_trust_unsolicited` false); the conformance build sets it to `true`.
2. Certificates: a new CA generation `rtoosCA2` with `fd00::/8` and `fe80::/10` (see above).
3. DHCPv6: SLAAC and stateless DHCPv6; stateful (IA_NA) only if a target network needs it.
