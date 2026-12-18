#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compares the radio register accesses of two MMIO traces (docs/esp32s3-wifi-open.md, phase 4).

    wifi_trace_diff.py <reference.sym> <candidate.sym> [--reads] [--context N]

Both files are QEMU traces (ESP32S3_MMIO_TRACE), raw or symbolized by tools/wifi_trace.py. The radio
model answers deterministically, so replacing a library function by an own one is correct when
the sequence of writes (block, offset, value) stays the same; --reads compares the reads too.
Who made an access (the pc and caller columns) is ignored: that is what changes. Registers that
count time (TIMERS) are compared without their values: own code runs a different number of
instructions, and QEMU's clock (-icount) follows instructions. Values of the MAC/WDEV block that
point into internal SRAM (directly, or as a 20-bit offset from 0x3FC00000 with the control bits
30..31 set or clear: the DMA lists) are compared as "pointer" plus their control bits: they move with the link layout, e.g. when an own function replaces
one of libphy's IRAM functions and the data behind IRAM starts lower. Prints "same"
and exits 0, or prints the first difference with the lines around it and exits 1.

--until-shorter compares the traces as far as the shorter one goes: for traces of runs that
QEMU's runner stops after the application's result line, at a moment that depends on the host
(the radio keeps working: timers, tracking). A last line without its line end (the trace was
cut while it was written) is left out.

--mac-async compares the MAC/WDEV block (0x60033000..0x60035FFF) without its order: both traces
must hold the same set of accesses (register, value). All other accesses still compare one by one
and in order. The MAC's accesses come from the own driver in both firmwares, partly from its
interrupt handler, and received frames arrive at fixed times of the virtual clock: own code that
runs a few instructions more or less moves such an interrupt, or one more turn of a polling loop,
to another place between the thread's accesses without any difference in what is done.
"""
import argparse
import sys


# Free-running counters: WDEV 0x000 (microsecond counter, read by libphy's phy_2448m_spur_pwr
# around a spur measurement).
TIMERS = {"60035000", "wdev+0x000"}


def is_mac(address: str) -> bool:
    try:
        a = int(address, 16)
    except ValueError:
        return address.startswith(("mac+", "wdev+"))
    return 0x60033000 <= a < 0x60036000


def is_sram_pointer(value: str) -> bool:
    try:
        v = int(value, 16)
    except ValueError:
        return False
    if v & 0x3FF00000 == 0:
        v = 0x3FC00000 + (v & 0xFFFFF)
    return 0x3FC88000 <= v < 0x3FD00000


def pointer(value: str) -> str:
    v = int(value, 16)
    return f"pointer+{v >> 30}" if v & 0x3FF00000 == 0 else "pointer"


def accesses(path: str, reads: bool) -> list[tuple[tuple[str, str, str], str]]:
    out = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if not line.endswith("\n"):
                break
            p = line.split()
            if len(p) < 3 or p[0] not in ("R", "W") or (p[0] == "R" and not reads):
                continue
            value = "*" if p[1].lower() in TIMERS else p[2]
            if is_mac(p[1].lower()) and is_sram_pointer(p[2]):
                value = pointer(p[2])
            out.append(((p[0], p[1].lower(), value), line.rstrip()))
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("reference")
    ap.add_argument("candidate")
    ap.add_argument("--reads", action="store_true", help="compare reads as well")
    ap.add_argument("--context", type=int, default=5)
    ap.add_argument("--until-shorter", action="store_true", help="compare as far as the shorter trace goes")
    ap.add_argument("--mac-async", action="store_true", help="compare the MAC block as a set, not in order")
    args = ap.parse_args()
    a = accesses(args.reference, args.reads)
    b = accesses(args.candidate, args.reads)
    if args.mac_async:
        mac_a, mac_b = ({k for k, _ in t if is_mac(k[1])} for t in (a, b))
        if mac_a != mac_b:
            print("MAC accesses only in the reference:", sorted(mac_a - mac_b))
            print("MAC accesses only in the candidate:", sorted(mac_b - mac_a))
            return 1
        print(f"MAC: same {len(mac_a)} distinct accesses")
        a, b = ([e for e in t if not is_mac(e[0][1])] for t in (a, b))
    n = min(len(a), len(b))
    for i in range(n):
        if a[i][0] != b[i][0]:
            print(f"first difference at access {i} of {len(a)} / {len(b)}")
            lo, hi = max(0, i - args.context), i + args.context + 1
            print("reference:")
            for k, (_, l) in enumerate(a[lo:hi], lo):
                print(f"  {'>' if k == i else ' '} {l}")
            print("candidate:")
            for k, (_, l) in enumerate(b[lo:hi], lo):
                print(f"  {'>' if k == i else ' '} {l}")
            return 1
    if len(a) != len(b) and not args.until_shorter:
        print(f"same for {n} accesses, then the reference has {len(a)}, the candidate {len(b)}")
        return 1
    print(f"same ({n} accesses)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
