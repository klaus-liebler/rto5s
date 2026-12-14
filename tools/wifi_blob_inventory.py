#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Inventory of the ESP32-S3 Wi-Fi blobs: which functions name which MMIO pages.

  python tools/wifi_blob_inventory.py <objdump> <nm> <esp-idf> <linked.elf> [<rom.elf>]

<linked.elf> is a Wi-Fi firmware of the esp32s3 tree (e.g. esp32s3_wifi_scan.elf), <rom.elf> the
chip ROM with symbols (esp-rom-elfs, esp32s3_rev0_rom.elf). For every function of libpp,
libnet80211, libphy, libcoexist and libcore that is linked into the firmware (and for every ROM
function) it collects the literal-pool constants in 0x60000000..0x600FFFFF and prints, per 4 KB
page, how many functions and distinct addresses there are.

This is a lower bound and a map, not a register list: accesses through a base pointer plus an
offset show only the base. It reads symbol names and constants, never code, so its output is
documentation of behaviour (see docs/esp32s3-wifi-open.md, "Method").
"""
import collections
import re
import subprocess
import sys
from pathlib import Path

LIBS = {
    "libpp": "esp_wifi/lib/esp32s3/libpp.a",
    "libnet80211": "esp_wifi/lib/esp32s3/libnet80211.a",
    "libcore": "esp_wifi/lib/esp32s3/libcore.a",
    "libphy": "esp_phy/lib/esp32s3/libphy.a",
    "libcoexist": "esp_coex/lib/esp32s3/libcoexist.a",
}
FUNCTION = re.compile(r"^([0-9a-f]+) <([^>]+)>:")
LITERAL = re.compile(r"\((6[0-9a-f]{7})[ )]")


def defined_functions(nm: str, archive: Path) -> set[str]:
    out = subprocess.run([nm, "--defined-only", str(archive)], capture_output=True, text=True).stdout
    return {f[2] for f in (line.split() for line in out.splitlines()) if len(f) == 3 and f[1] in "TtWw"}


def pages(objdump: str, elf: Path, owner) -> dict:
    text = subprocess.run([objdump, "-d", str(elf)], capture_output=True, text=True, errors="replace").stdout
    result = collections.defaultdict(lambda: collections.defaultdict(lambda: (set(), set())))
    current = None
    for line in text.splitlines():
        if m := FUNCTION.match(line):
            current = m.group(2)
            continue
        for value in LITERAL.findall(line):
            v = int(value, 16)
            if 0x60000000 <= v < 0x60100000 and (lib := owner(current)):
                fns, regs = result[lib][v & ~0xFFF]
                fns.add(current)
                regs.add(v)
    return result


def report(result: dict) -> None:
    for lib in sorted(result):
        print(f"== {lib}")
        for page, (fns, regs) in sorted(result[lib].items()):
            print(f"  {page:#010x}  {len(fns):4d} functions  {len(regs):4d} addresses  e.g. {', '.join(sorted(fns)[:4])}")


def main() -> int:
    if len(sys.argv) not in (5, 6):
        print(__doc__)
        return 2
    objdump, nm, idf, elf = sys.argv[1], sys.argv[2], Path(sys.argv[3]) / "components", Path(sys.argv[4])
    owners: dict[str, str] = {}
    for lib, path in LIBS.items():
        for name in defined_functions(nm, idf / path):
            owners.setdefault(name, lib)
    report(pages(objdump, elf, owners.get))
    if len(sys.argv) == 6:
        report(pages(objdump, Path(sys.argv[5]), lambda name: "rom"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
