# SPDX-License-Identifier: MIT
"""Starts Renode for the test scripts.

Every instance gets a user profile of its own (a temporary directory). Renode rewrites the history
of its command line, %USERPROFILE%/AppData/Roaming/renode/history, with every command, -e included;
two instances that start at the same moment met in that file, and one ended with an IOException
before the test began ("Renode did not open the console socket"). There is no option for the file.

An instance that still runs when the script ends, e.g. after a failed start, is stopped.
"""
from __future__ import annotations

import atexit
import os
import shutil
import subprocess
import tempfile
from pathlib import Path


def start(exe: Path, commands: str, monitor: int = -1) -> subprocess.Popen:
    """Renode without GUI, running `commands`; `monitor`: TCP port of its command line, -1: none."""
    # not "renode-...": Renode deletes such directories in %TEMP% as leftovers, its own profile included
    home = tempfile.mkdtemp(prefix="rto5s-renode-")
    (Path(home) / "AppData" / "Roaming").mkdir(parents=True)  # Windows knows no folder that does not exist
    proc = subprocess.Popen(
        [str(exe), "--disable-gui", "--plain", "--port", str(monitor), "-e", commands],
        env={**os.environ, "USERPROFILE": home},
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL)

    def end() -> None:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(home, ignore_errors=True)

    atexit.register(end)
    return proc
