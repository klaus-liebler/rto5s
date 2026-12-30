#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Coverage of the host tests: runs them in an instrumented build and prints one set of figures.

  cmake --preset host-coverage && cmake --build --preset host-coverage     (Linux: linux-coverage)
  python tools/coverage.py [--build-dir DIR] [--jobs N] [--no-run] [--files N]

Needs gcovr 8 (python -m pip install gcovr). The rule, so that figures of different dates compare
(docs/testing.md, "Coverage"):

* Code: include/, src/ and port/, every file that at least one host test program compiles.
* Lines and branches: each source line counts once, covered if any test ran it in any template
  instance (gcovr --merge-lines). Without the option gcovr counts a line once per instance, and every
  further stack configuration in the tests lowers the figure.
* Functions: each definition in the source counts once, for the same reason.

--files N lists the N files with the most uncovered lines. The full reports are in
<build-dir>/coverage-report (summary.txt, coverage.json).

Exit code 0 = every test passed (skipped ones are named) and the figures are complete.
"""
from __future__ import annotations

import argparse
import collections
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def ctest(build: Path, *args: str) -> str:
    r = subprocess.run([shutil.which("ctest") or "ctest", "--test-dir", str(build), *args],
                       capture_output=True, text=True, errors="replace")
    return r.stdout


def run_tests(build: Path, report: Path, jobs: int) -> tuple[int, bool]:
    """rtos_tests in `jobs` parallel parts, then the other ctest tests. (cases passed, all passed)"""
    for f in build.rglob("*.gcda"):  # counters of earlier runs
        f.unlink()
    exe = next(p for p in (build / "tests/rtos_tests", build / "tests/rtos_tests.exe") if p.exists())
    parts = []
    for i in range(jobs):
        log = open(report / f"rtos_tests.{i}.log", "w+", encoding="utf-8", errors="replace")
        env = os.environ | {"GTEST_TOTAL_SHARDS": str(jobs), "GTEST_SHARD_INDEX": str(i)}
        parts.append((subprocess.Popen([str(exe), "--gtest_brief=1"], cwd=build / "tests", env=env, stdout=log,
                                       stderr=subprocess.STDOUT), log))
    cases, ok = 0, True
    for process, log in parts:
        code = process.wait()
        log.seek(0)
        text = log.read()
        log.close()
        m = re.search(r"\[  PASSED  \] (\d+) test", text)
        cases += int(m[1]) if m else 0
        if code != 0:
            ok = False
            print(f"rtos_tests failed (exit code {code}), see {log.name}")
            print("\n".join(line for line in text.splitlines() if line.startswith("[  FAILED  ]")))
    others = [t["name"] for t in json.loads(ctest(build, "--show-only=json-v1"))["tests"]
              if t.get("command") and Path(t["command"][0]).stem != "rtos_tests"]
    if others:
        out = ctest(build, "-j", str(jobs), "-R", "^(" + "|".join(map(re.escape, others)) + ")$")
        (report / "ctest.log").write_text(out, encoding="utf-8")
        for name, result in re.findall(r"Test +#\d+: (\S+) \.*(.*?) +[\d.]+ sec", out):
            result = result.strip(" *")
            if result != "Passed":
                print(f"{name}: {result}")
                ok = ok and result == "Skipped"
    return cases, ok


def measure(build: Path, report: Path, jobs: int, files: int) -> None:
    source = re.escape(ROOT.as_posix())
    subprocess.run([sys.executable, "-m", "gcovr", "-j", str(jobs), "--merge-lines", "-r", str(ROOT),
                    "--object-directory", str(build), str(build), "-f", f"{source}/(include|src|port)/",
                    "--gcov-ignore-errors=all", "--gcov-ignore-parse-errors=all",
                    "--json-summary", str(report / "summary.json"), "--json", str(report / "coverage.json"),
                    "--txt", str(report / "summary.txt")], check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    s = json.loads((report / "summary.json").read_text())
    defined = covered = 0
    for f in json.loads((report / "coverage.json").read_text())["files"]:
        runs: dict[int, int] = collections.defaultdict(int)
        for fn in f["functions"]:
            runs[fn["lineno"]] += fn["execution_count"]
        defined += len(runs)
        covered += sum(n > 0 for n in runs.values())
    print(f"files     {len(s['files'])}")
    print(f"lines     {s['line_percent']:.1f} % ({s['line_covered']} of {s['line_total']})")
    print(f"functions {100 * covered / defined:.1f} % ({covered} of {defined})")
    print(f"branches  {s['branch_percent']:.1f} % ({s['branch_covered']} of {s['branch_total']})")
    for f in sorted(s["files"], key=lambda f: f["line_covered"] - f["line_total"])[:files]:
        print(f"{f['line_total'] - f['line_covered']:6} uncovered, {f['line_percent']:5.1f} %  {f['filename']}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    default = "build/coverage" if os.name == "nt" else "build/linux-coverage"
    ap.add_argument("--build-dir", type=Path, default=ROOT / default, help=f"default: {default}")
    ap.add_argument("--jobs", type=int, default=min(4, os.cpu_count() or 1), help="parallel test processes (default: 4)")
    ap.add_argument("--no-run", action="store_true", help="only evaluate the counters of the last run")
    ap.add_argument("--files", type=int, default=0, metavar="N", help="the N files with the most uncovered lines")
    args = ap.parse_args()
    build = args.build_dir.resolve()
    report = build / "coverage-report"
    report.mkdir(parents=True, exist_ok=True)
    ok = True
    if not args.no_run:
        cases, ok = run_tests(build, report, args.jobs)
        print(f"rtos_tests {cases} cases passed")
    measure(build, report, args.jobs, args.files)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
