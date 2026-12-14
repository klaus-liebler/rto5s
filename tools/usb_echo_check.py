#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check a board's CDC-ACM echo device from the PC (apps/esp32s3/usb_echo.cpp, apps/stm32h743/usb_echo.cpp).

  python tools/usb_echo_check.py [seconds] [vid:pid]

Waits up to `seconds` (default 20) for the serial port of USB VID:PID 1209:0001 (or `vid:pid` in
hex: 303a:1001 for the ESP32-S3's USB-Serial-JTAG, apps/esp32s3/usj_echo.cpp), then sends
  1. the Renode host's two-packet line (79 bytes),
  2. 64 bytes (a full packet: the echo needs no zero-length packet to end on the host side),
  3. 4000 bytes of a counter pattern in one write (many packets in both directions),
and compares what comes back. Prints  USB ECHO RESULT: PASS <bytes/s>  or  USB ECHO RESULT: FAIL <step>.
Needs pyserial (ESP-IDF's Python has it).
"""
import sys
import time

VID, PID = 0x1209, 0x0001


def find_port(seconds: float, vid: int = VID, pid: int = PID):
    from serial.tools import list_ports  # pyserial: only for the board (run.py imports STEPS without it)
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        for p in list_ports.comports():
            if p.vid == vid and p.pid == pid:
                return p.device
        time.sleep(0.2)
    return None


# the echo steps (emulation/run.py --usj-echo runs them over the QEMU model's socket too)
STEPS = [("1 two packets", b"rto5s usb echo 0123456789 abcdefghijklmnopqrstuvwxyz ABCDEFGHIJKLMNOPQRSTUVWXYZ"),
         ("2 one full packet", bytes(range(64))),
         ("3 4000 bytes", bytes((i * 7 + 3) & 0xFF for i in range(4000)))]


def echo(port, data: bytes, seconds: float) -> bytes:
    port.reset_input_buffer()
    port.write(data)
    got = bytearray()
    deadline = time.monotonic() + seconds
    while len(got) < len(data) and time.monotonic() < deadline:
        got += port.read(len(data) - len(got))
    return bytes(got)


def main() -> int:
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 20.0
    vid, pid = (int(x, 16) for x in sys.argv[2].split(":")) if len(sys.argv) > 2 else (VID, PID)
    name = find_port(seconds, vid, pid)
    if name is None:
        print(f"USB ECHO RESULT: FAIL no port {vid:04x}:{pid:04x}")
        return 1
    print(f"port {name}")
    import serial
    with serial.Serial(name, 115200, timeout=0.2) as port:
        rate = 0.0
        for step, data in STEPS:
            t0 = time.monotonic()
            got = echo(port, data, 5.0)
            if got != data:
                print(f"USB ECHO RESULT: FAIL {step} (sent {len(data)}, got {len(got)} bytes)")
                return 1
            rate = len(data) / (time.monotonic() - t0)
        print(f"USB ECHO RESULT: PASS {rate:.0f} bytes/s echoed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
