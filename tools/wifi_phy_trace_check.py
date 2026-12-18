#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Checks the own PHY functions against libphy's (docs/esp32s3-wifi-open.md, phase 4).

    wifi_phy_trace_check.py <reference.flash.bin> <candidate.flash.bin> <qemu exe> <work dir>

Runs both firmware images (the same application, linked with Espressif's libphy and with
rto5s's own PHY, port/esp32s3/wifi/src/phy_*.cpp) in QEMU with the radio register trace
(ESP32S3_MMIO_TRACE) and the RX pcap of the environment, and compares their register reads and
writes with tools/wifi_trace_diff.py, and their libphy state (the application's "PHYPARAM" lines:
a hash of each 32 bytes of phy_param after the start and after the scan). Passes when both
selftests pass and traces and state are equal. QEMU writes the trace through to the moment the
runner stops it after the result line; the traces are compared as far as the shorter goes. The
MAC's accesses are compared as a set (wifi_trace_diff.py --mac-async: they move with the
timing), everything else in order.
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
RUNNER = os.path.join(HERE, "..", "emulation", "run.py")


def run(image: str, exe: str, trace: str) -> tuple[bool, list[str]]:
    env = dict(os.environ, ESP32S3_MMIO_TRACE=trace)
    r = subprocess.run([sys.executable, RUNNER, "qemu", image, "--platform", "esp32s3", "--exe", exe,
                        "--timeout", "150"], env=env, capture_output=True, text=True, errors="replace")
    sys.stdout.write(r.stdout)
    state = [l.strip() for l in r.stdout.splitlines() if l.startswith("PHYPARAM ")]
    return r.returncode == 0, state


def main() -> int:
    if len(sys.argv) != 5:
        print(__doc__)
        return 2
    reference, candidate, exe, work = sys.argv[1:]
    os.makedirs(work, exist_ok=True)
    ref_trace = os.path.join(work, "phy_reference.trace")
    cand_trace = os.path.join(work, "phy_candidate.trace")
    ref_ok, ref_state = run(reference, exe, ref_trace)
    cand_ok, cand_state = run(candidate, exe, cand_trace)
    if not ref_ok or not cand_ok:
        print("a selftest failed")
        return 1
    if not ref_state or ref_state != cand_state:
        print("phy_param differs (reference / candidate):")
        for a, b in zip(ref_state, cand_state):
            print(f"  {a}  {'' if a == b else '<> ' + b}")
        return 1
    print(f"phy_param same ({len(ref_state)} blocks)")
    return subprocess.run([sys.executable, os.path.join(HERE, "wifi_trace_diff.py"), ref_trace, cand_trace,
                           "--reads", "--until-shorter", "--mac-async"]).returncode


if __name__ == "__main__":
    sys.exit(main())
