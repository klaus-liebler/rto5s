#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""IPv6 core conformance checks with scapy (docs/ipv6.md, phase 6).

  python emulation/conformance/ipv6/core.py --iface <interface> [--mac 02:00:00:00:00:02] [--slow]

The cases of the IPv6 Ready Phase-2 Core test specification (Host) that a script can drive
without TAHI, each named after its RFC section. The target is an rto5s stack on the other end
of <interface>: apps/net_tap on a Linux TAP device (in the rto5s-fuzz container), or the
firmware in Renode over its TAP adapter. The script plays two hosts of its own (TN1, TN2) and a
router (TR1) with made-up MAC and link-local addresses and answers the target's neighbor
solicitations for them itself, so the host's own IPv6 stack takes no part.

--slow adds the cases that wait for protocol timers (fragment reassembly timeout: 60 s).
Exit code: the number of failed checks.
"""
from __future__ import annotations

import argparse
import random
import socket
import sys
import threading
import time

from scapy.all import (  # type: ignore[import-untyped]
    AsyncSniffer, Ether, IPv6, ICMPv6EchoReply, ICMPv6EchoRequest, ICMPv6MLQuery2, ICMPv6MLReport2,
    ICMPv6ND_NA, ICMPv6ND_NS, ICMPv6ND_RA, ICMPv6ND_Redirect, ICMPv6NDOptDstLLAddr, ICMPv6NDOptMTU,
    ICMPv6NDOptPrefixInfo, ICMPv6NDOptSrcLLAddr, ICMPv6PacketTooBig, ICMPv6ParamProblem,
    ICMPv6TimeExceeded, ICMPv6DestUnreach, IPv6ExtHdrDestOpt, IPv6ExtHdrFragment, IPv6ExtHdrHopByHop,
    IPv6ExtHdrRouting, HBHOptUnknown, RouterAlert, TCP, UDP, conf, get_if_hwaddr, in6_getnsma, raw, sendp,
)

TN1 = ("fe80::200:ff:fe00:101", "02:00:00:00:01:01")
TN2 = ("fe80::200:ff:fe00:102", "02:00:00:00:01:02")
TR1 = ("fe80::200:ff:fe00:1fe", "02:00:00:00:01:fe")
# What the target keeps from a run (path MTU 10 min, prefix, redirect) is per run: a prefix, an
# off-link destination, a host for Packet Too Big and fragment identifications of its own.
RUN = random.randrange(1, 0xFFFF)
PREFIX = f"2001:db8:{RUN:x}::"
OFFLINK = f"2001:db8:{RUN:x}:1::1"
TN3 = (f"fe80::200:ff:fe01:{RUN:x}", f"02:00:00:01:{RUN >> 8:02x}:{RUN & 0xFF:02x}")

failures = 0
alive = None  # --each: a function that checks the target still answers


def check(name: str, ok: bool, detail: str = "") -> None:
    global failures
    print(f"[{'PASS' if ok else 'FAIL'}] {name}" + (f" - {detail}" if detail else ""), flush=True)
    failures += 0 if ok else 1
    if alive is not None and not alive():
        print("[FAIL] the target no longer answers an echo request", flush=True)
        sys.exit(failures + 1)


class Link:
    """The test link: sends frames, collects what the target sends, answers NS for our hosts."""

    def __init__(self, iface: str, target_mac: str | None) -> None:
        self.iface = iface
        self.target_mac = target_mac  # None: whoever answers first (not the host, not our hosts)
        self.hosts = {TN1[0]: TN1[1], TN2[0]: TN2[1], TN3[0]: TN3[1], TR1[0]: TR1[1]}
        others = {get_if_hwaddr(iface).lower(), *self.hosts.values()}
        self.frames: list[Ether] = []
        self.lock = threading.Lock()
        self.sniffer = AsyncSniffer(
            iface=iface, store=False, prn=self._seen,
            lfilter=lambda p: Ether in p and IPv6 in p and (
                p[Ether].src == self.target_mac if self.target_mac else p[Ether].src.lower() not in others))
        self.sniffer.start()
        time.sleep(1)

    def _seen(self, p: Ether) -> None:
        if ICMPv6ND_NS in p and p[ICMPv6ND_NS].tgt in self.hosts:
            tgt = p[ICMPv6ND_NS].tgt
            src = p[IPv6].src if p[IPv6].src != "::" else "ff02::1"
            self.send(IPv6(src=tgt, dst=src, hlim=255)
                      / ICMPv6ND_NA(tgt=tgt, S=p[IPv6].src != "::", O=1, R=tgt == TR1[0])
                      / ICMPv6NDOptDstLLAddr(lladdr=self.hosts[tgt]), src_mac=self.hosts[tgt])
            return
        with self.lock:
            self.frames.append(p)

    def send(self, packet: IPv6, src_mac: str | None = None) -> None:
        """`packet` from the MAC of its source host (TN1 for others), to the multicast MAC of a
        multicast destination, else to the target."""
        dst = packet[IPv6].dst
        mac = mac_multicast(dst) if dst.lower().startswith("ff") else (self.target_mac or "ff:ff:ff:ff:ff:ff")
        if src_mac is None:
            src_mac = self.hosts.get(packet[IPv6].src, TN1[1])
        sendp(Ether(src=src_mac, dst=mac) / packet, iface=self.iface, verbose=False)

    def clear(self) -> None:
        with self.lock:
            self.frames.clear()

    def wait(self, match, timeout: float = 3.0) -> Ether | None:
        """The first frame (since clear()) for which match(frame) is true."""
        end = time.time() + timeout
        while time.time() < end:
            with self.lock:
                for p in self.frames:
                    if match(p):
                        return p
            time.sleep(0.05)
        return None

    def silent(self, match, timeout: float = 2.0) -> bool:
        return self.wait(match, timeout) is None


def mac_multicast(address: str) -> str:
    """The Ethernet address of an IPv6 multicast group (RFC 2464 7)."""
    b = socket.inet_pton(socket.AF_INET6, address)
    return "33:33:" + ":".join(f"{x:02x}" for x in b[12:])


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--iface", required=True)
    ap.add_argument("--mac", help="the target's MAC (default: the one that answers an echo to ff02::1)")
    ap.add_argument("--slow", action="store_true", help="also the cases that wait for protocol timers")
    ap.add_argument("--each", action="store_true", help="check after every case that the target still answers")
    ap.add_argument("--ping", action="store_true", help="only check that the target answers an echo (exit 0/1)")
    ap.add_argument("--tcp-port", type=int, default=7, help="a listening TCP port of the target (firmware: 443)")
    args = ap.parse_args()
    conf.verb = 0
    link = Link(args.iface, args.mac)

    # The target's link-local address: it answers an echo to all nodes from it (RFC 4443 4.2).
    link.clear()
    link.send(IPv6(src=TN1[0], dst="ff02::1") / ICMPv6EchoRequest(id=1, seq=1))
    p = link.wait(lambda p: ICMPv6EchoReply in p, 10)
    if args.ping:
        link.sniffer.stop()
        return 0 if p is not None else 1
    check("echo to ff02::1 answered from the link-local address (RFC 4443 4.2)", p is not None)
    if p is None:
        return failures
    nut = p[IPv6].src
    link.target_mac = args.mac = p[Ether].src
    print(f"    target {nut} at {args.mac}")

    def echo(src=TN1[0], dst=None, size=8, **kw) -> IPv6:
        return IPv6(src=src, dst=dst or nut, **kw) / ICMPv6EchoRequest(id=7, seq=1, data=b"x" * size)

    def reply(p) -> bool:
        return ICMPv6EchoReply in p and p[ICMPv6EchoReply].id == 7

    def answers() -> bool:
        link.clear()
        link.send(IPv6(src=TN2[0], dst=nut) / ICMPv6EchoRequest(id=99, seq=1))
        return link.wait(lambda p: ICMPv6EchoReply in p and p[ICMPv6EchoReply].id == 99, 5) is not None

    global alive
    if args.each:
        alive = answers

    def param_problem(code: int, pointer: int):
        return lambda p: ICMPv6ParamProblem in p and p[ICMPv6ParamProblem].code == code and \
            p[ICMPv6ParamProblem].ptr == pointer

    # ---- RFC 4861: neighbor discovery ---------------------------------------------------------
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nsma(nut), hlim=255)
              / ICMPv6ND_NS(tgt=nut) / ICMPv6NDOptSrcLLAddr(lladdr=TN1[1]))
    p = link.wait(lambda p: ICMPv6ND_NA in p and p[ICMPv6ND_NA].tgt == nut)
    check("NS -> solicited NA with the target link-layer address (RFC 4861 7.2.4)",
          p is not None and p[ICMPv6ND_NA].S == 1 and p[IPv6].hlim == 255 and ICMPv6NDOptDstLLAddr in p
          and p[ICMPv6NDOptDstLLAddr].lladdr == args.mac)
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nsma(nut), hlim=64) / ICMPv6ND_NS(tgt=nut)
              / ICMPv6NDOptSrcLLAddr(lladdr=TN1[1]))
    check("NS with hop limit 64 is ignored (RFC 4861 7.1.1)", link.silent(lambda p: ICMPv6ND_NA in p))
    link.clear()
    link.send(IPv6(src="::", dst=nsma(nut), hlim=255) / ICMPv6ND_NS(tgt=nut), src_mac=TN2[1])
    p = link.wait(lambda p: ICMPv6ND_NA in p and p[ICMPv6ND_NA].tgt == nut)
    check("DAD probe for our address -> NA to all nodes (RFC 4862 5.4.3)",
          p is not None and p[IPv6].dst == "ff02::1" and p[ICMPv6ND_NA].S == 0)

    link.clear()
    link.send(echo())
    p = link.wait(reply)
    check("echo request -> reply, the peer resolved by NS (RFC 4443 4.2)", p is not None and p[Ether].dst == TN1[1])

    # ---- RFC 8200 4: extension headers ----------------------------------------------------------
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nut, nh=253) / raw(b"\x00" * 8))
    check("unknown next header -> Parameter Problem code 1, pointer 6 (RFC 8200 4)",
          link.wait(param_problem(1, 6)) is not None)
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nut) / IPv6ExtHdrDestOpt(options=[HBHOptUnknown(otype=0x9E, optdata=b"\x00" * 4)])
              / ICMPv6EchoRequest(id=7))
    check("option type 10xxxxxx -> Parameter Problem code 2 (RFC 8200 4.2)",
          link.wait(param_problem(2, 42)) is not None)
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nut) / IPv6ExtHdrDestOpt(options=[HBHOptUnknown(otype=0x1E, optdata=b"\x00" * 4)])
              / ICMPv6EchoRequest(id=7))
    check("option type 00xxxxxx is skipped (RFC 8200 4.2)", link.wait(reply) is not None)
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nut) / IPv6ExtHdrDestOpt() / IPv6ExtHdrHopByHop() / ICMPv6EchoRequest(id=7))
    check("Hop-by-Hop header not first -> Parameter Problem code 1 (RFC 8200 4.3)",
          link.wait(param_problem(1, 40)) is not None)
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nut) / IPv6ExtHdrRouting(type=0, segleft=1, addresses=[TN2[0]])
              / ICMPv6EchoRequest(id=7))
    check("routing type 0 with segments left -> Parameter Problem code 0, pointer 42 (RFC 5095)",
          link.wait(param_problem(0, 42)) is not None)
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nut) / IPv6ExtHdrRouting(type=0, segleft=0, addresses=[TN2[0]])
              / ICMPv6EchoRequest(id=7))
    check("routing header with segments left 0 is skipped (RFC 8200 4.4)", link.wait(reply) is not None)

    # ---- RFC 4443 2.4: no error about errors or to multicast ---------------------------------------
    link.clear()
    link.send(IPv6(src=TN1[0], dst="ff02::1", nh=253) / raw(b"\x00" * 8))
    check("no Parameter Problem for a multicast destination (RFC 4443 2.4 e.3)",
          link.silent(lambda p: ICMPv6ParamProblem in p))
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nut) / IPv6ExtHdrDestOpt(options=[HBHOptUnknown(otype=0x9E, optdata=b"\x00" * 4)])
              / ICMPv6DestUnreach())
    check("no error about an ICMPv6 error message (RFC 4443 2.4 e.1)",
          link.silent(lambda p: ICMPv6ParamProblem in p))

    # ---- RFC 8200 4.5, RFC 5722: fragments ------------------------------------------------------
    whole = IPv6(src=TN1[0], dst=nut) / ICMPv6EchoRequest(id=7, seq=2, data=b"f" * 1000)
    frags = fragment(whole, 512, RUN << 8 | 1)
    link.clear()
    for f in reversed(frags):
        link.send(f)
    p = link.wait(reply)
    check("fragments in reverse order are reassembled (RFC 8200 4.5)",
          p is not None and len(p[ICMPv6EchoReply].data) == 1000)
    link.clear()
    frags = fragment(whole, 512, RUN << 8 | 2)
    overlap = IPv6(src=TN1[0], dst=nut) / IPv6ExtHdrFragment(nh=58, offset=32, m=1, id=RUN << 8 | 2) / raw(b"o" * 512)
    link.send(frags[0])
    link.send(overlap)
    link.send(frags[1])
    check("overlapping fragments discard the datagram (RFC 5722)", link.silent(reply))
    link.send(frags[0])  # completes the datagram the last fragment began: frees the reassembly slot
    link.wait(reply)
    link.clear()
    # (an echo request's first bytes: an upper layer that is no ICMPv6 error, RFC 4443 2.4 e.1)
    link.send(IPv6(src=TN1[0], dst=nut) / IPv6ExtHdrFragment(nh=58, offset=0, m=1, id=RUN << 8 | 3)
              / raw(bytes([128, 0, 0, 0]) + b"x" * 8))
    check("a non-final fragment not a multiple of 8 -> Parameter Problem code 0, pointer 4 (RFC 8200 4.5)",
          link.wait(param_problem(0, 4)) is not None)
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nut) / IPv6ExtHdrFragment(nh=58, offset=0, m=0, id=RUN << 8 | 4)
              / ICMPv6EchoRequest(id=7))
    check("an atomic fragment is a whole datagram (RFC 6946)", link.wait(reply) is not None)

    # ---- RFC 8201: Packet Too Big --------------------------------------------------------------
    link.clear()
    link.send(echo(src=TN3[0], size=1300))
    p = link.wait(reply)
    check("a 1348-byte echo reply in one packet", p is not None and IPv6ExtHdrFragment not in p)
    if p is not None:
        link.clear()
        link.send(IPv6(src=TR1[0], dst=nut) / ICMPv6PacketTooBig(mtu=1280) / bytes(p[IPv6])[:1232])
        time.sleep(0.5)
        link.clear()
        link.send(echo(src=TN3[0], size=1300))
        p = link.wait(lambda p: IPv6ExtHdrFragment in p and p[IPv6ExtHdrFragment].offset == 0)
        check("after Packet Too Big (MTU 1280) the reply is fragmented to 1280 bytes (RFC 8201)",
              p is not None and 40 + p[IPv6].plen <= 1280)  # (the frame may carry Ethernet padding)

    # ---- RFC 4861 6.3.4, RFC 4862 5.5.3: router advertisement and SLAAC --------------------------
    link.clear()
    link.send(IPv6(src=TR1[0], dst="ff02::1", hlim=255)
              / ICMPv6ND_RA(routerlifetime=1800, chlim=64)
              / ICMPv6NDOptSrcLLAddr(lladdr=TR1[1])
              / ICMPv6NDOptMTU(mtu=1500)
              / ICMPv6NDOptPrefixInfo(prefix=PREFIX, prefixlen=64, L=1, A=1, validlifetime=86400,
                                      preferredlifetime=14400), src_mac=TR1[1])
    p = link.wait(lambda p: ICMPv6ND_NS in p and p[IPv6].src == "::" and p[ICMPv6ND_NS].tgt.startswith(PREFIX[:-1]),
                  5)
    check("RA prefix -> DAD for an autoconfigured address (RFC 4862 5.4.2)", p is not None)
    if p is not None:
        global_address = p[ICMPv6ND_NS].tgt
        time.sleep(2.5)
        link.clear()
        link.send(echo(src=OFFLINK, dst=global_address), src_mac=TR1[1])
        p = link.wait(reply)
        check("off-link destination via the default router (RFC 4861 5.2)",
              p is not None and p[Ether].dst == TR1[1] and p[IPv6].src == global_address)
        link.clear()
        link.send(IPv6(src=TR1[0], dst=global_address, hlim=255)
                  / ICMPv6ND_Redirect(tgt=TN2[0], dst=OFFLINK) / ICMPv6NDOptDstLLAddr(lladdr=TN2[1]),
                  src_mac=TR1[1])
        time.sleep(0.5)
        link.clear()
        link.send(echo(src=OFFLINK, dst=global_address), src_mac=TR1[1])
        p = link.wait(reply)
        check("Redirect: later packets to the destination go to the target (RFC 4861 8.3)",
              p is not None and p[Ether].dst == TN2[1])

    # ---- RFC 3810: MLDv2 -------------------------------------------------------------------------
    link.clear()
    link.send(IPv6(src=TR1[0], dst="ff02::1", hlim=1) / IPv6ExtHdrHopByHop(options=[RouterAlert(value=0)])
              / ICMPv6MLQuery2(mrd=1000), src_mac=TR1[1])
    p = link.wait(lambda p: ICMPv6MLReport2 in p, 10)  # (1 s of the target's time: Renode runs slower)
    check("MLDv2 general query -> report with the solicited-node group (RFC 3810 6.2)",
          p is not None and p[IPv6].dst == "ff02::16" and p[IPv6].hlim == 1)

    # ---- TCP and UDP over IPv6 -----------------------------------------------------------------
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nut) / TCP(sport=40000, dport=args.tcp_port, flags="S", seq=1000,
                                                     options=[("MSS", 1440)]))
    p = link.wait(lambda p: TCP in p and p[TCP].flags.S and p[TCP].flags.A)
    check("TCP SYN -> SYN-ACK with MSS 1440 (RFC 9293 3.7.1, 1500 - 40 - 20)",
          p is not None and dict(p[TCP].options).get("MSS") == 1440)
    link.send(IPv6(src=TN1[0], dst=nut) / TCP(sport=40000, dport=args.tcp_port, flags="R", seq=1001))
    link.clear()
    link.send(IPv6(src=TN1[0], dst=nut) / UDP(sport=40000, dport=9999) / raw(b"x"))
    p = link.wait(lambda p: ICMPv6DestUnreach in p)
    check("UDP to a closed port -> Destination Unreachable code 4 (RFC 4443 3.1)",
          p is not None and p[ICMPv6DestUnreach].code == 4)
    link.clear()
    # (to a closed port: dropped, not answered with Port Unreachable. Not to UDP port 7 or 9:
    # Renode 1.17's TAP bridge parses those as Wake-on-LAN and dies on anything under 102 bytes.)
    link.send(IPv6(src=TN1[0], dst=nut) / UDP(sport=40000, dport=9999, chksum=0) / raw(b"x"))
    check("UDP with a zero checksum is dropped (RFC 8200 8.1)", link.silent(lambda p: ICMPv6DestUnreach in p))

    if args.slow:
        link.clear()
        link.send(frags_first(whole, RUN << 8 | 5))
        p = link.wait(lambda p: ICMPv6TimeExceeded in p, 65)
        check("reassembly timeout -> Time Exceeded code 1 after 60 s (RFC 8200 4.5)",
              p is not None and p[ICMPv6TimeExceeded].code == 1)

    check("the target still answers at the end", answers())
    link.sniffer.stop()
    print(f"{failures} failed")
    return failures


def nsma(address: str) -> str:
    """The solicited-node multicast address of `address` (RFC 4291 2.7.1)."""
    return socket.inet_ntop(socket.AF_INET6, in6_getnsma(socket.inet_pton(socket.AF_INET6, address)))


def fragment(packet: IPv6, size: int, ident: int) -> list[IPv6]:
    """`packet` (IPv6 / upper layer) in fragments of `size` bytes, the checksum computed first."""
    whole = IPv6(bytes(packet))
    payload = bytes(whole.payload)
    out = []
    for at in range(0, len(payload), size):
        out.append(IPv6(src=whole.src, dst=whole.dst)
                   / IPv6ExtHdrFragment(nh=whole.nh, offset=at // 8, m=int(at + size < len(payload)), id=ident)
                   / raw(payload[at:at + size]))
    return out


def frags_first(packet: IPv6, ident: int) -> IPv6:
    return fragment(packet, 512, ident)[0]


if __name__ == "__main__":
    sys.exit(main())
