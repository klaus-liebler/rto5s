#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end test of the W5500 driver (docs/w5500.md) in Renode, over the TAP network.

  w5500_test.py <fcu_w5500.elf> [renode.exe]

The firmware apps/w5500 runs on the STM32H563 model, the W5500 model (renode/W5500.cs) hangs on its
SPI1 pins and on the TAP adapter "rtoos-tap". The PC is the peer, with its own IP stack:
  DHCP lease, ping with 32 and 1472 bytes, the HTTP page, 100 KB byte by byte (one after the other
  and three at a time with pings in between), few CPU instructions per download, the cable pulled and plugged in again, and at the
  end the driver's error counters and the model's protocol violations, all 0.
Exit code 0 if every check passed, 77 (CTest: skipped) without the TAP adapter (net_test.py).
"""
from __future__ import annotations

import json
import re
import socket
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import net_test  # noqa: E402
from net_test import DEVICE_IP, HOST_IP, RENODE, SKIPPED, check  # noqa: E402

DATA_BYTES = 100 * 1024
DATA = bytes(ord("!") + (i * 7 + i // 251) % 94 for i in range(DATA_BYTES))  # apps/w5500/main.cpp: data_byte()
MODEL = "sysbus.gpioPortE.w5500"
# Instructions for one GET /data: 2.6 million measured with the frames by DMA, 11 million when the network
# thread polls the SPI while they move. A count of the emulator, not a figure for the hardware.
CPU_LIMIT = 5_000_000


class Monitor:
    """Renode's monitor on a TCP port."""

    def __init__(self, port: int):
        deadline = time.monotonic() + 30
        while True:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=1)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.2)
        self.sock.settimeout(0.5)
        self._read()

    def _read(self) -> str:
        data = b""
        try:
            while chunk := self.sock.recv(4096):
                data += chunk
        except socket.timeout:
            pass
        return re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", data.decode("utf-8", "replace"))

    def command(self, text: str) -> str:
        self.sock.sendall(text.encode() + b"\n")
        return self._read()

    def number(self, name: str) -> int | None:
        m = re.search(r"0x([0-9A-Fa-f]+)", self.command(f"{MODEL} {name}"))
        return int(m.group(1), 16) if m else None

    def instructions(self) -> int:
        """Instructions the CPU has executed; while it waits for an interrupt (WFI) none are counted."""
        m = re.search(r"0x([0-9A-Fa-f]+)", self.command("sysbus.cpu ExecutedInstructions"))
        return int(m.group(1), 16) if m else 0


def ping(size: int, count: int = 3) -> tuple[bool, str]:
    r = subprocess.run(["ping", "-n", str(count), "-l", str(size), "-f", "-w", "3000", DEVICE_IP], capture_output=True,
                       text=True, encoding="cp850")
    answers = r.stdout.count("TTL=")
    return answers == count, f"{answers} of {count}"


def get(path: str, timeout: float = 30) -> tuple[int, bytes]:
    with socket.create_connection((DEVICE_IP, 80), timeout=timeout) as s:
        s.sendall(f"GET {path} HTTP/1.1\r\nHost: {DEVICE_IP}\r\n\r\n".encode())
        data = b""
        while chunk := s.recv(65536):
            data += chunk
    head, _, body = data.partition(b"\r\n\r\n")
    length = re.search(rb"Content-Length: (\d+)", head)
    if length is None or int(length.group(1)) != len(body):
        raise ValueError(f"{path}: {len(body)} bytes, head {head!r}")
    return int(head.split()[1]), body


def main() -> int:
    elf = Path(sys.argv[1])
    renode = Path(sys.argv[2]) if len(sys.argv) > 2 else RENODE
    if not net_test.tap_present():
        print(f"skipped: no network adapter with {HOST_IP} (run emulation/renode/setup-tap.ps1)", flush=True)
        return SKIPPED
    net_test.RESC = "fcu-w5500.resc"
    stop = threading.Event()
    dhcp_log: list[str] = []
    threading.Thread(target=net_test.dhcp_server, args=(stop, dhcp_log), daemon=True).start()
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        monitor_port = s.getsockname()[1]
    with ThreadPoolExecutor(1) as background:
        connection = background.submit(Monitor, monitor_port)
        proc, console = net_test.start_renode(renode, elf, monitor_port)
    try:
        monitor = connection.result()
        if not check("the chip answers (VERSIONR, MACRAW socket)", console.wait_for("w5500: found", 60)):
            return 1
        check("link up, 100 Mbit/s full duplex", console.wait_for("w5500: link up, 100 Mbit/s full duplex", 30))
        if not check("DHCP lease", console.wait_for(f"dhcp: bound {DEVICE_IP}", 30), f"server saw {dhcp_log}"):
            return 1
        check("ping", *ping(32))
        check("ping with 1472 bytes (full frames both ways)", *ping(1472))

        status, page = get("/")
        check("GET /", status == 200 and b"rto5s" in page, f"status {status}, {len(page)} bytes")
        check("GET /missing: 404", get("/missing")[0] == 404)
        t0 = time.monotonic()
        status, body = get("/data")
        dt = time.monotonic() - t0
        check("GET /data, byte-exact", status == 200 and body == DATA, f"{len(body)} bytes in {dt:.1f} s")

        before, t0 = monitor.instructions(), time.monotonic()
        body = get("/data")[1]
        dt, used = time.monotonic() - t0, monitor.instructions() - before
        check("CPU: the thread sleeps while the SPI moves the frames", body == DATA and used < CPU_LIMIT,
              f"{used / 1e6:.1f} million instructions for 100 KB in {dt:.1f} s")

        bodies: list[bytes] = []
        threads = [threading.Thread(target=lambda: bodies.append(get("/data", 60)[1])) for _ in range(3)]
        for t in threads:
            t.start()
        pings = ping(1000, 3)
        for t in threads:
            t.join()
        check("three downloads at a time, byte-exact", bodies == [DATA] * 3, f"{[len(b) for b in bodies]} bytes")
        check("pings during the downloads", *pings)

        monitor.command(f"{MODEL} Link false")
        check("cable pulled: link down", console.wait_for("w5500: link down", 20))
        requests = len(dhcp_log)
        monitor.command(f"{MODEL} Link true")
        deadline = time.monotonic() + 30
        while len(dhcp_log) == requests and time.monotonic() < deadline:
            time.sleep(0.1)
        check("plugged in again: DHCP asks again", len(dhcp_log) > requests, f"server saw {dhcp_log[requests:]}")
        check("ping after the link change", *ping(1472))

        stats = json.loads(get("/stats")[1])
        print(f"    driver: {stats}", flush=True)
        errors = {k: stats[k] for k in ("rx_errors", "tx_stuck", "recoveries", "spi_errors")}
        check("driver: no errors", not any(errors.values()) and stats["rx_frames"] > 0, str(errors))
        violations, dropped = monitor.number("Violations"), monitor.number("FramesDropped")
        check("model: no protocol violation, no frame lost", violations == 0 and dropped == 0,
              f"violations {violations}, dropped {dropped}")
    finally:
        stop.set()
        proc.kill()
        proc.wait()
    failed = [name for name, ok, _ in net_test.results if not ok]
    print(f"{len(net_test.results) - len(failed)} of {len(net_test.results)} checks passed", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
