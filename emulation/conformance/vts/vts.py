#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""Run the BACnet Visual Test Shell's scripts without its window.

  vts.py --iut-exe build/host/tests/bacnet_vts_iut.exe  [--catalog tests/vts/catalog.tsv]
  vts.py --udp 192.168.77.2 [--local 192.168.77.1]       # a real device over BACnet/IP
         --scripts third_party/vts/scripts --config tests/vts/config.vts --epics tests/vts/iut.tpi
         [--only "DataSharing/ReadProperty -IP.vts"] [--test "#1a"] [-v]

The scripts are VTS 3.6.7's (public domain, third_party/vts). The executor follows VTS 3.5.5's
ScriptExecutor.cpp: a SEND builds the packet from its parameters; an EXPECT waits (default 3 s)
for a packet that matches every parameter it names, the application data element by element and
nothing left over; OR alternatives wait together, AND chains the next packet. Packets that match
no pending EXPECT are dropped, as in VTS. {Property} reads the value from the EPICS of the IUT
for the object named last in the packet.

Against the host IUT (bacnet_vts_iut: the rto5s network stack with BACnet/IP and a test device)
time is virtual: WAIT and EXPECT timeouts cost nothing.

Exit code 0 when every test the catalog marks "run" passes (without --catalog: every test).
"""
from __future__ import annotations

import argparse
import dataclasses
import math
import pathlib
import re
import socket
import struct
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).parent))
import bacnet_names as names  # noqa: E402
import bacnet_wire as w  # noqa: E402
import vtsscript  # noqa: E402
from vtsscript import ScriptError, norm  # noqa: E402

DEFAULT_EXPECT_MS = 3000  # ScriptPacket.h kDefaultPacketDelay


class TestFailed(Exception):
    def __init__(self, message: str, line: int = 0):
        super().__init__(message)
        self.line = line


class NotRunnable(Exception):
    """The script asks for something this executor (or the IUT setup) does not have."""


# ---- name tables (VTS: upper case, '_' = '-') ----------------------------------------------------
def _table(items: list[str]) -> dict[str, int]:
    out: dict[str, int] = {}
    for i, s in enumerate(items):
        k = norm(s)
        out.setdefault(k, i)
        out.setdefault(k.replace("-", ""), i)
    return out


OBJECT_TYPES = _table(names.OBJECT_TYPES)
OBJECT_TYPES.update({"AI": 0, "AO": 1, "AV": 2, "BI": 3, "BO": 4, "BV": 5, "CAL": 6, "COM": 7, "DEV": 8, "EVE": 9,
                     "MI": 13, "MO": 14, "NC": 15, "PRO": 16, "SCH": 17, "AVG": 18, "MSV": 19, "TR": 20,
                     "TRENDLOG": 20, "MSI": 13, "MSO": 14})
PROPERTIES = _table(names.PROPERTIES)
CONFIRMED = _table(names.CONFIRMED_SERVICES)
CONFIRMED.update({"VTOPEN": 21, "VT-OPEN": 21})  # VTS's table spells it "TtOpen"
UNCONFIRMED = _table(names.UNCONFIRMED_SERVICES)
UNCONFIRMED.update({"WHOIS": 8, "IAM": 0, "IHAVE": 1, "WHOHAS": 7})
REJECTS = _table(names.REJECT_REASONS)
ABORTS = _table(names.ABORT_REASONS)
CHARSETS = {"ANSI": 0, "UTF8": 0, "UTF-8": 0, "ISO-10646-UTF-8": 0, "IBM": 1, "MICROSOFT": 1, "DBCS": 1,
            "IBM-MICROSOFT-DBCS": 1, "JIS": 2, "JIS-C-6226": 2, "UCS-4": 3, "ISO-10646-UCS-4": 3, "UCS-2": 4,
            "ISO-10646-UCS-2": 4, "ISO-8859-1": 5}
BOOLS = {"T": True, "TRUE": True, "Y": True, "YES": True, "F": False, "FALSE": False, "N": False, "NO": False}
MONTHS = {m: i + 1 for i, m in enumerate(("JANUARY", "FEBRUARY", "MARCH", "APRIL", "MAY", "JUNE", "JULY", "AUGUST",
                                          "SEPTEMBER", "OCTOBER", "NOVEMBER", "DECEMBER"))}
DAYS = {"MONDAY": 1, "MON": 1, "TUESDAY": 2, "TUE": 2, "WEDNESDAY": 3, "WED": 3, "THURSDAY": 4, "THU": 4,
        "FRIDAY": 5, "FRI": 5, "SATURDAY": 6, "SAT": 6, "SUNDAY": 7, "SUN": 7}

# ScriptALMap (ScriptKeywords.cpp): data keywords -> application type
DATA_KEYWORDS = {"NULL": w.NULL, "BOOL": w.BOOLEAN, "BOOLEAN": w.BOOLEAN, "UNSIGNED": w.UNSIGNED,
                 "UNSIGNED8": w.UNSIGNED, "UNSIGNED16": w.UNSIGNED, "UNSIGNED32": w.UNSIGNED,
                 "INTEGER": w.INTEGER, "REAL": w.REAL, "SINGLE": w.REAL, "DOUBLE": w.DOUBLE,
                 "OCTETSTRING": w.OCTETSTRING, "CHARSTRING": w.CHARSTRING, "CHARACTERSTRING": w.CHARSTRING,
                 "BITSTRING": w.BITSTRING, "ENUM": w.ENUMERATED, "ENUMERATED": w.ENUMERATED, "DATE": w.DATE,
                 "TIME": w.TIME, "OBJECT": w.OBJECTID, "OBJECTIDENTIFIER": w.OBJECTID,
                 "BACNETOBJECTIDENTIFIER": w.OBJECTID, "DEVICE": "device", "DEVICEIDENTIFIER": "device",
                 "PROPERTY": "property", "PROPERTYIDENTIFIER": "property", "OPEN": "open", "OPENTAG": "open",
                 "OPENINGTAG": "open", "CLOSE": "close", "CLOSETAG": "close", "CLOSINGTAG": "close", "ANY": "any",
                 "AL": "al", "ALDATA": "al"}


# ---- values -----------------------------------------------------------------------------------------
_TOKEN = re.compile(r"""
    (?P<str>"(?:[^"\\]|\\.)*"|'(?:[^'\\]|\\.)*')
  | (?P<oct>[XxBbOoDd]'[^']*')
  | (?P<ip>\d+\.\d+\.\d+\.\d+(?:/\d+)?(?::(?:0x[0-9A-Fa-f]+|\d+))?)
  | (?P<num>[-+]?(?:0[xX][0-9A-Fa-f]+|&[xX][0-9A-Fa-f]+|&[bB][01]+|0[bB][01]+|&[oO][0-7]+|0[oO][0-7]+|
                   (?:\d+\.\d*|\.\d+|\d+)(?:[eE][-+]?\d+)?)(?![A-Za-z_]))
  | (?P<inf>[-+]?(?:inf|INF|Inf)\b|NaN\b|nan\b)
  | (?P<id>[A-Za-z_][A-Za-z0-9_-]*)
  | (?P<sym>[(),\[\]{}?:/.*])
""", re.X)


@dataclasses.dataclass
class Tok:
    kind: str     # str oct ip num inf id sym
    text: str


def tokenize(text: str) -> list[Tok]:
    out: list[Tok] = []
    pos = 0
    while pos < len(text):
        if text[pos].isspace():
            pos += 1
            continue
        m = _TOKEN.match(text, pos)
        if not m:
            raise NotRunnable(f"cannot read value {text[pos:]!r}")
        out.append(Tok(m.lastgroup, m.group(0)))
        pos = m.end()
    return out


def parse_int(t: str) -> int:
    s = t.strip()
    neg = s.startswith("-")
    if s[:1] in "+-":
        s = s[1:]
    low = s.lower()
    if low.startswith("0x") or low.startswith("&x"):
        v = int(s[2:], 16)
    elif low.startswith("0b") or low.startswith("&b"):
        v = int(s[2:], 2)
    elif low.startswith("0o") or low.startswith("&o"):
        v = int(s[2:], 8)
    elif low.startswith("x'"):
        v = int(s[2:-1] or "0", 16)
    elif low.startswith("b'"):
        v = int(s[2:-1] or "0", 2)
    elif low.startswith("o'"):
        v = int(s[2:-1] or "0", 8)
    else:
        v = int(s)
    return -v if neg else v


def parse_octets(t: str) -> bytes:
    kind, body = t[0].upper(), t[2:-1].replace(" ", "")
    if kind == "X":
        return bytes.fromhex(body)
    if kind == "O":
        return bytes(int(body[i:i + 3], 8) for i in range(0, len(body), 3))
    if kind == "D":
        return bytes(int(body[i:i + 3]) for i in range(0, len(body), 3))
    raise NotRunnable(f"octet string expected: {t}")


def unquote(t: str) -> str:
    return re.sub(r"\\(.)", r"\1", t[1:-1])


class Item(list):
    """One comma-separated element of a resolved value: its tokens (a group keeps its brackets)."""


class Env:
    """Variables: the script's SETUP values, then the IUT configuration's."""

    def __init__(self, variables: dict[str, tuple[str, pathlib.Path, int]], overrides: dict[str, str]):
        self.vars = {k: v[0] for k, v in variables.items()}
        self.vars.update(overrides)

    def resolve(self, text: str, depth: int = 0) -> list[Tok]:
        if depth > 20:
            raise NotRunnable("variable definitions loop")
        out: list[Tok] = []
        for t in tokenize(text):
            if t.kind == "id" and norm(t.text) in self.vars:
                out += self.resolve(self.vars[norm(t.text)], depth + 1)
            else:
                out.append(t)
        return out

    def items(self, text: str) -> list[Item]:
        return split_items(self.resolve(text))


def split_items(toks: list[Tok]) -> list[Item]:
    items: list[Item] = []
    cur = Item()
    depth = 0
    for t in toks:
        if t.kind == "sym" and t.text in "([{":
            depth += 1
        elif t.kind == "sym" and t.text in ")]}":
            depth -= 1
        if t.kind == "sym" and t.text == "," and depth == 0:
            items.append(cur)
            cur = Item()
            continue
        cur.append(t)
    if cur or items:
        items.append(cur)
    return items


def item_text(it: Item) -> str:
    return " ".join(t.text for t in it)


def as_int(it: Item, table: dict[str, int] | None = None, what: str = "integer") -> int:
    if len(it) == 2 and it[0].text == "-" and it[1].kind == "num":
        return -parse_int(it[1].text)
    if len(it) != 1:
        raise NotRunnable(f"{what} expected: {item_text(it)!r}")
    t = it[0]
    if t.kind == "oct" or (t.kind == "num" and (not re.search(r"[.eE]", t.text) or
                                                t.text.lower().lstrip("+-").startswith(("0x", "&x")))):
        return parse_int(t.text)
    if t.kind == "id" and table is not None:
        k = norm(t.text)
        for key in (k, k.replace("-", "")):
            if key in table:
                return table[key]
    if t.kind == "id" and norm(t.text) in BOOLS:
        return int(BOOLS[norm(t.text)])
    raise NotRunnable(f"{what} expected: {t.text!r}")


def as_float(it: Item) -> float:
    s = item_text(it).replace(" ", "")
    low = s.lower()
    if low in ("inf", "+inf"):
        return math.inf
    if low == "-inf":
        return -math.inf
    if low == "nan":
        return math.nan
    try:
        return float(s)
    except ValueError:
        raise NotRunnable(f"number expected: {s!r}") from None


def is_wild(it: Item) -> bool:
    return len(it) == 1 and it[0].text in ("?", "*")


def is_bitlist(it: Item) -> bool:
    inner = [t for t in it if t.text not in "[]{},"]
    return bool(it) and it[0].text in "[{" and bool(inner) and all(norm(t.text) in BOOLS for t in inner)


def is_ref(it: Item) -> bool:
    return bool(it) and it[0].text == "{" and not is_bitlist(it)


def ref_name(it: Item) -> tuple[str, int | None]:
    inner = "".join(t.text for t in it[1:-1])
    m = re.match(r"([A-Za-z0-9_-]+)(?:\[(\d+)\])?$", inner)
    if not m:
        raise NotRunnable(f"EPICS reference expected: {item_text(it)}")
    return norm(m.group(1)), int(m.group(2)) if m.group(2) else None


def address(env: Env, text: str) -> str:
    """DA/SA: a variable (IUT_ADDR = "IUT") or BROADCAST/GLOBAL-BROADCAST; normalized."""
    t = "".join(x.text for x in env.resolve(text))
    return norm(t.strip('"'))


def decode_objid(v: int) -> str:
    t = v >> 22
    return f"({names.OBJECT_TYPES[t] if t < len(names.OBJECT_TYPES) else t}, {v & 0x3FFFFF})"


def date_value(items: list[Item]) -> bytes | None:
    """VTS's BACnetDate::Decode: [dow,] month/day/year ('-' also separates), month a number,
    a name (3 letters suffice), odd or even; day a number, last, odd or even; '*' any (255),
    '?' ignored on input (None: any date matches). A comma before the year is accepted too
    ("Sunday, January 01, 2000")."""
    text = ", ".join(item_text(i) for i in items)
    for c in "[](){}":
        text = text.replace(c, " ")
    pos = 0
    ignore = False

    def skip() -> None:
        nonlocal pos
        while pos < len(text) and text[pos].isspace():
            pos += 1

    def word() -> str:
        nonlocal pos
        skip()
        start = pos
        while pos < len(text) and (text[pos].isalnum() or text[pos] in "*?"):
            pos += 1
        return text[start:pos].upper()

    def field(names_: dict[str, int], specials: dict[str, int], lo: int, hi: int, what: str) -> int:
        nonlocal ignore
        v = word()
        if v == "*":
            return 255
        if v == "?":
            ignore = True
            return 255
        if v.isdigit():
            n = int(v)
        else:
            n = next((val for key, val in list(names_.items()) + list(specials.items())
                      if len(v) >= 3 and key.startswith(v)), -1)
        if not lo <= n <= hi:
            raise NotRunnable(f"date: bad {what} {v!r} in {text.strip()!r}")
        return n

    def separator(allow_comma: bool = False, allow_space: bool = False) -> None:
        nonlocal pos
        start = pos
        skip()
        if pos < len(text) and (text[pos] in "/-" or (allow_comma and text[pos] == ",")):
            pos += 1
        elif not (allow_space and pos > start):
            raise NotRunnable(f"date: separator expected in {text.strip()!r}")

    dow = 255
    save = pos
    first = word()
    if first in ("*", "?") or (first and first[0].isalpha() and any(d.startswith(first[:3]) for d in DAYS)):
        if first == "?":
            ignore = True
        elif first != "*":
            dow = next(v for k, v in DAYS.items() if len(first) >= 3 and k.startswith(first[:3]))
        skip()
        if pos < len(text) and text[pos] == ",":
            pos += 1
    else:
        pos = save
    skip()
    by_name = pos < len(text) and text[pos].isalpha()
    month = field(MONTHS, {"ODD": 13, "EVEN": 14}, 1, 14, "month")
    separator(allow_space=by_name)  # "January 02/2000" (VTS itself wants a separator)
    day = field({}, {"LAST": 32, "ODD": 33, "EVEN": 34}, 1, 34, "day")
    separator(allow_comma=True)
    y = word()
    if y == "*":
        year = 255
    elif y == "?":
        ignore, year = True, 255
    elif y.isdigit():
        n = int(y)
        year = n + 100 if n <= 40 else n if n < 100 else n - 1900
    else:
        raise NotRunnable(f"date: bad year {y!r}")
    if text[pos:].strip():
        raise NotRunnable(f"date: unexpected {text[pos:].strip()!r}")
    return None if ignore else bytes([year, month, day, dow])


def time_value(items: list[Item]) -> bytes:
    text = "".join(item_text(i) for i in items).replace(" ", "").strip("[]()")
    m = re.match(r"([0-9*]+):([0-9*]+):([0-9*]+)(?:\.([0-9*]+))?$", text)
    if not m:
        raise NotRunnable(f"time expected: {text!r}")
    return bytes(255 if g == "*" else int(g or 0) for g in m.groups())


def bits_value(items: list[Item]) -> list[bool]:
    if len(items) == 1 and len(items[0]) == 1 and items[0][0].kind == "oct" and items[0][0].text[0] in "Bb":
        return [c == "1" for c in items[0][0].text[2:-1].replace(" ", "")]
    flat = [t for it in items for t in it if t.text not in "[]{},"]
    if flat and all(norm(t.text) in BOOLS for t in flat):
        return [BOOLS[norm(t.text)] for t in flat]
    raise NotRunnable(f"bit string expected: {', '.join(item_text(i) for i in items)}")


def string_value(items: list[Item]) -> tuple[int, bytes]:
    charset = 0
    if len(items) == 2:
        k = norm(item_text(items[0]).replace(" ", ""))
        if k not in CHARSETS:
            raise NotRunnable(f"character set: {k}")
        charset = CHARSETS[k]
        items = items[1:]
    if len(items) != 1 or len(items[0]) != 1:
        raise NotRunnable(f"string expected: {', '.join(item_text(i) for i in items)}")
    t = items[0][0]
    if t.kind == "str":
        data = unquote(t.text).encode("latin-1") if charset == 5 else unquote(t.text).encode("utf-8")
        return charset, data
    if t.kind == "oct":
        return charset, parse_octets(t.text)
    raise NotRunnable(f"string expected: {t.text}")


# ---- EPICS --------------------------------------------------------------------------------------
class Epics:
    """The values the IUT's EPICS declares (tests/vts/iut.tpi), already encoded.

    Format: VTS's "List of Objects in test device" block; each value is written as the
    application-tagged encoding it stands for: "text" CharacterString, (type, n) ObjectIdentifier,
    {T,F} BitString, 12 Unsigned, -3 or INT:n Integer, 1.5 Real, ENUM:n Enumerated, TRUE/FALSE, NULL,
    [a, b] a list (array), ? any value. Property names are BACnet's (object-name ...)."""

    def __init__(self, path: pathlib.Path | None):
        self.objects: dict[int, dict[str, bytes | None]] = {}
        if path is not None:
            self._load(path)

    def _load(self, path: pathlib.Path) -> None:
        text = path.read_text(encoding="utf-8")
        start = text.find("List of Objects in test device:")
        if start < 0:
            raise ScriptError(f"{path}: no 'List of Objects in test device:'")
        body = text[start:]
        body = body[body.find("{") + 1:]
        for block in re.finditer(r"\{((?:[^{}]|\{[^{}]*\})*)\}", body):
            props: dict[str, bytes | None] = {}
            for m in re.finditer(r"^\s*([a-z][a-z0-9-]*)\s*:\s*(.+?)\s*$", block.group(1), re.M):
                props[norm(m.group(1))] = self._encode(m.group(2))
            oid = props.get("OBJECT-IDENTIFIER")
            if oid:
                self.objects[struct.unpack(">I", oid[1:5])[0]] = props

    def _encode(self, v: str) -> bytes | None:
        v = v.strip()
        if v == "?":
            return None
        if v.startswith("[") and v.endswith("]"):
            inner = v[1:-1].strip()
            parts = [p.strip() for p in re.split(r",\s*(?![^()]*\))(?![^{}]*\})", inner)] if inner else []
            return b"".join(self._encode(p) or b"" for p in parts)
        if v.startswith('"'):
            return w.encode(w.CHARSTRING, v[1:-1])
        m = re.match(r"\(\s*([a-z-]+)\s*,\s*(\d+)\s*\)$", v)
        if m:
            return w.encode(w.OBJECTID, w.objid(OBJECT_TYPES[norm(m.group(1))], int(m.group(2))))
        if v.startswith("{"):
            return w.encode(w.BITSTRING, [BOOLS[norm(b.strip())] for b in v[1:-1].split(",") if b.strip()])
        if v.upper() == "NULL":
            return w.encode(w.NULL, None)
        if v.startswith("ENUM:"):
            return w.encode(w.ENUMERATED, int(v[5:]))
        if v.startswith("INT:"):
            return w.encode(w.INTEGER, int(v[4:]))
        if v in ("TRUE", "FALSE"):
            return w.encode(w.BOOLEAN, v == "TRUE")
        if re.match(r"-\d+$", v):
            return w.encode(w.INTEGER, int(v))
        if re.match(r"\d+$", v):
            return w.encode(w.UNSIGNED, int(v))
        return w.encode(w.REAL, float(v))

    def value(self, obj: int | None, prop: str, index: int | None = None) -> bytes | None:
        if obj is None or obj not in self.objects:
            raise NotRunnable(f"EPICS has no object {decode_objid(obj) if obj is not None else '(none)'}")
        props = self.objects[obj]
        if prop not in props:
            raise NotRunnable(f"EPICS has no {prop} for {decode_objid(obj)}")
        v = props[prop]
        if index is not None and v is not None:
            elems = split_elements(v)
            if index == 0:
                return w.encode(w.UNSIGNED, len(elems))
            if index > len(elems):
                raise NotRunnable(f"EPICS {prop}[{index}] out of range")
            return elems[index - 1]
        return v

    def objid_ref(self, prop: str, ctx) -> int:
        v = self.value(ctx.last_object, prop)
        if v is None or v[0] >> 4 != w.OBJECTID:
            raise NotRunnable(f"EPICS {prop} is not an object identifier")
        return struct.unpack(">I", v[1:5])[0]


def split_elements(buf: bytes) -> list[bytes]:
    out, pos = [], 0
    while pos < len(buf):
        e = w.decode_element(buf, pos)
        end = skip_element(buf, pos, e)
        out.append(buf[pos:end])
        pos = end
    return out


def obj_value(items: list[Item], epics: Epics, ctx) -> int:
    """(type, instance), type, instance, or {ref}."""
    if len(items) == 1:
        it = items[0]
        if is_ref(it):
            return epics.objid_ref(ref_name(it)[0], ctx)
        if it and it[0].text == "(" and it[-1].text == ")":
            return obj_value(split_items(list(it[1:-1])), epics, ctx)
        if len(it) == 1 and it[0].kind == "num":
            return parse_int(it[0].text)
    if len(items) == 2:
        typ = as_int(items[0], OBJECT_TYPES, "object type")
        inst = as_int(items[1], None, "instance")
        return w.objid(typ, inst)
    raise NotRunnable(f"object identifier expected: {', '.join(item_text(i) for i in items)}")


# ---- packets ------------------------------------------------------------------------------------
@dataclasses.dataclass
class Received:
    """A datagram from the IUT, decoded."""
    data: bytes
    broadcast: bool        # Original-Broadcast-NPDU (or Forwarded)
    npdu: w.Npdu | None
    apdu: bytes
    bvlc_function: int


def decode_datagram(data: bytes) -> Received:
    if len(data) < 4 or data[0] != 0x81:
        return Received(data, False, None, b"", -1)
    f = data[1]
    body = data[4:]
    if f == w.BVLC_FORWARDED:
        body = body[6:]
    if f in (w.BVLC_UNICAST, w.BVLC_BROADCAST, w.BVLC_FORWARDED, w.BVLC_DISTRIBUTE):
        try:
            n, apdu = w.decode_npdu(body)
        except (ValueError, IndexError, struct.error):
            return Received(data, f != w.BVLC_UNICAST, None, b"", f)
        return Received(data, f != w.BVLC_UNICAST, n, apdu if n.network_message is None else b"", f)
    return Received(data, False, None, b"", f)


@dataclasses.dataclass
class Ctx:
    """What {Property} refers to: the object identifier named last in the packet and, for an
    array, the array index that followed the last property identifier (VTS: execObjID and the
    index of the request)."""
    last_object: int | None = None
    last_property: int | None = None
    array_index: int | None = None
    after_property: bool = False


@dataclasses.dataclass
class EpicsRef:
    data: bytes | None   # the encoded value, None: '?'
    name: str


PDU_TEXT = ["ConfirmedRequest", "UnconfirmedRequest", "SimpleAck", "ComplexAck", "SegmentAck", "Error", "Reject",
            "Abort"]


class Executor:
    def __init__(self, transport, epics: Epics, overrides: dict[str, str], verbose: bool = False):
        self.t = transport
        self.epics = epics
        self.overrides = overrides
        self.verbose = verbose
        self.invoke_id = 0
        self.last_invoke: int | None = None
        self.assigned: dict[str, str] = {}  # >> VAR: kept for the script's later tests

    def log(self, msg: str) -> None:
        if self.verbose:
            print("    " + msg)

    # ---- one test ----
    def run(self, test: vtsscript.Test) -> None:
        env = Env(test.variables, self.overrides)
        env.vars.update(self.assigned)
        for st in test.statements:
            if st.kind == "wait":
                ms = as_int(env.items(st.wait_ms)[0], None, "wait time")
                self.log(f"WAIT {ms} ms")
                self.t.wait(ms)
            elif st.kind in ("check", "make", "assign"):
                raise NotRunnable(f"{st.kind.upper()} (operator action) at line {st.line}")
            elif st.kind == "send":
                for step in st.steps:
                    if len(step.alternatives) != 1:
                        raise NotRunnable("SEND ... OR")
                    p = step.alternatives[0]
                    if p.delay_ms:
                        self.t.wait(p.delay_ms)
                    self.send(p, env)
            else:
                self.expect(st, env)

    # ---- SEND ----
    def send(self, p: vtsscript.Packet, env: Env) -> None:
        params = {q.key: q for q in p.params if q.key not in DATA_KEYWORDS}
        pdu_p = params.get("PDU")
        if pdu_p is None:
            raise NotRunnable(f"SEND without PDU (line {p.line}): link/network layer packets")
        for k in ("BVLCI", "MESSAGE", "NETWORK", "NLDATA", "NL", "DER"):
            if k in params:
                raise NotRunnable(f"SEND {k} (line {p.line})")
        pdu = self.pdu_type(pdu_p.value)
        ctx = Ctx()
        data = self.encode_data(p.params, env, ctx)
        apdu = bytearray()

        def invoke_param() -> int:
            return as_int(env.items(params["INVOKEID"].value)[0]) if "INVOKEID" in params else 0

        if pdu == w.PDU_CONFIRMED:
            service = self.service(env, params, confirmed=True)
            if "INVOKEID" in params:
                invoke = invoke_param()
            else:
                self.invoke_id = (self.invoke_id + 1) & 0xFF
                invoke = self.invoke_id
            self.last_invoke = invoke
            segresp = "SEGRESP" in params and BOOLS.get(norm(params["SEGRESP"].value), False)
            maxresp = as_int(env.items(params["MAXRESP"].value)[0]) if "MAXRESP" in params else 1476
            if "SEGMSG" in params or "MOREFOLLOWS" in params:
                raise NotRunnable("segmented requests")
            apdu += bytes([0x02 if segresp else 0x00, w.max_apdu_code(maxresp), invoke, service])
        elif pdu == w.PDU_UNCONFIRMED:
            apdu += bytes([0x10, self.service(env, params, confirmed=False)])
        elif pdu == w.PDU_SIMPLEACK:
            apdu += bytes([0x20, invoke_param(), self.service(env, params, confirmed=True)])
        elif pdu == w.PDU_COMPLEXACK:
            apdu += bytes([0x30, invoke_param(), self.service(env, params, confirmed=True)])
        elif pdu == w.PDU_ERROR:
            apdu += bytes([0x50, invoke_param(), self.service(env, params, confirmed=True, key="ERROR-CHOICE")])
        else:
            raise NotRunnable(f"SEND PDU {pdu_p.value}")
        apdu += data
        npdu = w.Npdu(expecting_reply=pdu == w.PDU_CONFIRMED)
        broadcast = False
        dtext = address(env, params["DA"].value) if "DA" in params else "IUT"
        if dtext in ("BROADCAST", "LOCALBROADCAST", "LOCAL-BROADCAST"):
            broadcast = True
        elif dtext in ("GLOBALBROADCAST", "GLOBAL-BROADCAST"):
            broadcast = True
            npdu.dnet = 0xFFFF
        elif dtext != "IUT":
            raise NotRunnable(f"SEND DA = {params['DA'].value}")
        for k, attr in (("DNET", "dnet"), ("SNET", "snet")):
            if k in params:
                setattr(npdu, attr, as_int(env.items(params[k].value)[0]))
        for k, attr in (("DADR", "dadr"), ("SADR", "sadr")):
            if k in params:
                setattr(npdu, attr, parse_octets(env.items(params[k].value)[0][0].text))
        if "HOPCOUNT" in params:
            npdu.hop_count = as_int(env.items(params["HOPCOUNT"].value)[0])
        datagram = w.bvlc(w.BVLC_BROADCAST if broadcast else w.BVLC_UNICAST, w.encode_npdu(npdu) + bytes(apdu))
        self.log(f"SEND line {p.line}: {'broadcast' if broadcast else 'unicast'} {datagram.hex()}")
        self.t.send(datagram, broadcast)

    @staticmethod
    def pdu_type(text: str) -> int:
        k = norm(text.strip()).replace("-", "")
        if k not in w.PDU_NAMES:
            raise NotRunnable(f"PDU {text}")
        return w.PDU_NAMES[k]

    @staticmethod
    def service(env: Env, params, confirmed: bool, key: str = "SERVICE") -> int:
        q = params.get(key) or (params.get("SERVICE") if key != "SERVICE" else None)
        if q is None:
            raise NotRunnable(f"{key} missing")
        return as_int(env.items(q.value)[0], CONFIRMED if confirmed else UNCONFIRMED, "service")

    @staticmethod
    def leading_tag(items: list[Item], min_rest: int = 1) -> tuple[int | None, list[Item]]:
        """[tag,] value...: a leading plain integer is the context tag when at least `min_rest`
        items follow it."""
        if len(items) > min_rest and len(items[0]) == 1 and items[0][0].kind == "num" \
                and not re.search(r"[.eE]", items[0][0].text):
            return parse_int(items[0][0].text), items[1:]
        return None, items

    def data_value(self, key: str, q: vtsscript.Param, env: Env, ctx: Ctx):
        """(application type, context tag, value) of a data parameter; value None: any value,
        EpicsRef: the encoding from the EPICS."""
        kind = DATA_KEYWORDS[key]
        items = env.items(q.value) if q.value else []
        if kind == w.NULL:
            return w.NULL, (as_int(items[0]) if items and items[0] else None), None
        if kind == "device":
            tag, rest = self.leading_tag(items)
            return w.OBJECTID, tag, w.objid(8, as_int(rest[0]))
        if kind == "property":
            tag, rest = self.leading_tag(items)
            if is_wild(rest[0]):
                return w.ENUMERATED, tag, None
            return w.ENUMERATED, tag, as_int(rest[0], PROPERTIES, "property")
        if kind == w.OBJECTID:
            if len(items) == 3:
                tag, rest = parse_int(items[0][0].text), items[1:]
            elif len(items) == 2 and len(items[0]) == 1 and items[0][0].kind == "num" and \
                    not (len(items[1]) == 1 and items[1][0].kind == "num"):
                tag, rest = parse_int(items[0][0].text), items[1:]
            else:
                tag, rest = None, items
            if len(rest) == 1 and is_wild(rest[0]):
                return w.OBJECTID, tag, None
            v = obj_value(rest, self.epics, ctx)
            ctx.last_object = v
            return w.OBJECTID, tag, v
        if kind in (w.CHARSTRING, w.BITSTRING, w.DATE, w.TIME):
            tag = None
            if len(items) >= 2 and len(items[0]) == 1 and items[0][0].kind == "num":
                tag, items = parse_int(items[0][0].text), items[1:]
            if len(items) == 1 and is_ref(items[0]):
                return kind, tag, self.epics_value(items[0], ctx)
            if len(items) == 1 and is_wild(items[0]):
                return kind, tag, None
            if kind == w.CHARSTRING:
                return kind, tag, string_value(items)
            if kind == w.BITSTRING:
                return kind, tag, bits_value(items)
            if kind == w.DATE:
                return kind, tag, date_value(items)
            return kind, tag, time_value(items)
        if kind == w.OCTETSTRING:
            tag, rest = self.leading_tag(items)
            if is_wild(rest[0]):
                return kind, tag, None
            if is_ref(rest[0]):
                return kind, tag, self.epics_value(rest[0], ctx)
            return kind, tag, parse_octets(rest[0][0].text)
        if kind in (w.UNSIGNED, w.INTEGER, w.ENUMERATED, w.REAL, w.DOUBLE, w.BOOLEAN):
            tag, rest = self.leading_tag(items)
            if len(rest) != 1:
                raise NotRunnable(f"{key} = {q.value}")
            if is_ref(rest[0]):
                return kind, tag, self.epics_value(rest[0], ctx)
            if is_wild(rest[0]):
                return kind, tag, None
            if kind == w.BOOLEAN:
                k = norm(item_text(rest[0]))
                if k in ("0", "1"):
                    return kind, tag, k == "1"
                if k not in BOOLS:
                    raise NotRunnable(f"boolean expected: {k}")
                return kind, tag, BOOLS[k]
            if kind in (w.REAL, w.DOUBLE):
                return kind, tag, as_float(rest[0])
            return kind, tag, as_int(rest[0])
        raise NotRunnable(f"data keyword {key}")

    def epics_value(self, it: Item, ctx: Ctx) -> EpicsRef:
        prop, index = ref_name(it)
        if index is None and PROPERTIES.get(prop) == ctx.last_property:
            index = ctx.array_index  # {Object-List} in the answer to Object-List[3]
        return EpicsRef(self.epics.value(ctx.last_object, prop, index), item_text(it))

    @staticmethod
    def note(ctx: Ctx, key: str, app: int, tag: int | None, value) -> None:
        """Track the property and array index of a request or ack for {Property}."""
        if DATA_KEYWORDS.get(key) == "property":
            ctx.after_property, ctx.array_index = True, None
            ctx.last_property = value if isinstance(value, int) else None
        elif ctx.after_property and app == w.UNSIGNED and tag is not None and isinstance(value, int):
            ctx.array_index, ctx.after_property = value, False
        else:
            ctx.after_property = False

    def encode_data(self, params: list[vtsscript.Param], env: Env, ctx: Ctx) -> bytes:
        out = bytearray()
        for q in params:
            kind = DATA_KEYWORDS.get(q.key)
            if kind is None:
                continue
            if kind == "open":
                out += w.opening(as_int(env.items(q.value)[0]))
            elif kind == "close":
                out += w.closing(as_int(env.items(q.value)[0]))
            elif kind == "al":
                items = env.items(q.value)
                if len(items) == 1 and is_ref(items[0]):
                    v = self.epics_value(items[0], ctx)
                    if v.data is None:
                        raise NotRunnable(f"EPICS value of {v.name} is '?'")
                    out += v.data
                else:
                    out += parse_octets(items[0][0].text)
            elif kind == "any":
                raise NotRunnable("SEND ANY")
            else:
                app, tag, value = self.data_value(q.key, q, env, ctx)
                self.note(ctx, q.key, app, tag, value)
                if isinstance(value, EpicsRef):
                    if value.data is None:
                        raise NotRunnable(f"EPICS value of {value.name} is '?'")
                    out += value.data if tag is None else retag(value.data, tag)
                elif value is None and app != w.NULL:
                    raise NotRunnable(f"SEND {q.key} without a value (line {q.line})")
                else:
                    out += w.encode(app, value, tag)
        return bytes(out)

    # ---- EXPECT ----
    def expect(self, st: vtsscript.Statement, env: Env) -> None:
        first_delay = st.steps[0].alternatives[0].delay_ms
        for step in st.steps:
            delay = step.alternatives[0].delay_ms or first_delay or DEFAULT_EXPECT_MS
            negate = all(a.negate for a in step.alternatives)
            deadline = self.t.now() + delay
            reasons: list[str] = []
            matched = False
            while not matched:
                pkt = self.t.receive(deadline)
                if pkt is None:
                    break
                for alt in step.alternatives:
                    try:
                        self.match(alt, pkt, env)
                    except TestFailed as e:
                        reasons.append(f"line {e.line or alt.line}: {e}")
                        continue
                    matched = True
                    self.log(f"EXPECT line {alt.line}: matched {pkt.data.hex()}")
                    break
                if not matched:
                    self.log(f"EXPECT: no match for {pkt.data.hex()}: {reasons[-len(step.alternatives):]}")
            if negate:
                if matched:
                    raise TestFailed("a packet arrived that EXPECT NOT excludes", step.alternatives[0].line)
                continue
            if not matched:
                why = "; ".join(dict.fromkeys(reasons)) if reasons else "nothing received"
                raise TestFailed(f"no matching packet within {delay} ms ({why})", step.alternatives[0].line)

    def match(self, p: vtsscript.Packet, pkt: Received, env: Env) -> None:
        params = {q.key: q for q in p.params if q.key not in DATA_KEYWORDS}
        if pkt.npdu is None:
            if "PDU" in params:
                raise TestFailed("not an APDU")
            raise NotRunnable(f"EXPECT of a link/network layer packet (line {p.line})")
        for k in ("BVLCI", "MESSAGE", "NETWORK"):
            if k in params:
                raise NotRunnable(f"EXPECT {k} (line {p.line})")
        for k, actual in (("DNET", pkt.npdu.dnet), ("SNET", pkt.npdu.snet)):
            if k in params:
                want_net = as_int(env.items(params[k].value)[0])
                if actual != want_net:
                    raise TestFailed(f"{k} {actual}, expected {want_net}", params[k].line)
        for k, actual in (("DADR", pkt.npdu.dadr), ("SADR", pkt.npdu.sadr)):
            if k in params:
                it = env.items(params[k].value)[0]
                want_adr = b"" if norm(item_text(it)) in ("BROADCAST", "NULL") else parse_octets(it[0].text)
                if actual != want_adr:
                    raise TestFailed(f"{k} {actual.hex()}, expected {want_adr.hex()}", params[k].line)
        if "DA" in params:
            d = address(env, params["DA"].value)
            glob = d in ("GLOBALBROADCAST", "GLOBAL-BROADCAST")
            local = d in ("BROADCAST", "LOCALBROADCAST", "LOCAL-BROADCAST")
            if (glob or local) != pkt.broadcast:
                raise TestFailed(f"DA: expected {d}, the packet was {'broadcast' if pkt.broadcast else 'unicast'}")
            if glob != (pkt.npdu.dnet == 0xFFFF):
                raise TestFailed(f"DA: expected {d}, the packet had DNET {pkt.npdu.dnet}")
        if "SA" in params:
            s = address(env, params["SA"].value)
            if s != "IUT":
                raise TestFailed(f"SA = {params['SA'].value}: the packet came from the IUT")
        if pkt.npdu.snet is not None and "SNET" not in params:
            raise TestFailed("routed packet (SNET)")
        a = pkt.apdu
        if not a:
            raise TestFailed("empty APDU")
        pdu = a[0] >> 4
        if "PDU" in params:
            want = self.pdu_type(params["PDU"].value)
            if want != pdu:
                raise TestFailed(f"PDU {pdu_summary(a)}, expected {params['PDU'].value}")
        if pdu == w.PDU_CONFIRMED:
            if a[0] & 0x08:
                raise TestFailed("segmented request")
            self.cmp_header(params, "INVOKEID", a[2], env)
            self.cmp_service(params, "SERVICE", a[3], env, True)
            pos = 4
        elif pdu == w.PDU_UNCONFIRMED:
            self.cmp_service(params, "SERVICE", a[1], env, False)
            pos = 2
        elif pdu in (w.PDU_SIMPLEACK, w.PDU_COMPLEXACK, w.PDU_ERROR):
            if pdu == w.PDU_COMPLEXACK and a[0] & 0x08:
                raise TestFailed("segmented ComplexAck")
            self.cmp_invoke(params, a[1], env)
            key = "ERROR-CHOICE" if pdu == w.PDU_ERROR and "ERROR-CHOICE" in params else "SERVICE"
            self.cmp_service(params, key, a[2], env, True)
            pos = 3
        elif pdu in (w.PDU_REJECT, w.PDU_ABORT):
            self.cmp_invoke(params, a[1], env)
            table, keys = (REJECTS, ("REJECT-REASON", "REJECTREASON")) if pdu == w.PDU_REJECT \
                else (ABORTS, ("ABORT-REASON", "ABORTREASON"))
            for k in keys:
                if k in params:
                    want_r = as_int(env.items(params[k].value)[0], table, "reason")
                    if want_r != a[2]:
                        raise TestFailed(f"{k.lower()} {a[2]}, expected {want_r}", params[k].line)
            if pdu == w.PDU_ABORT and "SERVER" in params and BOOLS[norm(params["SERVER"].value)] != bool(a[0] & 1):
                raise TestFailed("abort: SERVER flag")
            pos = 3
        else:
            raise TestFailed("SegmentAck")
        self.match_data(p.params, a, pos, env)

    @staticmethod
    def cmp_header(params, key, actual, env) -> None:
        if key in params:
            q = params[key]
            v = as_int(env.items(q.value)[0])
            if not compare(q.op, actual, v):
                raise TestFailed(f"{key} {actual}, expected {q.op} {v}", q.line)

    def cmp_invoke(self, params, invoke, env) -> None:
        if "INVOKEID" in params:
            self.cmp_header(params, "INVOKEID", invoke, env)
        elif self.last_invoke is not None and invoke != self.last_invoke:
            raise TestFailed(f"invoke ID {invoke}, the request had {self.last_invoke}")

    @staticmethod
    def cmp_service(params, key, actual, env, confirmed) -> None:
        if key in params:
            q = params[key]
            v = as_int(env.items(q.value)[0], CONFIRMED if confirmed else UNCONFIRMED, "service")
            if v != actual:
                table = names.CONFIRMED_SERVICES if confirmed else names.UNCONFIRMED_SERVICES
                got = table[actual] if actual < len(table) else actual
                raise TestFailed(f"service {got}, expected {q.value}", q.line)

    def match_data(self, params: list[vtsscript.Param], a: bytes, pos: int, env: Env) -> None:
        ctx = Ctx()
        for q in params:
            kind = DATA_KEYWORDS.get(q.key)
            if kind is None:
                continue
            try:
                pos = self.match_one(q, kind, a, pos, env, ctx)
            except TestFailed as e:
                if not e.line:
                    e.line = q.line
                raise
            except (ValueError, IndexError, struct.error) as e:
                raise TestFailed(f"{q.key}: {e}", q.line) from None
        if pos != len(a):
            raise TestFailed(f"additional application data not matched: {a[pos:].hex()}")

    def match_one(self, q, kind, a: bytes, pos: int, env: Env, ctx: Ctx) -> int:
        if kind == "any":
            start = pos
            if pos < len(a):
                e = w.decode_element(a, pos)
                if e.kind != "close":
                    pos = skip_element(a, pos, e)
            if q.op == ">>":
                self.assign(env, q.value, "X'" + a[start:pos].hex() + "'")
            return pos
        if kind == "al":
            items = env.items(q.value)
            if len(items) == 1 and is_ref(items[0]):
                ref = self.epics_value(items[0], ctx)
                if ref.data is None:  # '?' in the EPICS: any one element
                    return skip_element(a, pos, w.decode_element(a, pos))
                got = a[pos:pos + len(ref.data)]
                if (got == ref.data) != (q.op != "!="):
                    raise TestFailed(f"{ref.name}: got {a[pos:].hex()}, EPICS {ref.data.hex()}")
                return pos + len(ref.data)
            want = parse_octets(items[0][0].text)
            if q.op == "!=":  # "not this value": the next element, whatever its length
                end = skip_element(a, pos, w.decode_element(a, pos))
                if a[pos:end] == want:
                    raise TestFailed(f"AL {a[pos:end].hex()} != {want.hex()} failed")
                return end
            got = a[pos:pos + len(want)]
            if got != want:
                raise TestFailed(f"AL {a[pos:].hex()}, expected {want.hex()}")
            return pos + len(want)
        e = w.decode_element(a, pos)
        if kind in ("open", "close"):
            n = as_int(env.items(q.value)[0])
            if e.kind != kind or e.number != n:
                raise TestFailed(f"{'opening' if kind == 'open' else 'closing'} tag {n} expected, found {describe(e)}")
            return e.end
        if e.kind != "value":
            raise TestFailed(f"{q.key} expected, found {describe(e)}")
        app = w.OBJECTID if kind == "device" else w.ENUMERATED if kind == "property" else kind
        if q.op == ">>":
            want_tag, want = (e.number if e.context else None), None
        else:
            _, want_tag, want = self.data_value(q.key, q, env, ctx)
        if want_tag is None:
            if e.context or e.number != app:
                raise TestFailed(f"{q.key}: application {w.APP_NAMES[app]} expected, found {describe(e)}")
        elif not e.context or e.number != want_tag:
            raise TestFailed(f"{q.key}: context tag {want_tag} expected, found {describe(e)}")
        got = w.decode_value(app, e)
        if app == w.OBJECTID:
            ctx.last_object = got
        self.note(ctx, q.key, app, e.number if e.context else None, got)
        if q.op == ">>":
            self.assign(env, q.value, value_text(app, got))
            return e.end
        if want is None:
            return e.end
        if isinstance(want, EpicsRef):
            if want.data is None:
                return e.end
            ref = w.decode_element(want.data, 0)
            if app == w.BOOLEAN and not e.context:
                same = e.lvt == ref.lvt
            else:
                same = e.data == ref.data
            if ref.context or ref.number != app:
                same = False
            if same != (q.op != "!="):
                raise TestFailed(f"{q.key}: {value_text(app, got)}, EPICS {want.name} is {want.data.hex()}")
            return e.end
        if app in (w.REAL, w.DOUBLE) and q.op == "=":
            ok = got == want or (math.isnan(got) and math.isnan(want)) or (app == w.REAL and w.real_equal(got, want))
        elif app == w.BITSTRING:
            ok = compare(q.op, list(got), list(want))
        else:
            ok = compare(q.op, got, want)
        if not ok:
            raise TestFailed(f"{q.key}: {value_text(app, got)}, expected {q.op} {value_text(app, want)}")
        return e.end

    def assign(self, env: Env, name: str, text: str) -> None:
        n = norm(name.strip())
        env.vars[n] = text
        self.assigned[n] = text
        self.log(f"{n} := {text}")


def pdu_summary(a: bytes) -> str:
    """PDU type, and for Error/Reject/Abort what it says."""
    pdu = a[0] >> 4
    text = PDU_TEXT[pdu] if pdu < 8 else str(pdu)
    try:
        if pdu == w.PDU_ERROR:
            e1 = w.decode_element(a, 3)
            if e1.kind == "open":  # services with a constructed error (WPM, CreateObject ...)
                e1 = w.decode_element(a, e1.end)
            e2 = w.decode_element(a, e1.end)
            cls, code = w.decode_value(w.ENUMERATED, e1), w.decode_value(w.ENUMERATED, e2)
            text += f" {names.ERROR_CLASSES[cls] if cls < len(names.ERROR_CLASSES) else cls}/" \
                    f"{names.ERROR_CODES[code] if code < len(names.ERROR_CODES) else code}"
        elif pdu == w.PDU_REJECT:
            text += f" {names.REJECT_REASONS[a[2]] if a[2] < len(names.REJECT_REASONS) else a[2]}"
        elif pdu == w.PDU_ABORT:
            text += f" {names.ABORT_REASONS[a[2]] if a[2] < len(names.ABORT_REASONS) else a[2]}"
    except (ValueError, IndexError, struct.error):
        pass
    return text


def retag(encoded: bytes, tag: int) -> bytes:
    e = w.decode_element(encoded, 0)
    if e.number == w.BOOLEAN and not e.context:
        return w.tag_header(tag, True, 1) + bytes([e.lvt])
    return w.tag_header(tag, True, len(e.data)) + e.data


def skip_element(a: bytes, pos: int, e: w.Element) -> int:
    if e.kind != "open":
        return e.end
    depth = 0
    while True:
        e = w.decode_element(a, pos)
        depth += 1 if e.kind == "open" else -1 if e.kind == "close" else 0
        pos = e.end
        if depth == 0:
            return pos


def compare(op: str, a, b) -> bool:
    if op == "=":
        return a == b
    if op == "!=":
        return a != b
    if op == "<":
        return a < b
    if op == ">":
        return a > b
    if op == "<=":
        return a <= b
    if op == ">=":
        return a >= b
    raise NotRunnable(f"operator {op}")


def describe(e: w.Element) -> str:
    if e.kind == "open":
        return f"opening tag {e.number}"
    if e.kind == "close":
        return f"closing tag {e.number}"
    if e.context:
        return f"context tag {e.number} ({e.data.hex()})"
    if e.number < 13:
        return f"{w.APP_NAMES[e.number]} {value_text(e.number, w.decode_value(e.number, e))}"
    return f"application tag {e.number} ({e.data.hex()})"


def value_text(app: int, v) -> str:
    if app == w.OBJECTID and isinstance(v, int):
        return decode_objid(v)
    if app == w.CHARSTRING and isinstance(v, tuple):
        return '"' + v[1].decode("utf-8", "replace") + '"'
    if isinstance(v, bytes):
        return "X'" + v.hex() + "'"
    if app == w.BITSTRING:
        return "B'" + "".join("1" if b else "0" for b in v) + "'"
    return repr(v)


# ---- transports -------------------------------------------------------------------------------
class HostIut:
    """bacnet_vts_iut over a pipe: the rto5s stack in virtual time (protocol: see the program)."""

    def __init__(self, exe: str):
        self.p = subprocess.Popen([str(pathlib.Path(exe).resolve())], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, text=True, bufsize=1)
        self.queue: list[Received] = []
        self.time = 0
        self.cmd("run 0")

    def cmd(self, line: str) -> None:
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        while True:
            r = self.p.stdout.readline()
            if not r:
                raise RuntimeError("the IUT ended")
            parts = r.split()
            if parts[0] == "ok":
                self.time = int(parts[1])
                return
            if parts[0] == "tx":
                self.queue.append(decode_datagram(bytes.fromhex(parts[2])))
            elif parts[0] != "log":
                raise RuntimeError(f"IUT: {r.strip()}")

    def now(self) -> int:
        return self.time

    def send(self, data: bytes, broadcast: bool) -> None:
        self.cmd(f"rx {'b' if broadcast else 'u'} {data.hex()}")

    def receive(self, deadline: int) -> Received | None:
        while not self.queue and self.time < deadline:
            self.cmd(f"run {deadline - self.time}")
        return self.queue.pop(0) if self.queue else None

    def wait(self, ms: int) -> None:
        end = self.time + ms
        while self.time < end:
            self.cmd(f"run {end - self.time}")
            self.queue.clear()
        self.queue.clear()

    def flush(self) -> None:
        self.queue.clear()

    def restart(self) -> None:
        self.cmd("restart")
        self.queue.clear()

    def close(self) -> None:
        try:
            self.p.stdin.close()
            self.p.wait(5)
        except (OSError, subprocess.TimeoutExpired):
            self.p.kill()


class UdpIut:
    """A device on the network (Renode over TAP, the FCU): real time."""

    def __init__(self, device: str, local: str, broadcast: str):
        self.device, self.broadcast = device, broadcast
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        self.s.bind((local, 47808))
        self.queue: list[Received] = []
        self.t0 = time.monotonic()

    def now(self) -> int:
        return int((time.monotonic() - self.t0) * 1000)

    def send(self, data: bytes, broadcast: bool) -> None:
        self.s.sendto(data, (self.broadcast if broadcast else self.device, 47808))

    def _poll(self, timeout: float) -> None:
        self.s.settimeout(max(timeout, 0.001))
        try:
            data, src = self.s.recvfrom(1600)
        except (socket.timeout, BlockingIOError):
            return
        if src[0] == self.device:
            self.queue.append(decode_datagram(data))

    def receive(self, deadline: int) -> Received | None:
        while not self.queue and self.now() < deadline:
            self._poll((deadline - self.now()) / 1000)
        return self.queue.pop(0) if self.queue else None

    def wait(self, ms: int) -> None:
        end = self.now() + ms
        while self.now() < end:
            self._poll((end - self.now()) / 1000)
        self.queue.clear()

    def flush(self) -> None:
        self._poll(0.05)
        self.queue.clear()

    def restart(self) -> None:
        self.flush()

    def close(self) -> None:
        self.s.close()


# ---- catalog and main -------------------------------------------------------------------------
@dataclasses.dataclass
class Entry:
    script: str
    test: str
    status: str      # run | na | open
    reason: str


def load_catalog(path: pathlib.Path) -> dict[tuple[str, str], Entry]:
    out: dict[tuple[str, str], Entry] = {}
    for n, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        parts = line.split("\t")
        if len(parts) < 3:
            raise SystemExit(f"{path}:{n}: script<TAB>test<TAB>status[<TAB>reason] expected")
        e = Entry(parts[0], parts[1], parts[2], parts[3] if len(parts) > 3 else "")
        out[(e.script, e.test)] = e
    return out


def load_overrides(path: pathlib.Path | None) -> dict[str, dict[str, str]]:
    """script (or *) -> variable -> value (tests/vts/overrides.tsv)."""
    out: dict[str, dict[str, str]] = {}
    if path is None:
        return out
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        script, var, value = line.split("\t", 2)
        out.setdefault(script, {})[norm(var)] = value
    return out


def test_keys(tests: list[vtsscript.Test]) -> list[str]:
    """The catalog key of each test: its number, and where a script repeats a number (several
    scripts do), the number with the line of the TEST statement."""
    ids = [t.id for t in tests]
    return [t.id if ids.count(t.id) == 1 else f"{t.id}@{t.line}" for t in tests]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    here = pathlib.Path(__file__).resolve().parents[3]
    ap.add_argument("--scripts", type=pathlib.Path, default=here / "third_party/vts/scripts")
    ap.add_argument("--config", type=pathlib.Path, default=here / "tests/vts/config.vts")
    ap.add_argument("--epics", type=pathlib.Path, default=here / "tests/vts/iut.tpi")
    ap.add_argument("--overrides", type=pathlib.Path, default=here / "tests/vts/overrides.tsv")
    ap.add_argument("--catalog", type=pathlib.Path)
    ap.add_argument("--iut-exe")
    ap.add_argument("--udp", metavar="DEVICE_IP")
    ap.add_argument("--local", default="0.0.0.0")
    ap.add_argument("--broadcast", default="255.255.255.255")
    ap.add_argument("--only", action="append", default=[], help="script path relative to --scripts")
    ap.add_argument("--test", action="append", default=[], help="test number, e.g. #1a")
    ap.add_argument("--write-catalog", type=pathlib.Path, help="write the results as a catalog")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    catalog = load_catalog(args.catalog) if args.catalog else {}
    overrides = load_overrides(args.overrides if args.overrides and args.overrides.exists() else None)
    epics = Epics(args.epics if args.epics and args.epics.exists() else None)
    if args.iut_exe:
        transport = HostIut(args.iut_exe)
    elif args.udp:
        transport = UdpIut(args.udp, args.local, args.broadcast)
    else:
        ap.error("--iut-exe or --udp")
    files = sorted(f for f in args.scripts.rglob("*") if f.suffix.lower() == ".vts" and f.name != "config.vts")
    if args.only:
        files = [f for f in files if f.relative_to(args.scripts).as_posix() in args.only]
    results: list[tuple[str, str, str, str]] = []
    counts = {"pass": 0, "fail": 0, "na": 0, "error": 0, "skip": 0}
    bad = []
    try:
        for f in files:
            rel = f.relative_to(args.scripts).as_posix()
            entry = catalog.get((rel, "*"))
            if entry is not None and entry.status == "na":
                counts["skip"] += 1
                results.append((rel, "*", "na", entry.reason))
                continue
            try:
                script = vtsscript.parse(f, {"config.vts": args.config})
            except ScriptError as e:
                results.append((rel, "*", "error", f"script does not parse: {e}"))
                print(f"[ERR ] {rel} * - script does not parse: {e}")
                counts["error"] += 1
                if catalog:
                    bad.append(f"{rel}: does not parse ({e}) and the catalog does not say why")
                continue
            ov = dict(overrides.get("*", {}))
            ov.update(overrides.get(rel, {}))
            # The tests of a script build on each other (a subscription, a written value), as in
            # VTS: one IUT, and one executor (invoke IDs, variables assigned with >>) per script.
            transport.restart()
            ex = Executor(transport, epics, ov, args.verbose)
            for test, key in zip(script.tests, test_keys(script.tests)):
                if args.test and test.id not in args.test:
                    continue
                entry = catalog.get((rel, key))
                try:
                    ex.run(test)
                    status, why = "pass", ""
                except TestFailed as e:
                    status, why = "fail", f"line {e.line}: {e}"
                except NotRunnable as e:
                    status, why = "na", str(e)
                if entry is not None and entry.status == "na":
                    # Run anyway, result ignored: the following tests start from the state this
                    # one leaves (a written value, a relinquished priority), as they do in VTS.
                    counts["skip"] += 1
                    results.append((rel, key, "na", entry.reason))
                    if status == "pass":
                        bad.append(f"{rel} {key}: passes now - mark it 'run' in the catalog")
                    if args.verbose:
                        print(f"[NA  ] {rel} {key} {test.title[:60]} - {entry.reason}")
                    continue
                print(f"[{status.upper():4}] {rel} {key} {test.title[:60]}" + (f" - {why}" if why else ""))
                counts[status] += 1
                results.append((rel, key, status, why))
                if catalog:
                    want = entry.status if entry else "open"
                    if want == "run" and status != "pass":
                        bad.append(f"{rel} {key}: {status} ({why})")
                    elif entry is None:
                        bad.append(f"{rel} {key}: not in the catalog ({status}: {why})")
                    elif want == "open" and status == "pass":
                        bad.append(f"{rel} {key}: passes now - mark it 'run' in the catalog")
    finally:
        transport.close()
    if args.write_catalog:
        lines = ["# script\ttest\tstatus (run: must pass, na: not applicable, open: fails, to do)\treason"]
        for rel, tid, status, why in results:
            st = {"pass": "run", "na": "na", "fail": "open", "error": "na"}[status]
            lines.append(f"{rel}\t{tid}\t{st}\t{why}")
        args.write_catalog.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    print(f"=> {counts['pass']} passed, {counts['fail']} failed, {counts['na']} not runnable, "
          f"{counts['skip']} not applicable (catalog), {counts['error']} scripts do not parse")
    for b in bad:
        print("!! " + b)
    if catalog:
        return 1 if bad else 0
    return 1 if counts["fail"] else 0


if __name__ == "__main__":
    sys.exit(main())
