# SPDX-License-Identifier: EUPL-1.2
"""BACnet encoding for the VTS interpreter: tags (Clause 20.2), primitive values, BVLC (Annex J)
and the NPDU header (Clause 6.2). Only what a test device needs."""
from __future__ import annotations

import dataclasses
import math
import struct

# application tag numbers (Clause 20.2.1.4)
NULL, BOOLEAN, UNSIGNED, INTEGER, REAL, DOUBLE, OCTETSTRING, CHARSTRING, BITSTRING, ENUMERATED, DATE, TIME, OBJECTID = range(13)
APP_NAMES = ["Null", "Boolean", "Unsigned", "Integer", "Real", "Double", "OctetString", "CharacterString",
             "BitString", "Enumerated", "Date", "Time", "ObjectIdentifier"]


def tag_header(number: int, context: bool, length: int) -> bytes:
    first = (0x08 if context else 0)
    ext = b""
    if number <= 14:
        first |= number << 4
    else:
        first |= 0xF0
        ext = bytes([number])
    if length <= 4:
        first |= length
        return bytes([first]) + ext
    first |= 5
    if length <= 253:
        return bytes([first]) + ext + bytes([length])
    if length <= 0xFFFF:
        return bytes([first]) + ext + bytes([254]) + struct.pack(">H", length)
    return bytes([first]) + ext + bytes([255]) + struct.pack(">I", length)


def opening(number: int) -> bytes:
    return bytes([(number << 4) | 0x0E]) if number <= 14 else bytes([0xFE, number])


def closing(number: int) -> bytes:
    return bytes([(number << 4) | 0x0F]) if number <= 14 else bytes([0xFF, number])


def unsigned_bytes(v: int) -> bytes:
    if v < 0:
        raise ValueError("unsigned value < 0")
    n = max(1, (v.bit_length() + 7) // 8)
    return v.to_bytes(n, "big")


def signed_bytes(v: int) -> bytes:
    n = 1
    while not -(1 << (8 * n - 1)) <= v < (1 << (8 * n - 1)):
        n += 1
    return v.to_bytes(n, "big", signed=True)


def objid(obj_type: int, instance: int) -> int:
    return (obj_type << 22) | (instance & 0x3FFFFF)


def encode(app: int, value, context: int | None = None) -> bytes:
    """One value: application tagged, or context tagged with `context`."""
    ctx = context is not None
    num = context if ctx else app
    if app == NULL:
        return tag_header(num, ctx, 0)
    if app == BOOLEAN:
        if ctx:
            return tag_header(num, True, 1) + bytes([1 if value else 0])
        return tag_header(num, False, 1 if value else 0)
    if app in (UNSIGNED, ENUMERATED):
        body = unsigned_bytes(int(value))
    elif app == INTEGER:
        body = signed_bytes(int(value))
    elif app == REAL:
        body = struct.pack(">f", float(value))
    elif app == DOUBLE:
        body = struct.pack(">d", float(value))
    elif app == OCTETSTRING:
        body = bytes(value)
    elif app == CHARSTRING:
        charset, data = value if isinstance(value, tuple) else (0, value.encode("utf-8"))
        body = bytes([charset]) + data
    elif app == BITSTRING:
        bits = list(value)
        nbytes = (len(bits) + 7) // 8
        b = bytearray(nbytes)
        for i, bit in enumerate(bits):
            if bit:
                b[i // 8] |= 0x80 >> (i % 8)
        body = bytes([nbytes * 8 - len(bits)]) + bytes(b)
    elif app in (DATE, TIME):
        body = bytes(value)
    elif app == OBJECTID:
        body = struct.pack(">I", value)
    else:
        raise ValueError(f"application tag {app}")
    return tag_header(num, ctx, len(body)) + body


@dataclasses.dataclass
class Element:
    """A decoded tag: opening/closing tag, or a value (application or context)."""
    number: int
    context: bool
    kind: str            # "open", "close", "value"
    data: bytes = b""    # the content of a value
    lvt: int = 0         # length/value/type field (application booleans keep the value here)
    start: int = 0
    end: int = 0

    def raw(self, buf: bytes) -> bytes:
        return buf[self.start:self.end]


def decode_element(buf: bytes, pos: int) -> Element:
    if pos >= len(buf):
        raise ValueError("end of data")
    first = buf[pos]
    p = pos + 1
    number = first >> 4
    if number == 15:
        number = buf[p]
        p += 1
    context = bool(first & 0x08)
    lvt = first & 0x07
    if context and lvt == 6:
        return Element(number, True, "open", start=pos, end=p)
    if context and lvt == 7:
        return Element(number, True, "close", start=pos, end=p)
    if lvt == 5:
        ext = buf[p]
        p += 1
        if ext == 254:
            lvt = struct.unpack_from(">H", buf, p)[0]
            p += 2
        elif ext == 255:
            lvt = struct.unpack_from(">I", buf, p)[0]
            p += 4
        else:
            lvt = ext
    if not context and number == BOOLEAN:
        return Element(number, False, "value", b"", lvt, pos, p)
    if p + lvt > len(buf):
        raise ValueError("value runs past the end")
    return Element(number, context, "value", buf[p:p + lvt], lvt, pos, p + lvt)


def decode_value(app: int, e: Element):
    """The Python value of an element read as application type `app`."""
    d = e.data
    if app == NULL:
        return None
    if app == BOOLEAN:
        return bool(e.lvt) if not e.context else bool(d[0]) if d else False
    if app in (UNSIGNED, ENUMERATED):
        return int.from_bytes(d, "big") if d else 0
    if app == INTEGER:
        return int.from_bytes(d, "big", signed=True) if d else 0
    if app == REAL:
        return struct.unpack(">f", d)[0]
    if app == DOUBLE:
        return struct.unpack(">d", d)[0]
    if app == OCTETSTRING:
        return bytes(d)
    if app == CHARSTRING:
        return (d[0], bytes(d[1:])) if d else (0, b"")
    if app == BITSTRING:
        if not d:
            return []
        unused = d[0]
        bits = []
        for i in range((len(d) - 1) * 8 - unused):
            bits.append(bool(d[1 + i // 8] & (0x80 >> (i % 8))))
        return bits
    if app in (DATE, TIME):
        return bytes(d)
    if app == OBJECTID:
        return struct.unpack(">I", d)[0]
    raise ValueError(app)


def real_equal(a: float, b: float) -> bool:
    if math.isnan(a) or math.isnan(b):
        return math.isnan(a) and math.isnan(b)
    return struct.pack(">f", a) == struct.pack(">f", b) or a == b


# ---- PDU types (Clause 20.1) ----
PDU_CONFIRMED, PDU_UNCONFIRMED, PDU_SIMPLEACK, PDU_COMPLEXACK, PDU_SEGMENTACK, PDU_ERROR, PDU_REJECT, PDU_ABORT = range(8)
PDU_NAMES = {"CONFIRMEDREQUEST": 0, "UNCONFIRMEDREQUEST": 1, "SIMPLEACK": 2, "COMPLEXACK": 3, "SEGMENTACK": 4,
             "ERROR": 5, "REJECT": 6, "ABORT": 7}

# ---- BVLC (Annex J.2) ----
BVLC_RESULT, BVLC_WRITE_BDT, BVLC_READ_BDT, BVLC_READ_BDT_ACK, BVLC_FORWARDED, BVLC_REGISTER_FD, BVLC_READ_FDT, \
    BVLC_READ_FDT_ACK, BVLC_DELETE_FDT, BVLC_DISTRIBUTE, BVLC_UNICAST, BVLC_BROADCAST = range(12)


def bvlc(function: int, body: bytes) -> bytes:
    return bytes([0x81, function]) + struct.pack(">H", 4 + len(body)) + body


@dataclasses.dataclass
class Npdu:
    expecting_reply: bool = False
    priority: int = 0
    dnet: int | None = None
    dadr: bytes = b""
    snet: int | None = None
    sadr: bytes = b""
    hop_count: int = 255
    network_message: int | None = None


def encode_npdu(n: Npdu) -> bytes:
    control = (n.priority & 3) | (0x04 if n.expecting_reply else 0)
    out = bytearray([1, 0])
    if n.network_message is not None:
        control |= 0x80
    if n.dnet is not None:
        control |= 0x20
        out += struct.pack(">H", n.dnet) + bytes([len(n.dadr)]) + n.dadr
    if n.snet is not None:
        control |= 0x08
        out += struct.pack(">H", n.snet) + bytes([len(n.sadr)]) + n.sadr
    if n.dnet is not None:
        out.append(n.hop_count)
    if n.network_message is not None:
        out.append(n.network_message)
    out[1] = control
    return bytes(out)


def decode_npdu(buf: bytes) -> tuple[Npdu, bytes]:
    if len(buf) < 2 or buf[0] != 1:
        raise ValueError("NPDU version")
    control = buf[1]
    p = 2
    n = Npdu(expecting_reply=bool(control & 0x04), priority=control & 3)
    if control & 0x20:
        n.dnet = struct.unpack_from(">H", buf, p)[0]
        ln = buf[p + 2]
        n.dadr = bytes(buf[p + 3:p + 3 + ln])
        p += 3 + ln
    if control & 0x08:
        n.snet = struct.unpack_from(">H", buf, p)[0]
        ln = buf[p + 2]
        n.sadr = bytes(buf[p + 3:p + 3 + ln])
        p += 3 + ln
    if control & 0x20:
        n.hop_count = buf[p]
        p += 1
    if control & 0x80:
        n.network_message = buf[p]
        p += 1
        if n.network_message >= 0x80:
            p += 2
    return n, bytes(buf[p:])


MAX_APDU_CODES = [50, 128, 206, 480, 1024, 1476]


def max_apdu_code(octets: int) -> int:
    for i, v in enumerate(MAX_APDU_CODES):
        if octets <= v:
            return i
    return 5
