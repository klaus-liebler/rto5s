#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Writes the seed corpus of the AFL++ harnesses (tests/fuzz/corpus/<harness>/), docs/fuzzing.md.

  python tests/fuzz/make_corpus.py

Valid inputs in each harness's input format (see the comment at the top of each harness).
plc: the images of tests/plc_corpus. opcua: the client streams of opcua_test.cpp, written by the
host tests with RTOS_FUZZ_CORPUS=tests/fuzz/corpus/opcua (this script leaves that directory alone).
"""
import shutil
import struct
from pathlib import Path

HERE = Path(__file__).resolve().parent
CORPUS = HERE / "corpus"


def write(harness: str, name: str, data: bytes) -> None:
    d = CORPUS / harness
    d.mkdir(parents=True, exist_ok=True)
    (d / name).write_bytes(data)


# ---- http: segment byte + stream ----------------------------------------------------------------
write("http", "get", b"\x10GET /index.html HTTP/1.1\r\nHost: fcu.local\r\nAccept-Encoding: gzip, br\r\n\r\n")
write("http", "upgrade", b"\x07GET /ws HTTP/1.1\r\nHost: fcu.local\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\nOrigin: https://fcu.local\r\n\r\n")
write("http", "pipelined", b"\x3fGET /a HTTP/1.1\r\n\r\nGET /b HTTP/1.0\r\nConnection: close\r\n\r\n")
write("http", "post", b"\x20POST /api/plc HTTP/1.1\r\nHost: fcu.local\r\nContent-Length: 4\r\n\r\nabcd")


# ---- websocket: segment byte + frames -----------------------------------------------------------
def ws(opcode: int, payload: bytes, fin: bool = True, mask: bytes = b"\x37\xfa\x21\x3d") -> bytes:
    n = len(payload)
    head = bytes([(0x80 if fin else 0) | opcode])
    if n < 126:
        head += bytes([0x80 | n])
    elif n < 65536:
        head += bytes([0x80 | 126]) + struct.pack(">H", n)
    else:
        head += bytes([0x80 | 127]) + struct.pack(">Q", n)
    return head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload))


write("websocket", "text", b"\x05" + ws(1, b"Hello"))
write("websocket", "fragments_ping", b"\x03" + ws(1, b"a", fin=False) + ws(9, b"") + ws(0, b"b"))
write("websocket", "close", b"\x1f" + ws(8, b"\x03\xe8"))
write("websocket", "binary_300", b"\x10" + ws(2, bytes(range(256)) + bytes(44)))

# ---- json: the text ------------------------------------------------------------------------------
write("json", "object", rb'{"host":"192.168.1.2","port":1883,"on":true,"x":null,"names":["a\u00e4\n",-1.5e3,{}]}')
write("json", "surrogates", rb'["\ud83d\ude00","\ud83d","\\\""]')
write("json", "nested", b"[" * 32 + b"]" * 32)


# ---- mqtt: segment byte + what the broker sends --------------------------------------------------
def mqtt_publish(topic: bytes, payload: bytes, packet_id: int = 0, retain: int = 0) -> bytes:
    body = struct.pack(">H", len(topic)) + topic + (struct.pack(">H", packet_id) if packet_id else b"") + payload
    return bytes([0x30 | (2 if packet_id else 0) | retain, len(body)]) + body


write("mqtt", "set", b"\xff" + mqtt_publish(b"x/set/a", b"5", 1) + mqtt_publish(b"x/set/b", b'{"value":-2}'))
write("mqtt", "set_object", b"\x03" + mqtt_publish(b"x/set", b'{"a":true,"b":7}', 2))
write("mqtt", "get", b"\x10" + mqtt_publish(b"x/get/a", b"") + mqtt_publish(b"x/get", b'["a","b"]') + mqtt_publish(b"x/get", b""))
write("mqtt", "oversized", b"\x20" + mqtt_publish(b"x/set/a", b" " * 100, 3) + mqtt_publish(b"t" * 90, b"") + b"\xd0\x00")
write("mqtt", "acks", b"\x00\x90\x03\x00\x01\x80\xd0\x00" + mqtt_publish(b"x/set/a", b"1", 1, 1))

# ---- dns: offset byte + message -----------------------------------------------------------------
name = b"\x03fcu\x05local\x00"
query = struct.pack(">HHHHHH", 0, 0, 1, 0, 0, 0) + name + struct.pack(">HH", 1, 1)
answer = (struct.pack(">HHHHHH", 7, 0x8400, 1, 1, 0, 0) + name + struct.pack(">HH", 1, 1) +
          b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 300, 4) + bytes([10, 0, 0, 1]))
write("dns", "query", bytes([12]) + query)
write("dns", "answer_pointer", bytes([12 + len(name) + 4]) + answer)
write("dns", "pointer_loop", bytes([12]) + struct.pack(">HHHHHH", 0, 0, 1, 0, 0, 0) + b"\xc0\x0c")

# ---- dhcp: options ------------------------------------------------------------------------------
write("dhcp", "offer", bytes([53, 1, 2, 54, 4, 10, 0, 0, 1, 1, 4, 255, 255, 255, 0, 3, 4, 10, 0, 0, 1,
                              6, 8, 10, 0, 0, 1, 10, 0, 0, 2, 51, 4, 0, 0, 14, 16, 0, 255]))
write("dhcp", "request", bytes([53, 1, 3, 50, 4, 192, 168, 77, 100, 54, 4, 192, 168, 77, 2,
                                12, 3, ord('f'), ord('c'), ord('u'), 55, 3, 1, 3, 6, 255]))
write("dhcp", "overload_pad", bytes([0, 0, 52, 1, 3, 53, 1, 5, 255]))


# ---- modbus: mode byte + PDU, or + RTU stream (0xFE 0xFF = silence) -----------------------------
def crc16(b: bytes) -> int:
    crc = 0xFFFF
    for x in b:
        crc ^= x
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return crc


def rtu(body: bytes) -> bytes:
    return body + struct.pack("<H", crc16(body))


write("modbus", "read_holding", b"\x00\x03\x00\x10\x00\x05")
write("modbus", "read_input", b"\x00\x04\x00\x00\x00\x32")
write("modbus", "write_single", b"\x00\x06\x00\x63\xab\xcd")
write("modbus", "write_multiple", b"\x00\x10\x00\x00\x00\x02\x04\x00\x01\x00\x02")
write("modbus", "read_write_multiple", b"\x00\x17\x00\x00\x00\x02\x00\x04\x00\x01\x02\x12\x34")
write("modbus", "rtu_two_frames", b"\x83" + rtu(b"\x01\x03\x00\x00\x00\x0a") + b"\xfe\xff" +
      rtu(b"\x01\x10\x00\x00\x00\x01\x02\x12\x34"))
write("modbus", "rtu_broadcast", b"\x8f" + rtu(b"\x00\x06\x00\x05\x00\x07"))


# ---- ethercat: master operations ---------------------------------------------------------------
def sm(n: int, start: int, length: int, ctrl: int, en: int = 1) -> bytes:
    return bytes([2, n]) + struct.pack("<HHBB", start, length, ctrl, en)


def al(state: int) -> bytes:
    return bytes([1, state])


def mbx(data: bytes, cnt: int = 1, typ: int = 3) -> bytes:
    return bytes([3, typ, cnt, len(data)]) + data


def sdo_upload(index: int, sub: int) -> bytes:
    return b"\x00\x20" + struct.pack("<BHB", 0x40, index, sub) + bytes(4)


def sdo_download(index: int, sub: int, value: int, size: int) -> bytes:
    cmd = 0x23 | ((4 - size) << 2)
    return b"\x00\x20" + struct.pack("<BHB", cmd, index, sub) + value.to_bytes(4, "little")


mailbox = sm(0, 0x1000, 128, 0x26) + sm(1, 0x1080, 128, 0x22)
preop = mailbox + al(2)
write("ethercat", "preop_upload", preop + mbx(sdo_upload(0x1018, 1)) + bytes([4]) + mbx(sdo_upload(0x6000, 2), 2) + bytes([4]))
write("ethercat", "preop_download", preop + mbx(sdo_download(0x8000, 1, 1234, 4)) + bytes([4]) +
      mbx(sdo_download(0x1C12, 0, 0, 1), 2) + bytes([4]) + mbx(sdo_download(0x1C12, 1, 0x1600, 2), 3) + bytes([4]))
write("ethercat", "sdo_info", preop + mbx(b"\x00\x30\x01\x00\x00\x00\x01\x00") + bytes([4, 9, 4]) +
      mbx(b"\x00\x30\x03\x00\x00\x00\x00\x60", 2) + bytes([4]) + mbx(b"\x00\x30\x05\x00\x00\x00\x00\x60\x02\x00", 3) + bytes([4]))
write("ethercat", "to_op", preop + sm(2, 0x1100, 2, 0x64) + sm(3, 0x1400, 6, 0x20) + al(4) + bytes([6]) + al(8) +
      bytes([5, 2, 0x34, 0x12, 6, 7, 1, 0x14]))
write("ethercat", "eeprom", bytes([8, 1]) + struct.pack("<I", 0) + bytes([8, 0x81]) + struct.pack("<I", 8) +
      bytes([8, 2]) + struct.pack("<I", 4))
write("ethercat", "bad_mailbox_length", preop + bytes([0]) + struct.pack("<HB", 0x1000, 2) + b"\xff\xff" + mbx(b"\x00\x20"))

# ---- bacnet: a B/IP datagram (BVLC + NPDU + APDU), or a bare APDU ------------------------------
def bip(function: int, body: bytes) -> bytes:
    return bytes([0x81, function]) + struct.pack(">H", 4 + len(body)) + body


def npdu(apdu: bytes, reply: bool = False) -> bytes:
    return bytes([0x01, 0x04 if reply else 0x00]) + apdu


write("bacnet", "who_is", bip(0x0B, npdu(bytes.fromhex("1008"))))
write("bacnet", "who_is_range", bip(0x0B, npdu(bytes.fromhex("100809001a03e8"))))
write("bacnet", "who_has_name", bip(0x0B, npdu(bytes.fromhex("10073d03") + b"ai")))
write("bacnet", "read_property", bip(0x0A, npdu(bytes.fromhex("0005010c0c000000011955"), True)))
write("bacnet", "rpm_all_device", bytes.fromhex("0005020e0c020000011e09081f"))
write("bacnet", "write_ao", bytes.fromhex("0005030f0c0040000119553e44422800003f4908"))
write("bacnet", "wpm_bo", bytes.fromhex("000504100c010000011e09552e91012f1f"))
write("bacnet", "subscribe_cov", bytes.fromhex("00050505091 21c000000012900393c".replace(" ", "")))
write("bacnet", "read_range", bytes.fromhex("0005061a0c0500000119833e210131043f"))
write("bacnet", "get_event_information", bytes.fromhex("0005071d"))
write("bacnet", "ack_alarm", bytes.fromhex("0005080009011c0000000129033e2ea47e0b1c06b40c0000002f3f4d0100"
                                           "5e2ea47e0b1c06b40c0000002f5f"))
write("bacnet", "dcc_disable", bytes.fromhex("0005091109011901 2d0300".replace(" ", "")) + b"pw")
write("bacnet", "routed", bip(0x0A, bytes.fromhex("010c0009014200050 10c0c000000011955".replace(" ", ""))))
write("bacnet", "write_bdt", bip(0x01, bytes.fromhex("c0a80101bac0ffffffff")))
write("bacnet", "recipient_list", bytes.fromhex("00050a0f0c03c0000119663e8201feb400000000b4173b3b631e2100"
                                                "6506c0a80102bac01f21011082 05e03f".replace(" ", "")))

# ---- ipv6: frames (control, length, IPv6 packet) - bit 0: to our link-local address, bit 1: fix
# the checksum, bits 2..7: clock advance in 250 ms steps -------------------------------------------
PEER = bytes.fromhex("fe800000000000000000000000000001")
ROUTER = bytes.fromhex("fe8000000000000000000000000000fe")
ALL_NODES = bytes.fromhex("ff020000000000000000000000000001")
ANY16 = bytes(16)


def ip6(next_header: int, payload: bytes, src: bytes = PEER, dst: bytes = ANY16, hop: int = 64) -> bytes:
    return struct.pack(">IHBB", 0x60000000, len(payload), next_header, hop) + src + dst + payload


def frame(packet: bytes, control: int = 3) -> bytes:
    return bytes([control]) + struct.pack(">H", len(packet)) + packet


def icmp6(t: int, code: int, body: bytes) -> bytes:
    return bytes([t, code, 0, 0]) + body


echo = icmp6(128, 0, struct.pack(">HH", 0x1234, 1) + b"ping")
na = icmp6(136, 0, bytes([0x60, 0, 0, 0]) + PEER + bytes([2, 1]) + bytes.fromhex("020000000001"))
ns_peer = icmp6(135, 0, bytes(4) + bytes(16) + bytes([1, 1]) + bytes.fromhex("020000000001"))
write("ipv6", "echo_resolved", frame(ip6(58, echo)) + frame(ip6(58, na, hop=255)) + frame(ip6(58, echo), 3 | 4 << 2))
prefix = bytes([3, 4, 64, 0xC0]) + struct.pack(">II", 86400, 14400) + bytes(4) + bytes.fromhex("20010db8000500000000000000000000")
rdnss = bytes([25, 3, 0, 0]) + struct.pack(">I", 600) + bytes.fromhex("20010db8000000000000000000000053")
mtu = bytes([5, 1, 0, 0]) + struct.pack(">I", 1400)
ra = icmp6(134, 0, bytes([64, 0x40]) + struct.pack(">HII", 1800, 0, 0) + bytes([1, 1]) + bytes.fromhex("0200000000fe")
           + prefix + rdnss + mtu)
write("ipv6", "router_advertisement", frame(ip6(58, ra, ROUTER, ALL_NODES, 255), 2) + frame(ip6(58, echo), 3 | 8 << 2))
write("ipv6", "neighbor_solicitation", frame(ip6(58, ns_peer, hop=255)))
whole = icmp6(128, 0, struct.pack(">HH", 7, 7) + bytes(range(200)))
first = bytes([58, 0]) + struct.pack(">HI", 0 | 1, 0x77) + whole[:104]
last = bytes([58, 0]) + struct.pack(">HI", 104, 0x77) + whole[104:]
write("ipv6", "fragments", frame(ip6(44, last), 1) + frame(ip6(44, first), 1))
write("ipv6", "atomic_fragment", frame(ip6(44, bytes([58, 0, 0, 0]) + struct.pack(">I", 9) + echo)))
write("ipv6", "options", frame(ip6(0, bytes([60, 0, 5, 2, 0, 0, 1, 0]) + bytes([58, 0, 0x9e, 4, 0, 0, 0, 0]) + echo)))
write("ipv6", "routing0", frame(ip6(43, bytes([58, 2, 0, 1, 0, 0, 0, 0]) + PEER + echo)))
syn = struct.pack(">HHIIBBHHH", 40000, 80, 1000, 0, 0x60, 0x02, 65535, 0, 0) + bytes([2, 4, 0x05, 0xa0])
write("ipv6", "tcp_syn", frame(ip6(6, syn)))
write("ipv6", "udp", frame(ip6(17, struct.pack(">HHHH", 4000, 5000, 11, 0) + b"abc")))
mdns_q = struct.pack(">HHHHHH", 0, 0, 1, 0, 0, 0) + b"\x03fcu\x05local\x00" + struct.pack(">HH", 28, 1)
write("ipv6", "mdns_query", frame(ip6(17, struct.pack(">HHHH", 5353, 5353, 8 + len(mdns_q), 0) + mdns_q,
                                     dst=bytes.fromhex("ff0200000000000000000000000000fb"), hop=255), 2))
mld_q = icmp6(130, 0, struct.pack(">HH", 1000, 0) + bytes(16) + bytes(4))
write("ipv6", "mld_query", frame(ip6(0, bytes([58, 0, 5, 2, 0, 0, 1, 0]) + mld_q, dst=ALL_NODES, hop=1), 2))
quoted = ip6(58, icmp6(129, 0, bytes(1300)), ANY16, PEER)[:1232 - 8]
write("ipv6", "packet_too_big", frame(ip6(58, echo)) + frame(ip6(58, icmp6(2, 0, struct.pack(">I", 1280) + quoted))))
redirect = icmp6(137, 0, bytes(4) + bytes.fromhex("fe800000000000000000000000000099")
                 + bytes.fromhex("20010db8009900000000000000000001") + bytes([2, 1]) + bytes.fromhex("020000000099"))
write("ipv6", "redirect", frame(ip6(58, ra, ROUTER, ALL_NODES, 255), 2) + frame(ip6(58, redirect, ROUTER, hop=255)))
dhcp_reply = (bytes([7, 0, 0, 0]) + struct.pack(">HH", 2, 4) + bytes(4) + struct.pack(">HH", 23, 16)
              + bytes.fromhex("20010db8000000000000000000000053"))
write("ipv6", "dhcpv6_reply", frame(ip6(17, struct.pack(">HHHH", 547, 546, 8 + len(dhcp_reply), 0) + dhcp_reply, ROUTER)))

# ---- plc: the compiler's test images -------------------------------------------------------------
for img in sorted((HERE.parent / "plc_corpus").glob("*.img")):
    (CORPUS / "plc").mkdir(parents=True, exist_ok=True)
    shutil.copyfile(img, CORPUS / "plc" / img.name)

print("corpus written to", CORPUS)
