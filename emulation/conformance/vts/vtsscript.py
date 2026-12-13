# SPDX-License-Identifier: EUPL-1.2
"""The script language of the BACnet Visual Test Shell (VTS 3), parsed without the program.

VTS (https://sourceforge.net/projects/vts/, public domain) runs .vts scripts: SETUP variables,
SECTIONs of TESTs, each a chain of SEND and EXPECT packets (with AND/OR), WAIT, CHECK and MAKE
(operator prompts). This module follows VTS 3.5.5's ScriptDocument.cpp / ScriptScanner:

  - ';' starts a comment, '--' starts a description (both ignored here)
  - keywords are case-insensitive, '_' and '-' are the same character
  - NAME = value outside a packet defines a variable (the value is text, resolved at use)
  - SEND [AFTER ms] ( ... ) [AND [AFTER ms] ( ... )]*
    EXPECT [BEFORE ms] [NOT] ( ... ) [AND|OR [BEFORE ms] [NOT] ( ... )]*
    OR adds an alternative to the packet before it, AND appends the next packet of a sequence
  - WAIT ms, DEPENDENCIES/REFERENCE text, INCLUDE "file"

The executor (vts.py) gives the packets their meaning.
"""
from __future__ import annotations

import dataclasses
import pathlib
import re


class ScriptError(Exception):
    def __init__(self, message: str, file: pathlib.Path | None = None, line: int = 0):
        super().__init__(f"{file.name if file else '?'}:{line}: {message}" if line else message)
        self.file, self.line = file, line


def norm(word: str) -> str:
    """Keyword form: upper case, '_' -> '-'."""
    return word.upper().replace("_", "-")


@dataclasses.dataclass
class Param:
    key: str          # normalized keyword (PDU, SERVICE, OBJECT, OPENTAG, AL ...)
    op: str           # = != < > <= >= or >> (assign)
    value: str        # raw text after the operator
    line: int


@dataclasses.dataclass
class Packet:
    kind: str                 # "send" or "expect"
    params: list[Param]
    delay_ms: int | None      # AFTER/BEFORE; None: default
    negate: bool              # EXPECT NOT
    line: int


@dataclasses.dataclass
class PacketStep:
    """One position of a SEND/EXPECT chain: alternatives (OR) of which one must match."""
    alternatives: list[Packet]


@dataclasses.dataclass
class Statement:
    kind: str                 # "send", "expect", "wait", "check", "make"
    steps: list[PacketStep] = dataclasses.field(default_factory=list)  # send/expect: AND sequence
    wait_ms: str = ""
    text: str = ""
    line: int = 0


@dataclasses.dataclass
class Test:
    number: str               # "#1a"
    title: str
    section: str
    line: int
    file: pathlib.Path
    statements: list[Statement] = dataclasses.field(default_factory=list)
    references: list[str] = dataclasses.field(default_factory=list)
    dependencies: list[str] = dataclasses.field(default_factory=list)
    variables: dict[str, tuple[str, pathlib.Path, int]] = dataclasses.field(default_factory=dict)

    @property
    def id(self) -> str:
        return self.number.split()[0]


@dataclasses.dataclass
class Script:
    file: pathlib.Path
    tests: list[Test]


_KEYWORDS = {"SETUP", "SECTION", "TEST", "DEPS", "DEPENDENCIES", "REF", "REFERENCE", "SEND", "TRANSMIT",
             "EXPECT", "RECEIVE", "AND", "OR", "WAIT", "CHECK", "MAKE", "ASSIGN", "INCLUDE", "IF", "ELSE",
             "ENDIF", "CASE", "ENDCASE"}


def strip_comment(line: str) -> str:
    """Drop ';' comments and '--' descriptions outside quotes."""
    quote = None
    i = 0
    while i < len(line):
        c = line[i]
        if quote:
            if c == "\\" and i + 1 < len(line):
                i += 2
                continue
            if c == quote:
                quote = None
        elif c in "\"'":
            # X'..' B'..' and 'strings'; an apostrophe inside a word (can't) is not a quote start
            # only when the quote has a partner on the line
            if line.find(c, i + 1) >= 0:
                quote = c
        elif c == ";":
            return line[:i]
        elif c == "-" and line.startswith("--", i):
            return line[:i]
        i += 1
    return line


_OPS = ("==", "!=", "<>", "<=", ">=", ">>", "=", "<", ">")


def split_param(text: str, line: int) -> Param:
    m = re.match(r"\s*([A-Za-z][A-Za-z0-9_-]*)\s*(.*)$", text)
    if not m:
        raise ScriptError(f"parameter expected: {text.strip()!r}", None, line)
    key, rest = norm(m.group(1)), m.group(2).strip()
    op = "="
    for o in _OPS:
        if rest.startswith(o):
            op, rest = o, rest[len(o):].strip()
            break
    if op == "==":
        op = "="
    if op == "<>":
        op = "!="
    return Param(key, op, rest, line)


class _Lines:
    def __init__(self, file: pathlib.Path, include_map: dict[str, pathlib.Path]):
        self.stack: list[tuple[pathlib.Path, list[str], int]] = []
        self.include_map = include_map
        self.push(file)

    def push(self, file: pathlib.Path) -> None:
        if any(f == file for f, _, _ in self.stack):
            raise ScriptError("circular INCLUDE", file)
        text = file.read_bytes().decode("latin-1")
        self.stack.append((file, text.replace("\r\n", "\n").replace("\r", "\n").split("\n"), 0))

    def next(self) -> tuple[str, pathlib.Path, int] | None:
        while self.stack:
            file, lines, i = self.stack[-1]
            if i >= len(lines):
                self.stack.pop()
                continue
            self.stack[-1] = (file, lines, i + 1)
            return lines[i], file, i + 1
        return None

    def include(self, name: str, current: pathlib.Path) -> None:
        key = name.replace("\\", "/").split("/")[-1].lower()
        target = self.include_map.get(key) or (current.parent / name.replace("\\", "/")).resolve()
        if not target.exists():
            raise ScriptError(f"INCLUDE {name}: not found", current)
        self.push(target)


def parse(file: pathlib.Path, include_map: dict[str, pathlib.Path] | None = None) -> Script:
    """Parse a .vts file. `include_map`: file name (lower case) -> file to use instead (the
    scripts INCLUDE "..\\config.vts", the IUT's own configuration)."""
    src = _Lines(file, include_map or {})
    variables: dict[str, tuple[str, pathlib.Path, int]] = {}
    tests: list[Test] = []
    section = ""
    test: Test | None = None
    last: Statement | None = None   # the SEND/EXPECT that AND/OR extend
    pending: tuple[str, str, int] | None = None  # SEND/EXPECT/AND/OR whose '(' is on the next line

    def read_packet(kind: str, header: str, line: int, cur: pathlib.Path, first: str) -> Packet:
        """`header`: the words between the keyword and '('; `first`: text after '(' on that line."""
        words = header.split()
        delay = None
        negate = False
        i = 0
        while i < len(words):
            w = norm(words[i])
            if w in ("AFTER", "BEFORE") and i + 1 < len(words):
                v = words[i + 1]
                delay = v if not v.isdigit() else int(v)
                i += 2
            elif w == "NOT":
                negate = True
                i += 1
            else:
                raise ScriptError(f"unexpected {words[i]!r} before '('", cur, line)
        params: list[Param] = []
        body = first
        body_line = line
        depth = 0
        while True:
            text = strip_comment(body).strip()
            # a ')' that closes the packet ends it; parentheses inside values nest
            close = -1
            for j, c in enumerate(text):
                if c == "(":
                    depth += 1
                elif c == ")":
                    if depth == 0:
                        close = j
                        break
                    depth -= 1
            part = text if close < 0 else text[:close]
            if part.strip():
                params.append(split_param(part, body_line))
            if close >= 0:
                if text[close + 1:].strip():
                    raise ScriptError(f"text after ')': {text[close + 1:].strip()!r}", cur, body_line)
                break
            nxt = src.next()
            if nxt is None:
                raise ScriptError("')' expected before end of file", cur, line)
            body, _, body_line = nxt
        return Packet(kind, params, delay if not isinstance(delay, str) else None, negate, line)

    while True:
        item = src.next()
        if item is None:
            break
        raw, cur, n = item
        text = strip_comment(raw).strip()
        if not text:
            continue
        m = re.match(r"([A-Za-z][A-Za-z0-9_-]*)\s*(.*)$", text)
        word = norm(m.group(1)) if m else ""
        rest = m.group(2) if m else text
        if word == "TRANSMIT":
            word = "SEND"
        if word == "RECEIVE":
            word = "EXPECT"
        if word in ("DEPS",):
            word = "DEPENDENCIES"
        if word == "REF":
            word = "REFERENCE"
        if pending is not None:
            pword, header, pline = pending
            pending = None
            if not text.startswith("("):
                raise ScriptError(f"'(' expected after {pword}", cur, pline)
            kind = pword.lower() if pword in ("SEND", "EXPECT") else last.kind
            _attach(test, last, pword, read_packet(kind, header, pline, cur, text[1:]))
            last = test.statements[-1]
            continue
        if word in ("SEND", "EXPECT", "AND", "OR"):
            if test is None:
                raise ScriptError(f"{word} outside a TEST", cur, n)
            if word in ("AND", "OR") and (last is None or not test.statements or last is not test.statements[-1]):
                raise ScriptError(f"{word} without a SEND/EXPECT before it", cur, n)
            p = rest.find("(")
            if p < 0:
                pending = (word, rest, n)
                continue
            kind = word.lower() if word in ("SEND", "EXPECT") else last.kind
            _attach(test, last, word, read_packet(kind, rest[:p], n, cur, rest[p + 1:]))
            last = test.statements[-1]
            continue
        if word == "INCLUDE":
            q = re.match(r"\s*\"([^\"]+)\"", rest)
            if not q:
                raise ScriptError("INCLUDE \"file\" expected", cur, n)
            src.include(q.group(1), cur)
            continue
        if word == "SETUP":
            continue
        if word == "SECTION":
            section = rest.strip()
            test = None
            continue
        if word == "TEST":
            title = rest.strip()
            mm = re.match(r"(#?\S+)\s*[-:]?\s*(.*)$", title)
            test = Test(mm.group(1) if mm else title, (mm.group(2) if mm else "").strip(), section, n, cur,
                        variables=dict(variables))
            tests.append(test)
            last = None
            continue
        if word == "DEPENDENCIES":
            if test is not None:
                test.dependencies.append(rest.strip())
            continue
        if word == "REFERENCE":
            if test is not None:
                test.references.append(rest.strip())
            continue
        if word in ("WAIT", "CHECK", "MAKE", "ASSIGN"):
            if test is None:
                raise ScriptError(f"{word} outside a TEST", cur, n)
            test.statements.append(Statement(word.lower(), wait_ms=rest.strip(), text=rest.strip(), line=n))
            last = None
            continue
        if word in ("IF", "ELSE", "ENDIF", "CASE", "ENDCASE"):
            raise ScriptError(f"{word} is not supported", cur, n)
        # NAME = value
        v = re.match(r"([A-Za-z][A-Za-z0-9_-]*)\s*=\s*(.*)$", text)
        if v:
            name = norm(v.group(1))
            if test is not None:
                test.variables[name] = (v.group(2).strip(), cur, n)
            variables[name] = (v.group(2).strip(), cur, n)
            continue
        raise ScriptError(f"statement expected: {text!r}", cur, n)
    return Script(file, tests)


def _attach(test: Test, last: Statement | None, word: str, packet: Packet) -> None:
    if word in ("SEND", "EXPECT"):
        test.statements.append(Statement(packet.kind, [PacketStep([packet])], line=packet.line))
    elif word == "AND":
        last.steps.append(PacketStep([packet]))
    else:
        last.steps[-1].alternatives.append(packet)
