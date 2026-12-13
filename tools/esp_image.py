#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Turns an ESP32-S3 ELF into a boot image that the chip's ROM loads directly (no second-stage
bootloader), and optionally into a whole flash image for QEMU.

  esp_image.py firmware.elf firmware.img                 flash contents from offset 0 (write it there)
  esp_image.py firmware.elf firmware.img --flash 16MB    ... padded to a 16 MB flash image (QEMU -drive)

The image has two parts (port/esp32s3/esp32s3.ld):
  boot image  at flash offset 0: the RAM segments. The ROM reads it, copies every segment to its
              load address and jumps to the ELF's entry point. The ROM's own data must stay intact
              while it loads: the segments must end below 0x3FCE9700 (DRAM view) / 0x403D9700 (IRAM
              view) - the ROM's stacks and .bss lie above (ESP-IDF bootloader.ld.in, esp32s3).
  flash part  at the ELF symbol _rtos_xip_flash_offset: the segments on the instruction bus
              (0x42000000..) and the data bus (0x3C000000..), each at offset + (address - bus base).
              The ROM does not map flash; the firmware's start-up does (rtos/port/esp32s3/xip.hpp).

Format (ESP32-S3 Technical Reference Manual, "Boot Control"; esptool's image format):
  header      0xE9, segment count, SPI mode, flash size << 4 | flash frequency, entry (LE u32)
  ext. header WP pin 0xEE, 3 bytes SPI pin drive, chip id (u16, ESP32-S3 = 9), min. revision (u8),
              min./max. full revision (u16 each), 4 reserved bytes, hash appended (u8)
  segments    load address (u32), length (u32, multiple of 4), data
  checksum    zero padding to 16-byte alignment, the last byte = 0xEF XOR every segment data byte
  SHA-256     of everything before it (hash appended = 1)
"""
from __future__ import annotations

import argparse
import hashlib
import struct
import sys
from pathlib import Path

CHIP_ID_ESP32S3 = 9
ESP_CHECKSUM_MAGIC = 0xEF
FLASH_SIZES = {"1MB": 0, "2MB": 1, "4MB": 2, "8MB": 3, "16MB": 4, "32MB": 5}
SPI_DIO = 2
FREQ_80M = 0xF

# RAM the ROM may load into, in the CPU's views (Data bus / Instruction bus of SRAM0..2)
RAM_RANGES = [(0x3FC88000, 0x3FCE9700), (0x40370000, 0x403D9700)]
# flash through the caches: instruction bus and data bus (soc.h SOC_IROM_LOW, SOC_DROM_LOW), 32 MB each
FLASH_BUSES = [0x42000000, 0x3C000000]
BUS_SIZE = 0x02000000

SHT_PROGBITS, SHT_NOBITS = 1, 8
PT_LOAD = 1


def load_segments(elf: bytes) -> tuple[int, list[tuple[int, bytes]]]:
    """(entry, [(address, data)]) of the loadable program headers with file data."""
    if elf[:4] != b"\x7fELF" or elf[4] != 1 or elf[5] != 1:
        raise SystemExit("not a 32-bit little-endian ELF")
    (e_entry, e_phoff, e_phentsize, e_phnum) = (struct.unpack_from("<I", elf, 0x18)[0],
                                                struct.unpack_from("<I", elf, 0x1C)[0],
                                                struct.unpack_from("<H", elf, 0x2A)[0],
                                                struct.unpack_from("<H", elf, 0x2C)[0])
    segments = []
    for i in range(e_phnum):
        p_type, p_offset, _vaddr, p_paddr, p_filesz, _memsz, _flags, _align = struct.unpack_from(
            "<8I", elf, e_phoff + i * e_phentsize)
        if p_type != PT_LOAD or p_filesz == 0:
            continue
        segments.append((p_paddr, elf[p_offset:p_offset + p_filesz]))
    segments.sort()
    return e_entry, segments


def symbol(elf: bytes, name: str) -> int | None:
    """Value of a symbol in the ELF's .symtab."""
    e_shoff, = struct.unpack_from("<I", elf, 0x20)
    e_shentsize, e_shnum = struct.unpack_from("<HH", elf, 0x2E)
    sections = [struct.unpack_from("<10I", elf, e_shoff + i * e_shentsize) for i in range(e_shnum)]
    for sh in sections:
        if sh[1] != 2:  # SHT_SYMTAB
            continue
        strtab = sections[sh[6]]
        for off in range(sh[4], sh[4] + sh[5], 16):
            st_name, st_value = struct.unpack_from("<II", elf, off)
            end = elf.index(b"\0", strtab[4] + st_name)
            if elf[strtab[4] + st_name:end] == name.encode():
                return st_value
    return None


def flash_bus(addr: int) -> int | None:
    return next((base for base in FLASH_BUSES if base <= addr < base + BUS_SIZE), None)


def flash_part(segments: list[tuple[int, bytes]]) -> bytes:
    """The XIP segments laid out from page 0 of the buses (the offset into the flash part)."""
    part = bytearray()
    for addr, data in segments:
        offset = addr - flash_bus(addr)
        if offset < len(part):
            raise SystemExit(f"flash segment 0x{addr:08x} overlaps another one in the shared MMU pages")
        part += b"\xff" * (offset - len(part)) + data
    return bytes(part)


# SRAM0/SRAM1 through the instruction bus are the same memory as through the data bus, 0x6F0000 lower
IRAM = (0x40370000, 0x403E0000)
IRAM_TO_DRAM = 0x6F0000


def check_sram_overlap(segments: list[tuple[int, bytes]]) -> None:
    """RAM segments must not share bytes, also not through the two buses' views of one SRAM: a
    section the linker script does not place (an orphan, e.g. libstdc++'s .gcc_except_table) lands
    behind the code, on the bytes of .data (esp32s3_ram.ld; the kernel's data was overwritten)."""
    spans = sorted((addr - IRAM_TO_DRAM if IRAM[0] <= addr < IRAM[1] else addr, len(data), addr) for addr, data in segments)
    for (a, n, orig_a), (b, _, orig_b) in zip(spans, spans[1:]):
        if a + n > b:
            raise SystemExit(f"RAM segments 0x{orig_a:08x} (+{n}) and 0x{orig_b:08x} overlap in SRAM "
                             "(seen through the instruction and the data bus): a section the linker script does not place?")


def merge(segments: list[tuple[int, bytes]]) -> list[tuple[int, bytes]]:
    """Adjacent segments become one (fewer headers, the ROM allows 16)."""
    out: list[tuple[int, bytes]] = []
    for addr, data in segments:
        if out and out[-1][0] + len(out[-1][1]) == addr:
            out[-1] = (out[-1][0], out[-1][1] + data)
        else:
            out.append((addr, data))
    return out


def build_image(entry: int, segments: list[tuple[int, bytes]], flash_size: str) -> bytes:
    if not 0 < len(segments) <= 16:
        raise SystemExit(f"{len(segments)} segments: the ROM loads 1 to 16")
    for addr, data in segments:
        end = addr + len(data)
        if not any(lo <= addr and end <= hi for lo, hi in RAM_RANGES):
            raise SystemExit(f"segment 0x{addr:08x}..0x{end:08x} lies outside the RAM the ROM may load into")
    image = bytearray(struct.pack("<BBBBI", 0xE9, len(segments), SPI_DIO, FLASH_SIZES[flash_size] << 4 | FREQ_80M, entry))
    image += struct.pack("<B3sHBHH4sB", 0xEE, b"\0\0\0", CHIP_ID_ESP32S3, 0, 0, 0xFFFF, b"\0" * 4, 1)
    checksum = ESP_CHECKSUM_MAGIC
    for addr, data in segments:
        data = data + b"\0" * (-len(data) % 4)
        image += struct.pack("<II", addr, len(data)) + data
        for b in data:
            checksum ^= b
    image += b"\0" * (15 - len(image) % 16)
    image.append(checksum)
    image += hashlib.sha256(image).digest()
    return bytes(image)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("elf", type=Path)
    ap.add_argument("image", type=Path)
    ap.add_argument("--flash", choices=list(FLASH_SIZES), help="pad to a whole flash image of this size (QEMU)")
    args = ap.parse_args()
    elf = args.elf.read_bytes()
    entry, segments = load_segments(elf)
    ram = [seg for seg in segments if flash_bus(seg[0]) is None]
    xip = sorted((seg for seg in segments if flash_bus(seg[0]) is not None), key=lambda seg: seg[0] - flash_bus(seg[0]))
    check_sram_overlap(ram)
    image = build_image(entry, merge(ram), args.flash or "16MB")
    if xip:
        xip_offset = symbol(elf, "_rtos_xip_flash_offset")
        if xip_offset is None or xip_offset % 0x10000:
            raise SystemExit("flash segments need _rtos_xip_flash_offset (a multiple of 64 KB) in the ELF")
        if len(image) > xip_offset:
            raise SystemExit(f"boot image ({len(image)} bytes) runs into the flash part at 0x{xip_offset:x}")
        image += b"\xff" * (xip_offset - len(image)) + flash_part(xip)
    if args.flash:
        size = 1 << (20 + FLASH_SIZES[args.flash])
        image += b"\xff" * (size - len(image))
    args.image.write_bytes(image)
    return 0


if __name__ == "__main__":
    sys.exit(main())
