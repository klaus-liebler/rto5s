#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Regression test of renode_process.py: test runs that start Renode at the same moment.

Combination of causes: two tests in parallel (ctest -j), and Renode's command history, one file per
user that every instance rewrites at its start. Checked without the race: two instances that load the
platform and the firmware together both get through and leave the user's own file alone. And: a
script that fails while Renode runs leaves no process behind.

  renode_start_test.py build/arm/apps/fcu_selftest.elf
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import renode_process  # noqa: E402

FAILING = """
import sys
sys.path.insert(0, sys.argv[1])
import renode_process
print(renode_process.start(sys.argv[2], "version").pid, flush=True)
raise RuntimeError("the test script fails")
"""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("elf", type=Path)
    ap.add_argument("--exe", type=Path, default=Path("C:/opt/renode/renode.exe"))
    args = ap.parse_args()
    exe = args.exe
    history = Path(os.environ["APPDATA"]) / "Renode" / "history"

    def written() -> int:
        return history.stat().st_mtime_ns if history.exists() else 0

    before = written()
    commands = f"$bin=@{args.elf.resolve().as_posix()}; include @{(HERE / 'renode' / 'fcu.resc').as_posix()}; quit"
    procs = [renode_process.start(exe, commands) for _ in range(2)]
    codes: list[int | None] = []
    for proc in procs:
        try:
            codes.append(proc.wait(timeout=60))
        except subprocess.TimeoutExpired:
            codes.append(None)  # hangs; stopped at the end of this script
    own_history = codes == [0, 0] and written() == before
    print(f"{'PASS' if own_history else 'FAIL'} two instances together, each with a command history of its own "
          f"(exit codes {codes})")

    r = subprocess.run([sys.executable, "-I", "-c", FAILING, str(HERE), str(exe)], capture_output=True, text=True, timeout=60)
    pid = r.stdout.strip()
    tasks = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True, text=True,
                           errors="replace").stdout  # the console code page
    stopped = pid.isdigit() and "renode" not in tasks.lower()
    print(f"{'PASS' if stopped else 'FAIL'} a script that fails stops its Renode")
    return 0 if own_history and stopped else 1


if __name__ == "__main__":
    sys.exit(main())
