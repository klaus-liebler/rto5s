#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The figures of footprints.py for images built with link-time optimisation.

    python performance_comparisons/tools/footprints_lto.py [--ref build/perfcmp-h743] [--lto build/perfcmp-h743-lto]

With LTO the link map names no source file any more: all code comes from ltrans objects. The same image
built without LTO tells which functions and objects belong to a component (kept or discarded sections of
its files); the LTO image's sections with these names are its share. Code of the component that LTO inlined
into other functions (main() ends up in the reset handler) shows as their growth against the reference
build, less the same growth in perfcmp_size_baseline; it counts for the component. "image" is the whole
image minus perfcmp_size_baseline: it needs no names, but includes the test application and the C library
(and for the rto5s USB image the kernel). Where both images hold the same application, prefer it.

The rto5s OPC UA server comes from fcu_net, by its names only: growth elsewhere in that image is not its own.
For the base namespace 0, join kBaseNodes/kBaseReferences instead of kNs0LiveNodes/kNs0Full in apps/net/main.cpp.
"""
import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import map_sizes  # noqa: E402

PREFIX = re.compile(r"^\.(?:text|rodata|data\.rel\.ro|data|bss|noinit|dma\w*|ARM\.ex\w+)(?:\.(?:startup|unlikely|hot|exit))?\.?")
SUFFIX = re.compile(r"\.(?:constprop|isra|part|lto_priv|cold|str\d|cst\d|\d).*$")
SECTION = re.compile(r"^ (\.[^\s]+)(?:\s+0x[0-9a-f]+\s+0x[0-9a-f]+\s+(\S.*))?$")
CONT = re.compile(r"^\s+0x[0-9a-f]+\s+0x[0-9a-f]+\s+(\S.*)$")


def symbol(section: str) -> str:
    return SUFFIX.sub("", PREFIX.sub("", section))


def all_sections(path: Path):
    """(file, section) of every input section, the discarded ones included."""
    pending = None
    for line in open(path, encoding="utf-8", errors="replace"):
        line = line.rstrip("\n")
        if m := SECTION.match(line):
            pending = m[1]
            if m[2]:
                yield m[2].strip(), pending
                pending = None
        elif pending and (m := CONT.match(line)):
            yield m[1].strip(), pending
            pending = None
        else:
            pending = None


def by_name(path: Path, with_main: bool = True) -> dict[str, int]:
    """Flash per function or object; main() counts with the reset handler LTO inlines it into, or not at all."""
    out: dict[str, int] = {}
    for (file, section), (f, _) in map_sizes.parse(str(path)).items():
        name = symbol(section)
        if ".a(" in file and "libperfcmp" not in file and "librtos" not in file:
            continue  # the C library
        if name == "main":
            if not with_main:
                continue
            name = "rtos_reset_body"
        out[name] = out.get(name, 0) + f
    return out


def names(ref: Path, file_rx: str, section_rx: str) -> set[str]:
    return {symbol(s) for f, s in all_sections(ref) if re.search(file_rx, f) and re.search(section_rx, s)} - {""}


def share(ref: Path, lto: Path, file_rx: str, section_rx: str = "") -> tuple[int, int]:
    mine = names(ref, file_rx, section_rx) - {"main"}
    flash = ram = 0
    for (file, section), (f, r) in map_sizes.parse(str(lto)).items():
        if "ltrans" in file and symbol(section) in mine:
            flash, ram = flash + f, ram + r
    return flash, ram


def growth(ref: Path, lto: Path, base_ref: Path, base_lto: Path, file_rx: str, section_rx: str) -> int:
    """Flash by which the functions outside the component grew with LTO, more than in the baseline image."""
    mine = names(ref, file_rx, section_rx)
    # main() belongs to the component (the rto5s IP stack is instantiated there): all of it is growth
    a, b, c, d = by_name(ref, "main" not in mine), by_name(lto), by_name(base_ref), by_name(base_lto)
    return sum(max(0, size - a[n] - max(0, d.get(n, 0) - c.get(n, 0)))
               for n, size in b.items() if n and n not in mine and n in a)


def image(path: Path) -> int:
    return sum(f for f, _ in map_sizes.parse(str(path)).values())


USB = (r"3usb|UsbOtg|UsbDevice|UsbHardware|OTG_FS|L3acm|L6device|L10controller|L9functions|configuration"
       r"|device_descriptor|L7strings|acm_info")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref", type=Path, default=Path("build/perfcmp-h743"), help="build tree without LTO")
    ap.add_argument("--lto", type=Path, default=Path("build/perfcmp-h743-lto"), help="the same with LTO")
    args = ap.parse_args()
    images = [("IP stack", "rto5s", "perfcmp_net_rto5s", r"net_footprint_rto5s", r"^(?!\.dma)"),
              ("IP stack", "lwIP", "perfcmp_net_lwip", r"libperfcmp_lwip", ""),
              ("IP stack", "lwIP, no assertions", "perfcmp_net_lwip_noassert", r"libperfcmp_lwip", ""),
              ("USB CDC-ACM + driver", "rto5s", "perfcmp_usb_rto5s", r"usb_echo", USB),
              ("USB CDC-ACM + driver", "TinyUSB", "perfcmp_usb_tinyusb", r"libperfcmp_tinyusb|usb_footprint_tinyusb", "")]
    images += [("OPC UA server", f"open62541 {ns}", f"perfcmp_open62541_{ns}", r"libperfcmp_o6lib", "")
               for ns in ("MINIMAL", "REDUCED", "FULL")]
    pc = "performance_comparisons"
    print("| Component | Project | Flash B | with LTO | RAM B | with LTO | image B | with LTO |")
    print("|---|---|---:|---:|---:|---:|---:|---:|")
    base = [image(t / pc / "perfcmp_size_baseline.map") for t in (args.ref, args.lto)]
    for component, project, name, frx, srx in images:
        ref, lto = args.ref / pc / f"{name}.map", args.lto / pc / f"{name}.map"
        sizes = map_sizes.parse(str(ref))
        f = r = 0
        for (file, section), (fl, ra) in sizes.items():
            if re.search(frx, file) and re.search(srx, section):
                f, r = f + fl, r + ra
        lf, lr = share(ref, lto, frx, srx)
        lf += growth(ref, lto, *(t / pc / "perfcmp_size_baseline.map" for t in (args.ref, args.lto)), frx, srx)
        print(f"| {component} | {project} | {f} | {lf} | {r} | {lr} | {image(ref) - base[0]} | {image(lto) - base[1]} |")
    ref, lto = (next(t.rglob("fcu_net.map")) for t in (args.ref, args.lto))
    server = r"5opcua|OpcUa|ua_app|ua_ref|ua_space|ua_nodes"
    mine = names(ref, r"librtos_opcua", "") | names(ref, r"fcu_net.dir/main.cpp", server)
    f = sum(size for n, size in by_name(ref).items() if n in mine)
    lf = sum(size for n, size in by_name(lto).items() if n in mine or re.search(server, n))
    print(f"| OPC UA server | rto5s | {f} | {lf} | - | - | - | - |")
    return 0


if __name__ == "__main__":
    sys.exit(main())
