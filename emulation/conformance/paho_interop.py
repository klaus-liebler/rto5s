"""MQTT 3.1.1 interoperability: the FCU's MQTT client against the Eclipse Paho test broker.

The Paho broker (paho.mqtt.testing, interoperability/startbroker.py) checks every packet against
the normative statements of the MQTT 3.1.1 specification and closes the connection on a
violation. This script starts it on port 1883, waits for the firmware's client (DNS name
mqtt.test -> this PC, from tools/hwtest --serve net --no-broker), then drives the documented
topics (docs/mqtt.md) with Paho's own test client and checks the answers.

    python paho_interop.py <paho.mqtt.testing checkout> [--host 192.168.250.1] [--timeout 60]
(start the firmware first: dotnet run --project tools/hwtest -- --console COMx --serve net --no-broker)
"""
import argparse
import os
import re
import subprocess
import sys
import threading
import time


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("checkout")
    ap.add_argument("--host", default="192.168.250.1")
    ap.add_argument("--timeout", type=float, default=60)
    a = ap.parse_args()
    interop = os.path.join(os.path.abspath(a.checkout), "interoperability")
    conf = os.path.join(interop, "rto5s_broker.conf")
    with open(conf, "w") as f:
        f.write("listener 1883\nallow_anonymous true\n")
    log_path = os.path.join(interop, "rto5s_broker.log")
    log = open(log_path, "w")
    broker = subprocess.Popen([sys.executable, "-u", "startbroker.py", "-c", conf], cwd=interop,
                              stdout=log, stderr=subprocess.STDOUT)
    sys.path.insert(0, interop)
    import mqtt.clients.V311 as client_lib  # noqa: E402 (Paho's test client)

    got: list[tuple[str, bytes, bool]] = []
    lock = threading.Lock()

    class Callback(client_lib.Callback):
        def publishArrived(self, topicName, payload, qos, retained, msgid):
            with lock:
                got.append((topicName, bytes(payload), bool(retained)))
            return True

        # Paho's receiver passes more arguments than its own base class takes
        def subscribed(self, *args):
            pass

        def published(self, *args):
            pass

        def unsubscribed(self, *args):
            pass

    results: list[tuple[bool, str, str]] = []

    def wait_for(topic: str, prefix: bytes, since: int, timeout: float) -> bytes | None:
        end = time.time() + timeout
        while time.time() < end:
            with lock:
                for t, p, _ in got[since:]:
                    if t == topic and p.startswith(prefix):
                        return p
            time.sleep(0.1)
        return None

    def check(name: str, ok: bool, detail: str = "") -> None:
        results.append((ok, name, detail))
        print(f"[{'PASS' if ok else 'FAIL'}] {name}" + (f" - {detail}" if detail else ""), flush=True)

    try:
        time.sleep(3)  # the broker binds its listener
        c = client_lib.Client("rto5s-interop")
        c.registerCallback(Callback())
        c.connect(host=a.host, port=1883, cleansession=True)
        c.subscribe(["fcu/#"], [1])
        status = wait_for("fcu/status", b"online", 0, a.timeout)
        check("FCU connects; status online (retained, QoS 1 subscription)", status is not None)
        n = len(got)
        c.publish("fcu/get/Uptime", b"", qos=1)
        v = wait_for("fcu/value/Uptime", b'{"value":', n, 10)
        check("get -> value with time (QoS 1 publish)", v is not None, v.decode() if v else "")
        n = len(got)
        c.publish("fcu/set/Led", b"1", qos=0)
        v = wait_for("fcu/value/Led", b'{"value":1', n, 10)
        check("set -> register, change published (QoS 0)", v is not None, v.decode() if v else "")
        n = len(got)
        c.publish("fcu/set", b'{"Led":0}', qos=1)
        v = wait_for("fcu/value/Led", b'{"value":0', n, 10)
        check("set with an object", v is not None, v.decode() if v else "")
        n = len(got)
        c.publish("fcu/set/Uptime", b"5", qos=1)
        v = wait_for("fcu/error", b'{"name":"Uptime"', n, 10)
        check("read-only variable reports an error", v is not None, v.decode() if v else "")
        c.disconnect()
        time.sleep(2)
    finally:
        broker.terminate()
        broker.wait(10)
        log.close()
    text = open(log_path, errors="replace").read()
    # The broker logs every normative statement it checked ([MQTT-x.y.z-n]) and an ERROR or a
    # traceback for a violation, before it drops the connection.
    violations = [line for line in text.splitlines() if line.startswith(("ERROR", "WARNING")) or "Traceback" in line]
    statements = sorted(set(re.findall(r"\[MQTT-[0-9.]+-[0-9]+\]", text)))
    check("broker log: no protocol violation", not violations,
          "; ".join(violations[:3]) if violations else f"{len(statements)} normative statements checked, log {log_path}")
    passed = sum(ok for ok, _, _ in results)
    print(f"=> MQTT interop: {passed}/{len(results)} passed", flush=True)
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
