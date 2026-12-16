#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Switches an ESP32-S3 with the Wi-Fi cycle test firmware (apps/esp32s3/wifi_cycle.cpp) between
access point and station again and again, joins it from this PC (Windows) and measures where the
time goes.

  python tools/wifi_cycle.py --port COM11 cycle --home-ssid Woeste123 --cycles 10
  python tools/wifi_cycle.py --port COM11 console            # the board's lines, commands from stdin

Each cycle has two legs:

  ap   the board opens "rto5s-cycle"; the PC joins it (netsh), gets an address by DHCP and pings
       192.168.4.1
  sta  the board joins the home network; the PC goes back to it and pings the board's address

The home passphrase comes from the environment variable WIFI_CYCLE_PASS or is asked for; it is
sent to the board over the serial line and written nowhere. The PC leaves the home network during
the ap leg (no internet for that time) and always goes back to it at the end.

Output in --out (default build/wifi_cycle/<time>):
  board.log      every line of the board, with the PC's time
  frames.pcap    the frames the board received and sent (802.11, LINKTYPE 105; data frames only
                 with their header): open it in Wireshark
  windows.log    the PC's WLAN-AutoConfig events of every leg (association, failures, reasons)
  results.csv    one row per leg: the times of the board's and the PC's steps
and a summary on the console: per leg, the steps' times after the command and where it stalled.
"""
import argparse
import csv
import datetime as dt
import getpass
import json
import os
import re
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

import serial  # pyserial

AP_SSID = "rto5s-cycle"
AP_PASS = "rto5s-setup"  # the test firmware's fixed set-up passphrase
AP_ADDRESS = "192.168.4.1"
ROOT = Path(__file__).resolve().parent.parent


# ---- the board ------------------------------------------------------------------------------
class Board:
    """The serial line: a reader thread keeps every line (PC time, text) and writes the log and
    the pcap; wait_for() finds lines after a mark."""

    def __init__(self, port: str, out: Path, reset: bool) -> None:
        # opening the port must not reset the board (the CH343's RTS is its EN line)
        self.ser = serial.Serial()
        self.ser.port, self.ser.baudrate, self.ser.timeout = port, 115200, 0.1
        self.ser.dtr = False
        self.ser.rts = False
        self.ser.open()
        self.lines: list[tuple[float, str]] = []
        self.lock = threading.Lock()
        self.log = open(out / "board.log", "w", encoding="utf-8")
        self.pcap = open(out / "frames.pcap", "wb")
        self.pcap.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 105))
        self.stop = False
        if reset:
            self.ser.dtr = False
            self.ser.rts = True
            time.sleep(0.1)
            self.ser.rts = False
        self.thread = threading.Thread(target=self._read, daemon=True)
        self.thread.start()
        # the ROM and the start-up at 115200, then the firmware switches to 921600
        if reset:
            self.wait_for(r"console now at 921600", 0, 10)
            time.sleep(0.05)
        self.ser.baudrate = 921600  # without a reset the firmware runs at 921600 already
        mark = self.mark()
        self.send("stat")
        if not self.wait_for(r"^\d+ OK stat", mark, 10):
            raise SystemExit("no answer from the cycle firmware (flashed? apps/esp32s3/wifi_cycle.cpp)")

    def _read(self) -> None:
        pending = b""
        while not self.stop:
            try:
                pending += self.ser.read(4096)
            except serial.SerialException:
                break
            while b"\n" in pending:
                raw, pending = pending.split(b"\n", 1)
                text = raw.decode("utf-8", errors="replace").rstrip("\r")
                now = time.time()
                with self.lock:
                    self.lines.append((now, text))
                self.log.write(f"{now:.3f} {text}\n")
                self.log.flush()
                self._frame(text)

    def _frame(self, text: str) -> None:
        m = re.match(r"(\d+) F ([RTX]) (\d+) (-?\d+) (\d+) ([0-9a-f]*)$", text)
        if not m:
            return
        ms, length, data = int(m[1]), int(m[5]), bytes.fromhex(m[6])
        self.pcap.write(struct.pack("<IIII", ms // 1000, (ms % 1000) * 1000, len(data), length) + data)
        self.pcap.flush()

    def mark(self) -> int:
        with self.lock:
            return len(self.lines)

    def send(self, command: str) -> None:
        self.ser.write((command + "\n").encode())

    def wait_for(self, pattern: str, since: int, timeout: float) -> tuple[float, str] | None:
        end = time.time() + timeout
        rx = re.compile(pattern)
        i = since
        while time.time() < end:
            with self.lock:
                news = self.lines[i:]
            for at, text in news:
                i += 1
                if rx.search(text):
                    return at, text
            time.sleep(0.05)
        return None

    def since(self, mark: int) -> list[tuple[float, str]]:
        with self.lock:
            return self.lines[mark:]

    def close(self) -> None:
        self.stop = True
        self.thread.join(1)
        self.ser.close()
        self.log.close()
        self.pcap.close()


# ---- the PC's WLAN (netsh, German or English Windows) ---------------------------------------
def run(*cmd: str, timeout: float = 20) -> str:
    r = subprocess.run(cmd, capture_output=True, timeout=timeout)
    return r.stdout.decode("cp850", errors="replace")


def wlan_state() -> tuple[str, str, str]:
    """(interface name, connected SSID or "", state text)."""
    out = run("netsh", "wlan", "show", "interfaces")
    name = re.search(r"^\s*Name\s*:\s*(.+?)\s*$", out, re.M)
    ssid = re.search(r"^\s*SSID\s*:\s*(.+?)\s*$", out, re.M)
    state = re.search(r"^\s*(?:Status|State|Zustand)\s*:\s*(.+?)\s*$", out, re.M)
    st = state[1] if state else ""
    connected = st.lower() in ("verbunden", "connected")
    return (name[1] if name else "WLAN"), (ssid[1] if ssid and connected else ""), st


def wlan_ipv4(interface: str) -> str:
    out = run("netsh", "interface", "ipv4", "show", "addresses", f"name={interface}")
    m = re.search(r"IP[- ]?(?:Adresse|Address)\s*:\s*(\d+\.\d+\.\d+\.\d+)", out)
    return m[1] if m else ""


def ensure_ap_profile(out: Path) -> None:
    xml = f"""<?xml version="1.0"?>
<WLANProfile xmlns="http://www.microsoft.com/networking/WLAN/profile/v1">
  <name>{AP_SSID}</name>
  <SSIDConfig><SSID><name>{AP_SSID}</name></SSID></SSIDConfig>
  <connectionType>ESS</connectionType>
  <connectionMode>manual</connectionMode>
  <MSM><security>
    <authEncryption><authentication>WPA2PSK</authentication><encryption>AES</encryption><useOneX>false</useOneX></authEncryption>
    <sharedKey><keyType>passPhrase</keyType><protected>false</protected><keyMaterial>{AP_PASS}</keyMaterial></sharedKey>
  </security></MSM>
</WLANProfile>
"""
    path = out / "rto5s-cycle-profile.xml"
    path.write_text(xml, encoding="utf-8")
    print(run("netsh", "wlan", "add", "profile", f"filename={path}", "user=current").strip())


def wlan_scan() -> None:
    """Asks Windows for a fresh scan (WlanScan): without it, Windows answers a connect to an access
    point that came up after its last background scan with "network not available"."""
    import ctypes
    from ctypes import wintypes

    class Guid(ctypes.Structure):
        _fields_ = [("data", ctypes.c_ubyte * 16)]

    class InterfaceInfo(ctypes.Structure):
        _fields_ = [("guid", Guid), ("description", ctypes.c_wchar * 256), ("state", ctypes.c_uint)]

    class InterfaceList(ctypes.Structure):
        _fields_ = [("count", wintypes.DWORD), ("index", wintypes.DWORD), ("info", InterfaceInfo * 8)]

    api = ctypes.windll.wlanapi
    handle = wintypes.HANDLE()
    version = wintypes.DWORD()
    if api.WlanOpenHandle(2, None, ctypes.byref(version), ctypes.byref(handle)) != 0:
        return
    interfaces = ctypes.POINTER(InterfaceList)()
    if api.WlanEnumInterfaces(handle, None, ctypes.byref(interfaces)) == 0:
        for i in range(min(interfaces.contents.count, 8)):
            api.WlanScan(handle, ctypes.byref(interfaces.contents.info[i].guid), None, None, None)
        api.WlanFreeMemory(interfaces)
    api.WlanCloseHandle(handle, None)


def pc_connect(profile: str, interface: str) -> None:
    run("netsh", "wlan", "connect", f"name={profile}", f"interface={interface}")


def ping(host: str) -> bool:
    out = run("ping", "-n", "1", "-w", "700", host, timeout=5)
    return "TTL=" in out


def windows_events(start: dt.datetime) -> list[dict]:
    ps = (
        "[Console]::OutputEncoding = [Text.Encoding]::UTF8; "
        "$e = Get-WinEvent -FilterHashtable @{LogName='Microsoft-Windows-WLAN-AutoConfig/Operational'; "
        f"StartTime=[datetime]'{start.strftime('%Y-%m-%dT%H:%M:%S')}'}} -ErrorAction SilentlyContinue; "
        "$e | Sort-Object TimeCreated | ForEach-Object { [pscustomobject]@{t=$_.TimeCreated.ToString('o'); id=$_.Id; "
        "m=$_.Message} } | ConvertTo-Json -Depth 2"
    )
    out = subprocess.run(["powershell", "-NoProfile", "-Command", ps], capture_output=True, timeout=30)
    text = out.stdout.decode("utf-8", errors="replace").strip()
    if not text:
        return []
    data = json.loads(text)
    return data if isinstance(data, list) else [data]


def event_digest(e: dict) -> str:
    lines = [l.strip() for l in (e.get("m") or "").splitlines() if l.strip()]
    keep = [lines[0]] if lines else []
    for l in lines[1:]:
        if re.match(r"(Fehlerursache|Ursache|Grund|Reason|Failure Reason|Fehler|Error|Status|SSID|Dauer|Duration)", l, re.I):
            keep.append(l)
    return " | ".join(keep)


# ---- one leg ------------------------------------------------------------------------------------
BOARD_STEPS = [  # (column, pattern of the board's line)
    ("ap_up", r" EV ap up"),
    ("scan_done", r" EV scan done"),
    ("authenticating", r" EV station authenticating"),
    ("associating", r" EV station associating"),
    ("associated", r" EV station associated"),
    ("msg1_wait", r" EV supplicant waiting_message1"),
    ("supplicant_done", r" EV supplicant complete"),
    ("link_up", r" EV link up"),
    ("sta_connected", r" EV sta connected"),
    ("sta_failed", r" EV sta failed"),
    ("peer_auth", r" EV peer \S+ authenticated"),
    ("peer_handshake", r" EV peer \S+ handshake"),
    ("peer_up", r" EV peer \S+ up"),
    ("peer_lease", r" EV lease "),
]


def board_times(lines: list[tuple[float, str]], t0: float) -> dict[str, float]:
    times: dict[str, float] = {}
    for at, text in lines:
        for col, pattern in BOARD_STEPS:
            if col not in times and re.search(pattern, text):
                times[col] = round(at - t0, 2)
    return times


def stalls(lines: list[tuple[float, str]]) -> list[str]:
    notes = []
    for _, text in lines:
        if " RX stalled" in text or "DROPPED" in text or " sta failed" in text or " ERR " in text:
            notes.append(text)
        m = re.search(r" ST .*rx_dropped=(\d+).*tx_lost=(\d+).*queue_full=(\d+)", text)
        if m and (int(m[1]) or int(m[2]) or int(m[3])):
            notes.append(text)
    return notes


def leg_ap(board: Board, interface: str, timeout: float) -> dict:
    mark = board.mark()
    t0 = time.time()
    board.send("ap")
    r: dict = {"leg": "ap", "start": dt.datetime.fromtimestamp(t0).isoformat(timespec="seconds"), "notes": []}
    if not board.wait_for(r" EV ap up| OK ap", mark, 10):
        r["error"] = "board: no access point"
        return r
    pc_connect(AP_SSID, interface)
    joined = got_ip = None
    attempts, last_try = 1, time.time()
    while time.time() - t0 < timeout:
        _, ssid, _ = wlan_state()
        if ssid == AP_SSID and joined is None:
            joined = time.time() - t0
        if joined is None and time.time() - last_try > 4:
            # Windows did not know the network yet ("not available"): scan, then try again
            wlan_scan()
            time.sleep(3)
            pc_connect(AP_SSID, interface)
            attempts, last_try = attempts + 1, time.time()
        if joined is not None and wlan_ipv4(interface).startswith("192.168.4."):
            got_ip = time.time() - t0
            break
        time.sleep(0.2)
    r["pc_attempts"] = attempts
    r["pc_associated"] = round(joined, 2) if joined is not None else ""
    r["pc_dhcp"] = round(got_ip, 2) if got_ip is not None else ""
    pinged = None
    while got_ip is not None and time.time() - t0 < timeout:
        if ping(AP_ADDRESS):
            pinged = time.time() - t0
            break
    r["pc_ping"] = round(pinged, 2) if pinged is not None else ""
    lines = board.since(mark)
    r.update(board_times(lines, t0))
    r["notes"] = stalls(lines)
    return r


def leg_sta(board: Board, interface: str, home: str, password: str, timeout: float) -> dict:
    mark = board.mark()
    t0 = time.time()
    board.send(f"sta {home} {password}")
    r: dict = {"leg": "sta", "start": dt.datetime.fromtimestamp(t0).isoformat(timespec="seconds"), "notes": []}
    pc_connect(home, interface)
    hit = board.wait_for(r" EV sta (connected|failed)", mark, timeout)
    address = ""
    if hit and "connected" in hit[1]:
        m = re.search(r"ip=(\d+\.\d+\.\d+\.\d+)", hit[1])
        address = m[1] if m else ""
    pc_home = None
    while time.time() - t0 < timeout:
        _, ssid, _ = wlan_state()
        if ssid == home:
            pc_home = time.time() - t0
            break
        time.sleep(0.2)
    r["pc_home"] = round(pc_home, 2) if pc_home is not None else ""
    pinged = None
    while address and time.time() - t0 < timeout:
        if ping(address):
            pinged = time.time() - t0
            break
    r["board_ip"] = address
    r["pc_ping"] = round(pinged, 2) if pinged is not None else ""
    lines = board.since(mark)
    r.update(board_times(lines, t0))
    r["notes"] = stalls(lines)
    return r


COLUMNS = ["cycle", "leg", "start", "ap_up", "pc_attempts", "pc_associated", "pc_dhcp", "scan_done", "authenticating", "associating",
           "associated", "msg1_wait", "supplicant_done", "link_up", "sta_connected", "sta_failed", "board_ip", "pc_home",
           "peer_auth", "peer_handshake", "peer_up", "peer_lease", "pc_ping", "error", "notes"]


def cycle(args: argparse.Namespace) -> int:
    out = Path(args.out or ROOT / "build" / "wifi_cycle" / dt.datetime.now().strftime("%Y%m%d-%H%M%S"))
    out.mkdir(parents=True, exist_ok=True)
    password = os.environ.get("WIFI_CYCLE_PASS") or getpass.getpass(f"passphrase of {args.home_ssid}: ")
    interface, ssid, _ = wlan_state()
    print(f"PC: interface {interface}, connected to {ssid or '-'}; output in {out}")
    ensure_ap_profile(out)
    board = Board(args.port, out, args.reset)
    board.send(f"tap {args.tap}")
    rows: list[dict] = []
    events = open(out / "windows.log", "w", encoding="utf-8")
    try:
        for n in range(1, args.cycles + 1):
            for leg in ("ap", "sta"):
                start = dt.datetime.now() - dt.timedelta(seconds=1)
                r = leg_ap(board, interface, args.timeout) if leg == "ap" else \
                    leg_sta(board, interface, args.home_ssid, password, args.timeout)
                r["cycle"] = n
                rows.append(r)
                time.sleep(2)  # late events
                events.write(f"== cycle {n} {leg} {r['start']}\n")
                for e in windows_events(start):
                    events.write(f"{e.get('t', '')} {e.get('id', '')} {event_digest(e)}\n")
                events.flush()
                done = r.get("pc_ping", "")
                print(f"cycle {n} {leg}: " + ", ".join(f"{k}={r[k]}" for k in COLUMNS[3:-1] if r.get(k, "") != "")
                      + (f"  [{len(r['notes'])} notes]" if r["notes"] else "") + ("" if done != "" else "  NOT REACHED"))
                time.sleep(args.pause)
    finally:
        board.send("off")
        pc_connect(args.home_ssid, interface)
        time.sleep(1)
        board.close()
        events.close()
        with open(out / "results.csv", "w", newline="", encoding="utf-8") as f:
            wr = csv.DictWriter(f, fieldnames=COLUMNS, extrasaction="ignore")
            wr.writeheader()
            for r in rows:
                wr.writerow({**r, "notes": " || ".join(r.get("notes", []))})
    summarize(rows)
    print(f"logs: {out}")
    return 0


def summarize(rows: list[dict]) -> None:
    for leg in ("ap", "sta"):
        legs = [r for r in rows if r["leg"] == leg]
        if not legs:
            continue
        reached = [r["pc_ping"] for r in legs if r.get("pc_ping", "") != ""]
        print(f"{leg}: {len(reached)}/{len(legs)} reached", end="")
        if reached:
            reached.sort()
            print(f", ping after median {reached[len(reached) // 2]} s, max {reached[-1]} s", end="")
        print()
        cols = [c for c in COLUMNS[3:-2] if any(r.get(c, "") != "" for r in legs) and c not in ("board_ip",)]
        for c in cols:
            v = sorted(r[c] for r in legs if r.get(c, "") != "")
            print(f"  {c:16s} median {v[len(v) // 2]:6.2f} s  max {v[-1]:6.2f} s  ({len(v)}x)")


def console(args: argparse.Namespace) -> int:
    out = Path(args.out or ROOT / "build" / "wifi_cycle" / "console")
    out.mkdir(parents=True, exist_ok=True)
    board = Board(args.port, out, args.reset)
    shown = 0

    def show() -> None:
        nonlocal shown
        for _, text in board.since(shown):
            print(text)
            shown += 1

    threading.Thread(target=lambda: [(show(), time.sleep(0.2)) for _ in iter(int, 1)], daemon=True).start()
    try:
        for command in sys.stdin:
            board.send(command.strip())
    except KeyboardInterrupt:
        pass
    time.sleep(args.linger)
    board.close()
    return 0


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default="COM11")
    ap.add_argument("--reset", action="store_true", help="reset the board first (RTS)")
    ap.add_argument("--out")
    sub = ap.add_subparsers(dest="what", required=True)
    c = sub.add_parser("cycle")
    c.add_argument("--home-ssid", required=True)
    c.add_argument("--cycles", type=int, default=5)
    c.add_argument("--timeout", type=float, default=60)
    c.add_argument("--pause", type=float, default=3)
    c.add_argument("--tap", type=int, default=1, help="0 no frames, 1 the device's, 2 also beacons/probe responses")
    k = sub.add_parser("console")
    k.add_argument("--linger", type=float, default=3, help="seconds to keep reading after stdin ends")
    args = ap.parse_args()
    return cycle(args) if args.what == "cycle" else console(args)


if __name__ == "__main__":
    sys.exit(main())
