"""Runs every tlsfuzzer TLS 1.3 script against the FCU (or Renode) through tlsfuzzer_ecdsa.py.

    python tlsfuzzer_sweep.py <tlsfuzzer checkout> [--host 192.168.250.2] [--port 443]
                              [--only test_tls13_ccs,...] [--timeout 900] [--out sweep.json]

Each script runs in its own process (the wrapper patches tlslite's signature schemes) with
the tlsfuzzer checkout as the working directory. Its last lines carry tlsfuzzer's summary
(TOTAL, PASS, FAIL, SKIP, XFAIL, XPASS); the sweep collects them into a table and a
JSON file. A script that cannot even start (it wants an RSA key, a client certificate, a
feature the server does not offer) shows up as an error with its last output line, so the
table separates "the server failed a check" from "the script does not apply".
"""
import argparse
import json
import pathlib
import re
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
WRAPPER = HERE / "tlsfuzzer_ecdsa.py"


def summary(output):
    """tlsfuzzer's closing block: TOTAL, SKIP, PASS, XFAIL, FAIL, XPASS and the FAILED: list."""
    counts = {}
    for key in ("TOTAL", "SKIP", "PASS", "XFAIL", "FAIL", "XPASS"):
        m = re.findall(rf"^{key}:\s*(\d+)", output, re.M)
        counts[key.lower()] = int(m[-1]) if m else None
    tail = output.rsplit("FAILED:", 1)[1] if "FAILED:" in output else ""
    counts["failed_names"] = re.findall(r"^\s+'(.+?)'\s*$", tail, re.M)[:40]
    return counts


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("checkout")
    ap.add_argument("--host", default="192.168.250.2")
    ap.add_argument("--port", default="443")
    ap.add_argument("--only", default="")
    ap.add_argument("--timeout", type=int, default=900)
    ap.add_argument("--out", default="tlsfuzzer-sweep.json")
    a = ap.parse_args()
    checkout = pathlib.Path(a.checkout).resolve()
    apps = sorted(p.stem for p in (checkout / "tlsfuzzer" / "_apps").glob("test_tls13_*.py"))
    if a.only:
        wanted = set(a.only.split(","))
        apps = [x for x in apps if x in wanted]
    results = []
    for app in apps:
        t0 = time.monotonic()
        try:
            p = subprocess.run([sys.executable, str(WRAPPER), app, "-h", a.host, "-p", a.port],
                               cwd=checkout, capture_output=True, text=True, timeout=a.timeout)
            out = p.stdout + p.stderr
            code = p.returncode
        except subprocess.TimeoutExpired as e:
            out = (e.stdout or b"").decode(errors="replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
            code = "timeout"
        s = summary(out)
        last = [ln for ln in out.strip().splitlines() if ln.strip()][-1:] or [""]
        verdict = ("error" if s["total"] is None else
                   "fail" if (s["fail"] or s["xpass"]) else "pass")
        r = {"script": app, "verdict": verdict, "exit": code, "seconds": round(time.monotonic() - t0, 1),
             **s, "last_line": last[0][:200]}
        results.append(r)
        print(f"{app:50} {verdict:5} total={s['total']} pass={s['pass']} fail={s['fail']} skip={s['skip']} "
              f"({r['seconds']} s){'  ' + r['last_line'] if verdict == 'error' else ''}", flush=True)
        (checkout / "sweep-logs").mkdir(exist_ok=True)
        (checkout / "sweep-logs" / f"{app}.log").write_text(out, encoding="utf-8")
    pathlib.Path(a.out).write_text(json.dumps(results, indent=1), encoding="utf-8")
    n = {v: sum(1 for r in results if r["verdict"] == v) for v in ("pass", "fail", "error")}
    print(f"\n{len(results)} scripts: {n['pass']} pass, {n['fail']} fail, {n['error']} error; {a.out}")


if __name__ == "__main__":
    main()
