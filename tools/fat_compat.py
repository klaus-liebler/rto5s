#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""rtos::fs::Fat against a PC's FAT: dosfstools (mkfs.fat, fsck.fat) and mtools on Linux - in the
rto5s-fuzz Docker image (tools/fuzz/Dockerfile), ctest -R fat_compat in the linux-asan preset.

  fat_compat.py <fat_tool> [--work <dir>]

1. Ours, read by a PC: fat_tool formats an image (FAT12, FAT16, FAT32, and a 140000-sector card that
   gets a partition table) and writes a tree with long, mixed-case, non-ASCII and many names. fsck.fat
   finds nothing to fix, mtools copies the tree out, and it equals what fat_tool lists. Then fat_tool
   renames, removes, appends and creates; fsck.fat and mtools again.
2. A PC's, read by ours: mkfs.fat formats an image of each type, mtools copies a tree in; fat_tool
   lists the same tree. Then fat_tool modifies it, and fsck.fat and mtools check the result.

Exit code 0 = pass.
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

failures = 0


def check(ok: bool, what: str, detail: str = "") -> None:
    global failures
    print(f"{'ok  ' if ok else 'FAIL'} {what}")
    if not ok:
        failures += 1
        if detail:
            print("     " + detail.replace("\n", "\n     "))


def run(*cmd: str, ok_codes=(0,)) -> subprocess.CompletedProcess:
    p = subprocess.run(cmd, capture_output=True, text=True, env={**os.environ, "MTOOLS_SKIP_CHECK": "1", "LC_ALL": "C.UTF-8"})
    if p.returncode not in ok_codes:
        print(f"     $ {' '.join(cmd)}\n     exit {p.returncode}\n{p.stdout}{p.stderr}")
    return p


def listing(root: Path) -> list[str]:
    """A directory tree the way fat_tool lists a volume."""
    out = []
    for p in sorted(root.rglob("*")):
        rel = "/" + p.relative_to(root).as_posix()
        if p.is_dir():
            out.append(f"d {rel}")
        else:
            data = p.read_bytes()
            out.append(f"f {len(data)} {zlib.crc32(data):08x} {rel}")
    return sorted(out)


def fat_list(tool: str, image: Path) -> list[str]:
    p = run(tool, "list", str(image))
    return p.stdout.splitlines() if p.returncode == 0 else [f"<fat_tool list failed: {p.stderr.strip()}>"]


def diff(a: list[str], b: list[str]) -> str:
    sa, sb = set(a), set(b)
    return "only PC: " + repr(sorted(sa - sb)[:8]) + "\nonly ours: " + repr(sorted(sb - sa)[:8])


def partition_of(image: Path, work: Path) -> Path:
    """The FAT volume of an image: the first partition if it has a partition table."""
    data = image.read_bytes()
    if data[510:512] == b"\x55\xAA" and data[0] not in (0xEB, 0xE9) and data[0x1C2] in (0x01, 0x04, 0x06, 0x0B, 0x0C, 0x0E):
        start = int.from_bytes(data[0x1C6:0x1CA], "little") * 512
        size = int.from_bytes(data[0x1CA:0x1CE], "little") * 512
        part = work / (image.stem + ".part")
        part.write_bytes(data[start:start + size])
        return part
    return image


def pc_view(volume: Path, work: Path, name: str) -> list[str]:
    out = work / name
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir()
    p = run("mcopy", "-s", "-n", "-m", "-i", str(volume), "::*", str(out))
    if p.returncode != 0:
        return [f"<mcopy failed: {p.stderr.strip()}>"]
    return listing(out)


def fsck(volume: Path, what: str) -> None:
    p = run("fsck.fat", "-n", "-v", str(volume), ok_codes=(0, 1))
    check(p.returncode == 0 and "Dirty" not in p.stdout, f"{what}: fsck.fat -n finds nothing to fix", p.stdout[-1500:])


def ours_read_by_pc(tool: str, work: Path) -> None:
    for name, sectors, fat_type, spc in (("fat12", 8192, "12", None), ("fat16", 65536, "16", None),
                                         ("fat32", 81920, "32", "1"), ("card", 140000, "auto", None)):
        print(f"--- ours, read by a PC: {name} ({sectors} sectors)")
        image = work / f"{name}.img"
        args = [tool, "make", str(image), str(sectors), fat_type] + ([spc] if spc else [])
        check(run(*args).returncode == 0, f"{name}: fat_tool make")
        volume = partition_of(image, work)
        if name == "card":
            check(volume != image, "card: a partition table with the volume")
        fsck(volume, name)
        ours = fat_list(tool, image)
        pc = pc_view(volume, work, f"{name}.out")
        check(pc == ours and len(ours) > 120, f"{name}: mtools copies out what fat_tool lists ({len(ours)} entries)", diff(pc, ours))
        p = run("mdir", "-i", str(volume), "::/many")
        check("measurement file 000.csv" in p.stdout, f"{name}: mdir shows the long names", p.stdout[:400])
        check(run(tool, "modify", str(image)).returncode == 0, f"{name}: fat_tool modify")
        volume = partition_of(image, work)
        fsck(volume, f"{name} modified")
        ours = fat_list(tool, image)
        pc = pc_view(volume, work, f"{name}.out2")
        check(pc == ours, f"{name} modified: mtools sees what fat_tool lists", diff(pc, ours))
        check(any(l.endswith(" /dir/renamed hello.txt") for l in ours) and not any(l.endswith(" /empty") for l in ours)
              and any(l.endswith(" /many/MEASUREMENT FILE 005.CSV") for l in pc),
              f"{name} modified: renamed, removed, case-only rename seen by the PC")


def make_fixture(root: Path) -> None:
    (root / "Sub Dir" / "deeper").mkdir(parents=True)
    (root / "hello.txt").write_bytes(b"hello, world\n")
    (root / "UPPER.TXT").write_bytes(b"x" * 700)
    (root / "A Long Name From The PC.txt").write_bytes(os.urandom(3000))
    (root / "Sub Dir" / "deeper" / "Grüße €.txt").write_bytes("ä€\n".encode())
    (root / "Sub Dir" / "data.bin").write_bytes(os.urandom(200_000))
    (root / "lots").mkdir()
    for i in range(80):
        (root / "lots" / f"Messwert Nr {i:03d}.csv").write_bytes(os.urandom(i * 11))


def pc_read_by_ours(tool: str, work: Path) -> None:
    fixture = work / "fixture"
    shutil.rmtree(fixture, ignore_errors=True)
    fixture.mkdir()
    make_fixture(fixture)
    expected = listing(fixture)
    for name, kib, fat_type in (("pc12", 4096, "12"), ("pc16", 32768, "16"), ("pc32", 66000, "32")):
        print(f"--- a PC's, read by ours: {name}")
        image = work / f"{name}.img"
        image.unlink(missing_ok=True)
        extra = ["-s", "1"] if fat_type == "32" else []
        check(run("mkfs.fat", "-F", fat_type, *extra, "-n", "PC TEST", "-C", str(image), str(kib)).returncode == 0, f"{name}: mkfs.fat")
        p = run("mcopy", "-s", "-i", str(image), *[str(x) for x in sorted(fixture.iterdir())], "::/")
        check(p.returncode == 0, f"{name}: mcopy the tree in")
        ours = fat_list(tool, image)
        check(ours == expected, f"{name}: fat_tool lists the tree the PC wrote ({len(expected)} entries)", diff(expected, ours))
        # ours changes the PC's volume: rename into a directory, remove, append, a new directory
        check(run(tool, "modify-pc", str(image)).returncode == 0, f"{name}: fat_tool modify-pc")
        ours = fat_list(tool, image)
        pc = pc_view(image, work, f"{name}.out")
        check(pc == ours and any(l.endswith(" /from rto5s/new file.txt") for l in pc)
              and any(l.endswith(" /Sub Dir/hello again.txt") for l in pc) and not any(l.endswith(" /UPPER.TXT") for l in pc),
              f"{name} modified by ours: mtools sees what fat_tool lists", diff(pc, ours))
        fsck(image, name)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("tool")
    ap.add_argument("--work", type=Path)
    args = ap.parse_args()
    for t in ("mkfs.fat", "fsck.fat", "mcopy", "mdir"):
        if shutil.which(t) is None:
            print(f"{t} not found: dosfstools and mtools are in the rto5s-fuzz image (tools/fuzz/Dockerfile)")
            return 77  # ctest SKIP_RETURN_CODE
    with tempfile.TemporaryDirectory() as tmp:
        work = args.work or Path(tmp)
        work.mkdir(parents=True, exist_ok=True)
        ours_read_by_pc(args.tool, work)
        pc_read_by_ours(args.tool, work)
    print("FAT COMPAT", "PASS" if failures == 0 else f"FAIL ({failures})")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
