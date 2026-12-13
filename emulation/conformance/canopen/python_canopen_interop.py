#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""The rto5s CANopen slave against an independent master: python-canopen (MIT, PyPI `canopen`).

  python_canopen_interop.py --iut-exe build/host/tests/canopen_iut.exe [-k sdo] [-v]

Needs python-canopen (pip install canopen); without it the test reports itself skipped (77).

The implementation under test (tests/canopen_interop/canopen_iut.cpp) is the slave over a test
dictionary in virtual time; IutBus makes it a python-can bus, and the time runs with the real time
the master waits (a millisecond per millisecond), so the master's own timeouts apply. The master
knows the slave only from CiA 301 and the dictionary the IUT lists (`od`): python-canopen's SDO
client (expedited, segmented, block with CRC), NMT master, heartbeat and EMCY consumers, SYNC
producer and PDO configuration over SDO do the work - not a second reading of the standard by us.

Exit code 0 when every check passes.
"""
from __future__ import annotations

import argparse
import collections
import pathlib
import subprocess
import sys
import threading
import time
import traceback

try:
    import can
    import canopen
    from canopen import objectdictionary as odm
    from canopen.objectdictionary import datatypes as dt
    from canopen.sdo.exceptions import SdoAbortedError
except ImportError:
    print("skipped: python-canopen is not installed (pip install canopen)")
    sys.exit(77)  # ctest SKIP_RETURN_CODE

NODE = 0x20
TEXT = "A visible string longer than seven bytes: segments, or a block"  # 2000h:02


class IutBus(can.BusABC):
    """The IUT process as a CAN bus. Frames the master sends go to the slave at once; while the
    master waits for a frame, the slave's time advances with the real time."""

    def __init__(self, exe: str, verbose: bool = False, **kwargs):
        self.proc = subprocess.Popen([str(pathlib.Path(exe).resolve())], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, text=True, bufsize=1)
        self.lock = threading.Lock()
        self.queue: collections.deque[can.Message] = collections.deque()
        self.verbose = verbose
        self.last = time.monotonic()
        self.channel_info = "rto5s canopen_iut"
        super().__init__(channel="iut", **kwargs)

    def command(self, line: str) -> list[str]:
        """One command; the lines of the answer (tx frames go to the receive queue)."""
        with self.lock:
            self.proc.stdin.write(line + "\n")
            self.proc.stdin.flush()
            out = []
            while True:
                answer = self.proc.stdout.readline()
                if not answer:
                    raise RuntimeError("the IUT ended")
                answer = answer.strip()
                if answer.startswith("ok"):
                    return out
                if answer.startswith("tx "):
                    _, cid, data = (answer.split(" ") + [""])[:3]
                    msg = can.Message(arbitration_id=int(cid, 16), data=bytes.fromhex(data),
                                      is_extended_id=False, timestamp=time.time())
                    if self.verbose:
                        print(f"   <- {msg.arbitration_id:03X} {data}")
                    self.queue.append(msg)
                else:
                    out.append(answer)

    def send(self, msg: can.Message, timeout=None) -> None:
        if self.verbose:
            print(f"   -> {msg.arbitration_id:03X} {msg.data.hex()}")
        self.command(f"rx {msg.arbitration_id:x} {msg.data.hex()}")

    def _recv_internal(self, timeout):
        end = time.monotonic() + (timeout if timeout is not None else 3600)
        while True:
            if self.queue:
                return self.queue.popleft(), False
            now = time.monotonic()
            ms = int((now - self.last) * 1000)
            if ms >= 1:
                self.last += ms / 1000
                self.command(f"run {ms}")
                continue
            if now >= end:
                return None, False
            time.sleep(0.001)

    def shutdown(self) -> None:
        super().shutdown()
        try:
            self.proc.stdin.close()
            self.proc.wait(5)
        except (OSError, subprocess.TimeoutExpired):
            self.proc.kill()


# ---- the object dictionary: the application objects from the IUT, the communication objects of
# ---- CiA 301 (the ones the slave serves itself) -------------------------------------------------
ACCESS = {"ro": 0x07, "rw": 0x3F}


def variable(name: str, index: int, sub: int, data_type: int, access: str, pdo: bool = False) -> odm.ODVariable:
    v = odm.ODVariable(name, index, sub)
    v.data_type = data_type
    v.access_type = access
    v.pdo_mappable = pdo
    return v


def record(name: str, index: int, subs: list[tuple[str, int, str]]) -> odm.ODRecord:
    r = odm.ODRecord(name, index)
    r.add_member(variable("Highest sub-index supported", index, 0, dt.UNSIGNED8, "ro"))
    for i, (n, t, a) in enumerate(subs, 1):
        if n:
            r.add_member(variable(n, index, i, t, a))
    return r


def dictionary(bus: IutBus, rpdos: int, tpdos: int) -> odm.ObjectDictionary:
    od = odm.ObjectDictionary()
    objects: dict[int, tuple[int, str]] = {}
    entries: dict[int, list[tuple[int, int, int, int, str]]] = collections.defaultdict(list)
    for line in bus.command("od"):
        kind, index, rest = line.split(" ", 2)
        if kind == "obj":
            code, name = rest.split(" ", 1)
            objects[int(index, 16)] = (int(code), name)
        else:
            sub, typ, bits, access, name = rest.split(" ", 4)
            entries[int(index, 16)].append((int(sub), int(typ), int(bits), int(access), name))
    for index, (code, name) in objects.items():
        def var(e):
            sub, typ, bits, access, n = e
            v = variable(n, index, sub, typ, "rw" if access & 0x38 else "ro", bool(access & 0xC0))
            if typ in (dt.VISIBLE_STRING, dt.OCTET_STRING):
                v.max_length = bits // 8  # (no fixed size in the OD: python-canopen reads them segmented)
            return v
        if code == 7:
            od.add_object(var(entries[index][0]))
        else:
            r = odm.ODRecord(name, index)
            for e in entries[index]:
                r.add_member(var(e))
            od.add_object(r)
    od.add_object(variable("Error register", 0x1001, 0, dt.UNSIGNED8, "ro"))
    hist = odm.ODArray("Pre-defined error field", 0x1003)
    hist.add_member(variable("Number of errors", 0x1003, 0, dt.UNSIGNED8, "rw"))
    hist.add_member(variable("Standard error field", 0x1003, 1, dt.UNSIGNED32, "ro"))
    od.add_object(hist)
    od.add_object(variable("COB-ID SYNC", 0x1005, 0, dt.UNSIGNED32, "rw"))
    od.add_object(variable("COB-ID EMCY", 0x1014, 0, dt.UNSIGNED32, "ro"))
    hb = odm.ODArray("Consumer heartbeat time", 0x1016)
    hb.add_member(variable("Number of entries", 0x1016, 0, dt.UNSIGNED8, "ro"))
    hb.add_member(variable("Consumer heartbeat time", 0x1016, 1, dt.UNSIGNED32, "rw"))
    od.add_object(hb)
    od.add_object(variable("Producer heartbeat time", 0x1017, 0, dt.UNSIGNED16, "rw"))
    for n in range(rpdos):
        od.add_object(record(f"RPDO {n + 1} communication parameter", 0x1400 + n,
                             [("COB-ID", dt.UNSIGNED32, "rw"), ("Transmission type", dt.UNSIGNED8, "rw")]))
    for n in range(tpdos):
        od.add_object(record(f"TPDO {n + 1} communication parameter", 0x1800 + n,
                             [("COB-ID", dt.UNSIGNED32, "rw"), ("Transmission type", dt.UNSIGNED8, "rw"),
                              ("Inhibit time", dt.UNSIGNED16, "rw"), ("", 0, ""), ("Event timer", dt.UNSIGNED16, "rw")]))
    for base, count, what in ((0x1600, rpdos, "RPDO"), (0x1A00, tpdos, "TPDO")):
        for n in range(count):
            # a RECORD (CiA 301 PDO_MAPPING, DEFSTRUCT 0021h), as in EDS files
            a = odm.ODRecord(f"{what} {n + 1} mapping parameter", base + n)
            a.add_member(variable("Number of mapped objects", base + n, 0, dt.UNSIGNED8, "rw"))
            for sub in range(1, 9):
                a.add_member(variable(f"Mapped object {sub}", base + n, sub, dt.UNSIGNED32, "rw"))
            od.add_object(a)
    return od


# ---- the checks -----------------------------------------------------------------------------------
def names(pdo) -> list[str]:
    return [v.od.name for v in pdo.map]


class Interop:
    def __init__(self, bus: IutBus):
        self.bus = bus
        self.network = canopen.Network(bus)
        self.bootups: list[float] = []
        self.network.subscribe(0x700 + NODE, lambda cid, data, ts: data == b"\x00" and self.bootups.append(ts))
        self.network.connect()
        self.node = canopen.RemoteNode(NODE, dictionary(bus, 1, 3))
        self.network.add_node(self.node)
        self.node.sdo.RESPONSE_TIMEOUT = 1.0

    def register(self, table: str, address: int) -> int:
        return int(self.bus.command(f"get {table} {address}")[0].split()[1])

    def abort_code(self, f) -> int:
        try:
            f()
        except SdoAbortedError as e:
            return e.code
        return 0

    # NMT and heartbeat
    def check_bootup_and_heartbeat(self):
        end = time.monotonic() + 1
        while not self.bootups and time.monotonic() < end:
            time.sleep(0.01)
        assert len(self.bootups) == 1, "no boot-up message (700h + node, 00h)"
        self.node.sdo["Producer heartbeat time"].raw = 100
        self.node.nmt.wait_for_heartbeat(1.0)
        assert self.node.nmt.state == "PRE-OPERATIONAL", self.node.nmt.state
        self.node.nmt.state = "OPERATIONAL"
        time.sleep(0.25)
        assert self.node.nmt.state == "OPERATIONAL", self.node.nmt.state
        self.node.nmt.state = "STOPPED"
        time.sleep(0.25)
        assert self.node.nmt.state == "STOPPED", self.node.nmt.state
        self.node.nmt.state = "PRE-OPERATIONAL"
        time.sleep(0.25)
        assert self.node.nmt.state == "PRE-OPERATIONAL", self.node.nmt.state
        self.node.sdo["Producer heartbeat time"].raw = 0

    def check_reset_node_boots_again(self):
        self.node.sdo["Configuration"]["Speed"].raw = 7
        n = len(self.bootups)
        self.node.nmt.send_command(0x81)
        self.node.nmt.wait_for_bootup(1.0)
        assert len(self.bootups) == n + 1
        assert self.node.sdo["Configuration"]["Speed"].raw == 1500  # the application's defaults again

    # SDO
    def check_sdo_expedited_upload(self):
        sdo = self.node.sdo
        assert sdo["Identity"][2].raw == 0x434F
        assert sdo["Identity"][4].raw == 0x12345678
        assert sdo["Answer"].raw == 0x2A
        assert sdo["Inputs"]["Position"].raw == -200
        assert sdo["Inputs"]["Temperature"].raw == -15
        assert sdo["Configuration"]["Speed"].raw == 1500

    def check_sdo_segmented_upload(self):
        assert self.node.sdo["Device name"].raw == "rto5s CANopen IUT"
        assert self.node.sdo["Blobs"]["Text"].raw == TEXT

    def check_sdo_expedited_download(self):
        self.node.sdo["Configuration"]["Speed"].raw = 123456
        assert (self.register("h", 4) << 16 | self.register("h", 5)) == 123456
        self.node.sdo["Outputs"]["Setpoint"].raw = -5
        assert self.register("h", 2) == 0xFFFB

    def check_sdo_segmented_download(self):
        blob = bytes(range(0x11, 0x19))
        self.node.sdo["Blobs"]["Blob"].raw = blob
        assert self.node.sdo["Blobs"]["Blob"].raw == blob

    def check_sdo_block_upload_and_download(self):
        with self.node.sdo.open(0x2000, 2, "rb", block_transfer=True) as f:
            text = f.read().decode()
        assert text == TEXT, text
        blob = bytes(range(0xA1, 0xA9))
        with self.node.sdo.open(0x2000, 1, "wb", size=len(blob), block_transfer=True) as f:
            f.write(blob)
        assert self.node.sdo["Blobs"]["Blob"].raw == blob

    def check_sdo_aborts(self):
        sdo = self.node.sdo
        assert self.abort_code(lambda: sdo.upload(0x5000, 0)) == 0x06020000
        assert self.abort_code(lambda: sdo.upload(0x6000, 9)) == 0x06090011
        assert self.abort_code(lambda: sdo.download(0x6000, 1, b"\x01\x00")) == 0x06010002
        assert self.abort_code(lambda: sdo.download(0x8000, 1, b"\x01")) == 0x06070013  # too short
        # Mode is writable in PRE-OPERATIONAL only
        sdo["Outputs"]["Mode"].raw = 3
        self.node.nmt.state = "OPERATIONAL"
        time.sleep(0.05)
        code = self.abort_code(lambda: sdo.download(0x7000, 2, b"\x04\x00"))
        self.node.nmt.state = "PRE-OPERATIONAL"
        time.sleep(0.05)
        assert code == 0x08000022, hex(code)
        assert sdo["Outputs"]["Mode"].raw == 3

    # PDO, SYNC, EMCY
    def check_pdo_configuration_read(self):
        self.node.rpdo.read()
        self.node.tpdo.read()
        r1, t1, t2, t3 = self.node.rpdo[1], self.node.tpdo[1], self.node.tpdo[2], self.node.tpdo[3]
        assert r1.enabled and r1.cob_id == 0x200 + NODE and names(r1) == ["Valve", "Setpoint"], names(r1)
        assert t1.enabled and t1.cob_id == 0x180 + NODE and t1.trans_type in (254, 255), (t1.cob_id, t1.trans_type)
        assert names(t1) == ["Level", "Position"], names(t1)
        assert t2.enabled and t2.trans_type == 1 and names(t2) == ["Temperature"], names(t2)
        assert not t3.enabled

    def check_rpdo_writes_the_outputs(self):
        self.node.rpdo.read()
        self.node.nmt.state = "OPERATIONAL"
        time.sleep(0.05)
        self.node.rpdo[1]["Outputs.Valve"].raw = 77
        self.node.rpdo[1]["Outputs.Setpoint"].raw = -3
        self.node.rpdo[1].transmit()
        time.sleep(0.05)
        valve, setpoint = self.register("h", 0), self.register("h", 2)
        self.node.nmt.state = "PRE-OPERATIONAL"
        time.sleep(0.05)
        assert (valve, setpoint) == (77, 0xFFFD), (valve, setpoint)
        assert self.register("h", 0) == 0  # leaving OPERATIONAL zeroes the outputs

    def check_tpdo_on_change_and_on_sync(self):
        self.node.tpdo.read()
        self.node.nmt.state = "OPERATIONAL"
        self.node.tpdo[1].wait_for_reception(1.0)  # all of them once on entering OPERATIONAL
        self.bus.command("set i 0 4711")
        self.node.tpdo[1].wait_for_reception(1.0)
        level, position = self.node.tpdo[1]["Inputs.Level"].raw, self.node.tpdo[1]["Inputs.Position"].raw
        self.network.sync.transmit()
        self.node.tpdo[2].wait_for_reception(1.0)
        temperature = self.node.tpdo[2]["Inputs.Temperature"].raw
        self.node.nmt.state = "PRE-OPERATIONAL"
        assert (level, position, temperature) == (4711, -200, -15), (level, position, temperature)

    def check_tpdo_mapped_by_the_master(self):
        self.node.tpdo.read()
        t3 = self.node.tpdo[3]
        t3.clear()
        t3.add_variable("Inputs", "Temperature")
        t3.add_variable("Inputs", "Level")
        t3.cob_id = 0x380 + NODE
        t3.trans_type = 254
        t3.event_timer = 50
        t3.enabled = True
        t3.save()
        self.node.tpdo.read()
        assert names(self.node.tpdo[3]) == ["Temperature", "Level"], names(self.node.tpdo[3])
        self.node.nmt.state = "OPERATIONAL"
        t0 = self.node.tpdo[3].wait_for_reception(1.0)
        t1 = self.node.tpdo[3].wait_for_reception(1.0)
        self.node.nmt.state = "PRE-OPERATIONAL"
        assert self.node.tpdo[3]["Inputs.Temperature"].raw == -15
        assert 0.02 < t1 - t0 < 0.2, t1 - t0  # the event timer
        # a value without txpdo access cannot be mapped
        assert self.abort_code(lambda: self.node.sdo.download(0x1A02, 1, (0x80000120).to_bytes(4, "little"))) != 0

    def check_short_rpdo_is_an_emergency(self):
        self.node.nmt.state = "OPERATIONAL"
        time.sleep(0.05)
        self.network.send_message(0x200 + NODE, b"\x01")
        error = self.node.emcy.wait(0x8210, 1.0)
        self.node.nmt.state = "PRE-OPERATIONAL"
        assert error is not None, "no EMCY 8210h"

    def check_heartbeat_consumer_timeout(self):
        self.node.sdo[0x1016][1].raw = (0x05 << 16) | 100  # node 5, 100 ms
        self.node.nmt.state = "OPERATIONAL"
        time.sleep(0.05)
        self.network.send_message(0x705, b"\x05")
        error = self.node.emcy.wait(0x8130, 1.0)
        self.node.sdo[0x1016][1].raw = 0
        assert error is not None, "no EMCY 8130h"
        # 1029h:01 = 0: the slave left OPERATIONAL for PRE-OPERATIONAL; its heartbeat says so
        self.node.sdo["Producer heartbeat time"].raw = 50
        self.node.nmt.wait_for_heartbeat(1.0)
        state = self.node.nmt.state
        self.node.sdo["Producer heartbeat time"].raw = 0
        assert state == "PRE-OPERATIONAL", state


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--iut-exe", required=True)
    ap.add_argument("-k", default="", help="run only the checks whose name contains this")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()
    failed = 0
    checks = [n for n in vars(Interop) if n.startswith("check_") and args.k in n]
    print(f"python-canopen {canopen.__version__}, python-can {can.__version__}")
    for name in checks:
        bus = IutBus(args.iut_exe, args.verbose)  # one IUT per check: no check depends on another
        it = Interop(bus)
        try:
            getattr(it, name)()
            print(f"[PASS] {name[6:]}")
        except Exception as e:  # noqa: BLE001 - every failure is a finding to report
            failed += 1
            print(f"[FAIL] {name[6:]}: {type(e).__name__}: {e}")
            if args.verbose:
                traceback.print_exc()
        finally:
            it.network.disconnect()
    print(f"=> {len(checks) - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
