#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""The rto5s CANopen slave against lely-core (Lely Industries, Apache-2.0) as the master.

Runs in the rto5s-canopen image (tools/canopen/Dockerfile), privileged for a vcan interface;
outside a container it starts that container itself (ctest canopen_lely):

  docker build -t rto5s-canopen tools/canopen         (once)
  python emulation/conformance/canopen/lely_interop.py [-k sdo] [-v]

Without Docker or the image the test reports itself skipped (77).

It builds the IUT (tests/canopen_interop/canopen_iut.cpp) for Linux, bridges it to vcan0 in real
time (python-can over SocketCAN), and drives lely's coctl - the CiA 309-3 ASCII gateway on top of
lely's CANopen master stack - over the commands of the checks below: SDO (expedited, segmented,
every data type the slave serves, abort codes), NMT, the heartbeat consumer and the boot-up of a
node reset and lely's boot-slave
procedure (CiA 302-2) after it. Exit code 0 when every check passes.
"""
from __future__ import annotations

import argparse
import base64
import pathlib
import queue
import re
import subprocess
import sys
import threading
import time

IMAGE = "rto5s-canopen"


def in_container() -> int | None:
    """Outside the container: run this script in it; its exit code (77: no Docker, no image)."""
    if pathlib.Path("/.dockerenv").exists():
        return None
    import shutil
    if shutil.which("docker") is None or subprocess.run(["docker", "image", "inspect", IMAGE],
                                                         capture_output=True).returncode != 0:
        print(f"skipped: no Docker or no image {IMAGE} (docker build -t {IMAGE} tools/canopen)")
        return 77
    root = pathlib.Path(__file__).resolve().parents[3]
    return subprocess.run(["docker", "run", "--rm", "--privileged", "-v", f"{root}:/src", IMAGE, "python3",
                           "emulation/conformance/canopen/lely_interop.py", *sys.argv[1:]]).returncode


if __name__ == "__main__" and (code := in_container()) is not None:
    sys.exit(code)

import can  # noqa: E402 - in the container only

ROOT = pathlib.Path(__file__).resolve().parents[3]
HERE = pathlib.Path(__file__).resolve().parent
NODE = 0x20
TEXT = "A visible string longer than seven bytes: segments, or a block"  # 2000h:02


def sh(*cmd: str) -> None:
    subprocess.run(cmd, check=True)


class Bridge(threading.Thread):
    """The IUT on vcan0: frames from the bus go to the slave, the slave's frames onto the bus, and
    its time runs with the real time."""

    def __init__(self, exe: str, channel: str, verbose: bool):
        super().__init__(daemon=True)
        self.proc = subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        self.bus = can.Bus(interface="socketcan", channel=channel)
        self.verbose = verbose
        self.lock = threading.Lock()
        self.stop = False

    def command(self, line: str) -> list[str]:
        with self.lock:
            self.proc.stdin.write(line + "\n")
            self.proc.stdin.flush()
            out = []
            while True:
                a = self.proc.stdout.readline().strip()
                if a.startswith("ok"):
                    return out
                if a.startswith("tx "):
                    _, cid, data = (a.split(" ") + [""])[:3]
                    if self.verbose:
                        print(f"   <- {int(cid, 16):03X} {data}")
                    self.bus.send(can.Message(arbitration_id=int(cid, 16), data=bytes.fromhex(data), is_extended_id=False))
                elif a:
                    out.append(a)
                elif self.proc.poll() is not None:
                    raise RuntimeError("the IUT ended")

    def run(self) -> None:
        last = time.monotonic()
        while not self.stop:
            msg = self.bus.recv(0.001)
            if msg is not None and not msg.is_extended_id and not msg.is_remote_frame:
                if self.verbose:
                    print(f"   -> {msg.arbitration_id:03X} {msg.data.hex()}")
                self.command(f"rx {msg.arbitration_id:x} {msg.data.hex()}")
            now = time.monotonic()
            ms = int((now - last) * 1000)
            if ms >= 1:
                last += ms / 1000
                self.command(f"run {ms}")

    def close(self) -> None:
        self.stop = True
        self.join(2)
        self.proc.stdin.close()
        self.proc.wait(5)
        self.bus.shutdown()


class Coctl:
    """lely's coctl: one command, its confirmation; events (boot-up ...) are collected."""

    def __init__(self, channel: str, verbose: bool):
        # stdbuf: coctl buffers its answers when stdout is not a terminal. setpriv: coctl's "init"
        # sets the interface's bit rate (link down, rate, up); vcan has none, and lely's channel
        # stays dead after the failed attempt. Without CAP_NET_ADMIN the attempt fails at once.
        self.proc = subprocess.Popen(["setpriv", "--reuid=65534", "--regid=65534", "--clear-groups",
                                      "stdbuf", "-oL", "coctl", "-i", "0", "-m", channel, str(HERE / "lely_master.dcf")],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, bufsize=1)
        self.lines: queue.Queue[str] = queue.Queue()
        self.events: list[str] = []
        self.seq = 0
        self.verbose = verbose
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self) -> None:
        for line in self.proc.stdout:
            line = line.rstrip("\n")
            if self.verbose:
                print(f"   coctl: {line}")
            if re.match(r"^\[\d+\]", line):
                self.lines.put(line)
            elif line.strip():
                self.events.append(line)

    def __call__(self, command: str, timeout: float = 5.0) -> str:
        self.seq += 1
        self.proc.stdin.write(command + "\n")  # coctl numbers the commands itself
        self.proc.stdin.flush()
        end = time.monotonic() + timeout
        while True:
            line = self.lines.get(timeout=max(0.01, end - time.monotonic()))
            m = re.match(r"^\[(\d+)\]\s*(.*)$", line)
            if m and int(m.group(1)) == self.seq:
                return m.group(2)

    def close(self) -> None:
        self.proc.stdin.close()
        try:
            self.proc.wait(3)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def expect(got: str, want: str) -> None:
    """An answer: a value (hexadecimal in lower case), OK, or ERROR: <abort code> (<its text>)."""
    if want.startswith("ERROR: "):
        assert got.startswith(want + " "), f"{got!r}, expected {want!r}"
    else:
        assert got == want, f"{got!r}, expected {want!r}"


class Checks:
    def __init__(self, gw: Coctl, iut: Bridge):
        self.gw, self.iut = gw, iut

    def register(self, address: int) -> int:
        return int(self.iut.command(f"get h {address}")[0].split()[1])

    def check_sdo_expedited_upload(self):
        expect(self.gw("r 0x1018 0x02 u32"), "0x0000434f")
        expect(self.gw("r 0x1018 0x04 u32"), "0x12345678")
        expect(self.gw("r 0x2001 0x00 u8"), "0x2a")
        expect(self.gw("r 0x6000 0x02 i32"), "-200")
        expect(self.gw("r 0x6000 0x03 i16"), "-15")
        expect(self.gw("r 0x8000 0x01 u32"), "0x000005dc")

    def check_sdo_segmented_upload(self):
        expect(self.gw("r 0x1008 0x00 vs"), '"rto5s CANopen IUT"')
        expect(self.gw("r 0x2000 0x02 vs"), f'"{TEXT}"')

    def check_sdo_download(self):
        expect(self.gw("w 0x8000 0x01 u32 123456"), "OK")
        assert (self.register(4) << 16 | self.register(5)) == 123456
        expect(self.gw("w 0x7000 0x03 i16 -5"), "OK")
        assert self.register(2) == 0xFFFB
        blob = bytes(range(0x31, 0x39))
        expect(self.gw(f"w 0x2000 0x01 os {base64.b64encode(blob).decode()}"), "OK")  # segmented
        expect(self.gw("r 0x2000 0x01 os"), base64.b64encode(blob).decode())

    def check_sdo_aborts(self):
        expect(self.gw("r 0x5000 0x00 u32"), "ERROR: 06020000")
        expect(self.gw("r 0x6000 0x09 u16"), "ERROR: 06090011")
        expect(self.gw("w 0x6000 0x01 u16 1"), "ERROR: 06010002")
        expect(self.gw("w 0x8000 0x01 u8 1"), "ERROR: 06070013")
        expect(self.gw("w 0x8000 0x01 u64 1"), "ERROR: 06070012")

    def check_nmt_and_heartbeat(self):
        expect(self.gw("w 0x1017 0x00 u16 100"), "OK")
        for command, state in (("start", 0x05), ("stop", 0x04), ("preop", 0x7F)):
            expect(self.gw(command), "OK")
            time.sleep(0.3)
            mode = self.gw("r 0x1017 0x00 u16") if state != 0x04 else None  # no SDO in STOPPED
            if mode is not None:
                expect(mode, "0x0064")
        # the heartbeat consumer of the gateway: silent node = an event
        expect(self.gw("enable heartbeat 300"), "OK")
        time.sleep(0.5)
        expect(self.gw("w 0x1017 0x00 u16 0"), "OK")
        time.sleep(0.8)
        assert any("HEARTBEAT" in e.upper() or "LOST" in e.upper() for e in self.gw.events), self.gw.events
        expect(self.gw("disable heartbeat"), "OK")

    def check_reset_node_boots_again(self):
        expect(self.gw("w 0x8000 0x01 u32 7"), "OK")
        self.gw.events.clear()
        expect(self.gw("reset node"), "OK")
        time.sleep(0.5)
        assert any("BOOT_UP" in e for e in self.gw.events), self.gw.events
        # lely's master then boots the slave (CiA 302-2: 1000h, identity, error control); an
        # error status would be "USER BOOT <letter> (<reason>)"
        boot = [e for e in self.gw.events if "USER BOOT" in e]
        assert boot and not re.search(r"USER BOOT [A-Z] \(", boot[-1]), boot
        expect(self.gw("r 0x8000 0x01 u32"), "0x000005dc")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-k", default="")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--channel", default="vcan0")
    args = ap.parse_args()
    if subprocess.run(["ip", "link", "show", args.channel], capture_output=True).returncode != 0:
        sh("ip", "link", "add", "dev", args.channel, "type", "vcan")
        sh("ip", "link", "set", "up", args.channel)
    exe = "/tmp/canopen_iut"
    sh("g++", "-std=c++26", "-fcontracts", "-O1", "-Wall", "-Wextra", "-Werror", f"-I{ROOT / 'include'}",
       str(ROOT / "tests/canopen_interop/canopen_iut.cpp"), "-o", exe)
    print("lely-core coctl (tools/canopen/Dockerfile: LELY_TAG)")
    failed = 0
    checks = [n for n in vars(Checks) if n.startswith("check_") and args.k in n]
    for name in checks:
        iut = Bridge(exe, args.channel, args.verbose)
        gw = Coctl(args.channel, args.verbose)
        iut.start()
        try:
            for c in ("set network 1", "set id 1", "init 2", "set node 32", "set sdo_timeout 1000"):
                expect(gw(c), "OK")
            getattr(Checks(gw, iut), name)()
            print(f"[PASS] {name[6:]}")
        except Exception as e:  # noqa: BLE001 - every failure is a finding to report
            failed += 1
            print(f"[FAIL] {name[6:]}: {type(e).__name__}: {e}")
        finally:
            gw.close()
            iut.close()
    print(f"=> {len(checks) - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
