#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run a RAM-only ESP32-S3 image on the board without flashing (docs/esp32s3.md).

  python tools/esp32s3_ramrun.py COM11 build/esp32s3-dev/apps/esp32s3/esp32s3_crypto_bench.img [seconds]

The ROM's download mode loads the image's segments into SRAM and starts it (esptool --no-stub
load-ram, at 921600 baud: 87 KB in about 2 s); then the console is shown for `seconds` (default 20)
without a reset, at that baud rate (the image keeps the ROM's UART setting). What the image prints
before esptool has let go of the port is lost. Images: rtos_add_firmware(<name> RAM ...). Run it with ESP-IDF's Python (esptool, pyserial).
"""
import subprocess
import sys
import time

import serial


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    port, image = sys.argv[1], sys.argv[2]
    seconds = float(sys.argv[3]) if len(sys.argv) > 3 else 20.0
    subprocess.run([sys.executable, "-m", "esptool", "--port", port, "--chip", "esp32s3", "--no-stub", "-b", "921600",
                    "--after", "no-reset", "load-ram", image], check=True, stdout=subprocess.DEVNULL)
    console = serial.Serial()
    console.port, console.baudrate, console.timeout = port, 921600, 0.2  # the ROM keeps the loader's baud rate
    console.dtr = console.rts = False  # no reset, no download mode
    console.open()
    end = time.time() + seconds
    while time.time() < end:
        data = console.read(4096)
        if data:
            sys.stdout.buffer.write(data)
            sys.stdout.flush()
    return 0


if __name__ == "__main__":
    sys.exit(main())
