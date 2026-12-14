#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Symbolizes a radio register trace of the ESP32-S3 QEMU model (docs/esp32s3-wifi-open.md).

  ESP32S3_MMIO_TRACE=trace.txt python emulation/run.py qemu <firmware.flash.bin> ...
  python tools/wifi_trace.py <nm> trace.txt <firmware.elf> [<rom.elf>] [--max N]

Each trace line is "<R|W> <address> <value> <size> <pc> <a0> <ns>" (QEMU patch 0037). The output
names the function at pc and its caller (a0), the register's block and offset, and collapses runs
of identical accesses (polling loops) into one line with a count. "D" lines (memory a written
value points to: descriptors and their buffers) are printed under the access as they are.
"""
import bisect
import subprocess
import sys

BLOCKS = [
    (0x60033000, 0x60034000, "MAC"),
    (0x60034000, 0x60035000, "MAC2"),
    (0x60035000, 0x60036000, "WDEV"),
    (0x60005000, 0x60006000, "FE2"),
    (0x60006000, 0x60007000, "FE"),
    (0x6000E000, 0x6000F000, "I2C_ANA_MST"),
    (0x60011000, 0x60012000, "BT"),
    (0x6001C000, 0x6001CC00, "AGC"),
    (0x6001CC00, 0x6001D000, "NRX"),
    (0x6001D000, 0x6001E000, "BB"),
    (0x60026000, 0x60027000, "SYSCON"),
]


class Symbols:
    def __init__(self, nm: str, elves: list[str]) -> None:
        table = {}
        for elf in elves:
            out = subprocess.run([nm, "-n", "--defined-only", elf], capture_output=True, text=True).stdout
            for line in out.splitlines():
                f = line.split()
                if len(f) == 3 and f[1] in "TtWw":
                    table.setdefault(int(f[0], 16), f[2])
        self.addresses = sorted(table)
        self.names = [table[a] for a in self.addresses]

    def __call__(self, address: int) -> str:
        i = bisect.bisect_right(self.addresses, address) - 1
        if i < 0:
            return f"{address:08x}"
        return f"{self.names[i]}+{address - self.addresses[i]:#x}"


def block(address: int) -> str:
    for lo, hi, name in BLOCKS:
        if lo <= address < hi:
            return f"{name}+{address - lo:#05x}"
    return f"{address:08x}"


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    limit = int(sys.argv[sys.argv.index("--max") + 1]) if "--max" in sys.argv else None
    if limit is not None:
        args.remove(str(limit))
    if len(args) < 3:
        print(__doc__)
        return 2
    symbol = Symbols(args[0], args[2:])
    previous, count, printed = None, 0, 0

    def flush() -> None:
        nonlocal printed
        if previous is None:
            return
        kind, address, value, _, pc, a0 = previous
        repeat = f"  x{count}" if count > 1 else ""
        print(f"{kind} {block(address):18s} {value:08x}  {symbol(pc)}  <- {symbol(a0)}{repeat}")
        printed += 1

    with open(args[1]) as trace:
        for line in trace:
            f = line.split()
            if not f or (f[0] != "D" and len(f) < 7):  # the last line of a killed run may be cut
                continue
            if f[0] == "D":  # memory a register value points to (descriptor or buffer)
                flush()
                previous, count = None, 0
                print(f"    mem {f[1]}: {' '.join(f[2:])}")
                continue
            key = (f[0], int(f[1], 16), int(f[2], 16), f[3], int(f[4], 16), int(f[5], 16))
            if key == previous:
                count += 1
                continue
            flush()
            if limit is not None and printed >= limit:
                return 0
            previous, count = key, 1
    flush()
    return 0


if __name__ == "__main__":
    sys.exit(main())
