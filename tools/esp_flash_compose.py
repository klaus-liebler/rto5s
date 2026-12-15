#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Puts ESP32-S3 images (tools/esp_image.py) at their flash offsets into one flash image, the rest
erased (0xFF): the boot selector at 0 and firmware in its slots (rtos/port/esp32s3/boot.hpp).

  esp_flash_compose.py out.bin 0x0=boot_selector.img 0x20000=app.img [--size 16MB]

Without --size the image ends behind the last part (for esptool write-flash at 0); with it, it is
padded to the whole flash (QEMU -drive). Parts must not overlap.
"""
from __future__ import annotations

import argparse
from pathlib import Path

SIZES = {"4MB": 4 << 20, "8MB": 8 << 20, "16MB": 16 << 20}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out", type=Path)
    ap.add_argument("parts", nargs="+", help="OFFSET=FILE")
    ap.add_argument("--size", choices=SIZES)
    args = ap.parse_args()
    parts = []
    for p in args.parts:
        offset, _, name = p.partition("=")
        data = Path(name).read_bytes()
        parts.append((int(offset, 0), data, name))
    parts.sort()
    end = 0
    for offset, data, name in parts:
        if offset < end:
            raise SystemExit(f"{name} at {offset:#x} overlaps the part before it (ends at {end:#x})")
        end = offset + len(data)
    size = SIZES[args.size] if args.size else end
    if end > size:
        raise SystemExit(f"the parts end at {end:#x}, behind the flash ({size:#x})")
    image = bytearray(b"\xff" * size)
    for offset, data, _ in parts:
        image[offset:offset + len(data)] = data
    args.out.write_bytes(image)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
