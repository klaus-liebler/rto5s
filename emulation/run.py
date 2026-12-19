#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run rto5s firmware in QEMU or Renode: the Factory Control Unit (STM32H563), a bare STM32G431, STM32H743 or STM32F103,
or an ESP32-S3 (Espressif's QEMU fork only: it boots the chip's ROM from a flash image).

  run.py qemu   build/arm/apps/fcu_selftest.elf            # self-test, exit code = result
  run.py renode build/arm/apps/fcu_selftest.elf --allow-unsupported "stack limit"
  run.py qemu   build/arm/apps/fcu_demo.elf --interactive  # console until Ctrl+C
  run.py renode build/arm-g431/apps/stm32g431/g431_selftest.elf --platform stm32g431
  run.py qemu   build/arm-h743/apps/stm32h743/h743_selftest.elf --platform stm32h743
  run.py renode build/arm-f103/apps/stm32f103/f103_selftest.elf --platform stm32f103
  run.py qemu   build/esp32s3/apps/esp32s3/esp32s3_boot_test.flash.bin --platform esp32s3 --exe C:/opt/qemu-esp32-rto5s/qemu-system-xtensa.exe
  run.py qemu   build/esp32s3/apps/esp32s3/esp32s3_usj_echo_qemu.flash.bin --platform esp32s3 --usj-echo --result "USJ ECHO RESULT"

The console (fcu, stm32h743: USART3; stm32g431, stm32f103: USART1; esp32s3: UART0) is streamed to stdout. In test mode the run ends at the line
"SELFTEST RESULT: ..." (or at the timeout). The test passes if the result is PASS
and every UNSUPPORTED test is covered by --allow-unsupported (emulator features
known to be missing, e.g. Renode does not enforce PSPLIM).

--usj-echo (esp32s3): the USB-Serial-JTAG model's serial port becomes a socket, and this script
plays the host of tools/usb_echo_check.py on it (its steps, the bytes must come back), ending with
"USJ ECHO RESULT: PASS|FAIL ...".
"""
from __future__ import annotations

import argparse
import atexit
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_QEMU = Path("C:/opt/qemu-stm32h5/qemu-system-arm.exe")
DEFAULT_RENODE = Path("C:/opt/renode/renode.exe")
# the self-test's "[selftest] UNSUPPORTED <name>", the hardware test's "HWTEST CASE <id> UNSUPPORTED <why>"
UNSUPPORTED = re.compile(r"(?:\[selftest\] UNSUPPORTED |HWTEST CASE (?=\S+ UNSUPPORTED))(.*)")

# platform -> QEMU machine, Renode script, Renode console UART
PLATFORMS = {
    "fcu": ("fcu", "fcu.resc", "usart3"),
    "stm32g431": ("stm32g431", "stm32g431.resc", "usart1"),
    "stm32h743": ("stm32h743", "stm32h743.resc", "usart3"),
    "stm32f103": ("stm32f103", "stm32f103.resc", "usart1"),
    "stm32f407": ("stm32f407", "stm32f407.resc", "usart1"),  # Renode only so far (no QEMU machine)
    "onewire_h563": ("", "onewire_h563.resc", "usart3"),  # Renode: the FCU with a 1-Wire bus on UART5
    "onewire_f103": ("", "onewire_f103.resc", "usart1"),  # Renode: the STM32F103 with a 1-Wire bus on USART2
    "spi_loop_h563": ("", "spi_loop_h563.resc", "usart3"),  # Renode: the FCU with SPI1's MOSI on its MISO
    "spi_loop_h743": ("", "spi_loop_h743.resc", "usart3"),  # Renode: the FCU revision 3, the same
    "fcu_rev3": ("stm32h743", "fcu_rev3.resc", "usart3"),  # Renode only: the FCU revision 3 board
    "esp32s3": ("esp32s3", "", "uart0"),  # QEMU only (Espressif's fork); the image is a whole flash (tools/esp_image.py)
}


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


# The station MAC of the emulated ESP32-S3: locally administered, so it is never a real device's.
ESP32S3_QEMU_MAC = bytes([0x02, 0x00, 0x00, 0x00, 0x53, 0x01])


def esp32s3_efuse_file() -> Path:
    """The eFuse array (QEMU's ESPEfuseBlocks, from EFUSE_RD_WR_DIS on) with the MAC in BLOCK1:
    EFUSE_RD_MAC_SPI_SYS_0 (offset 0x18) holds MAC bytes 2..5, _SYS_1 (0x1C) bytes 0..1 in 15:0,
    most significant byte of the address in the highest bits (esp_efuse_table.csv MAC_FACTORY).
    The wafer version is the board's, v0.2 (EFUSE_RD_MAC_SPI_SYS_3 at offset 0x24:
    WAFER_VERSION_MINOR_LO 20:18); BLOCK2 stays blank (block version 0: no calibration data)."""
    m = ESP32S3_QEMU_MAC
    fuses = bytearray(1024)
    fuses[0x18:0x1C] = int.from_bytes(m[2:6], "big").to_bytes(4, "little")
    fuses[0x1C:0x20] = int.from_bytes(m[0:2], "big").to_bytes(4, "little")
    fuses[0x24:0x28] = (2 << 18).to_bytes(4, "little")
    f = tempfile.NamedTemporaryFile(prefix="rto5s-efuse-", suffix=".bin", delete=False)
    f.write(fuses)
    f.close()
    atexit.register(Path(f.name).unlink, missing_ok=True)  # QEMU has exited by then
    return Path(f.name)


def firmware_args(firmware: Path, platform: str) -> list[str]:
    if platform == "esp32s3":
        # the chip's ROM boots from the flash image; snapshot: what the firmware writes to the flash
        # stays in the emulator. The eFuses: a chip with its factory MAC (a blank QEMU eFuse array
        # has none), from a file the model reads at reset. 2 MB PSRAM on CS1, as the reference module.
        return ["-m", "2M", "-drive", f"file={firmware},if=mtd,format=raw,snapshot=on",
                "-drive", f"file={esp32s3_efuse_file()},if=none,format=raw,id=efuse",
                "-global", "driver=nvram.esp32s3.efuse,property=drive,value=efuse"]
    return ["-kernel", str(firmware)]


def start_qemu(exe: Path, elf: Path, platform: str, extra: list[str] | None = None) -> tuple[subprocess.Popen, object]:
    proc = subprocess.Popen(
        # -icount shift=2: one instruction = 4 ns, i.e. 250 MIPS (the FCU's 250 MHz SYSCLK;
        # the STM32G431 at 170 MHz runs faster than CPI 1, the STM32H743 at 400 MHz slower).
        # Virtual time (SysTick, DWT_CYCCNT)
        # then follows the executed code instead of the host clock; sleep=off jumps idle time
        # straight to the next timer. Otherwise the coarse Windows host timer makes SysTick
        # periods merge (lost ticks: 20 ticks took ~32 ms of CYCCNT time).
        [str(exe), "-M", PLATFORMS[platform][0], "-icount", "shift=2,sleep=off", "-display", "none", "-monitor", "none",
         "-serial", "stdio", *firmware_args(elf, platform), *(extra or [])],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
    return proc, proc.stdout


def start_renode(exe: Path, elf: Path, platform: str) -> tuple[subprocess.Popen, object]:
    port = free_port()
    _, script, console = PLATFORMS[platform]
    resc = (HERE / "renode" / script).as_posix()
    commands = "; ".join([
        f"$bin=@{elf.as_posix()}",
        f"include @{resc}",
        f'emulation CreateServerSocketTerminal {port} "console" false',
        f"connector Connect sysbus.{console} console",
        "start",
    ])
    proc = subprocess.Popen(
        [str(exe), "--disable-gui", "--plain", "--port", "-1", "-e", commands],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL)
    deadline = time.monotonic() + 60
    while True:
        try:
            sock = socket.create_connection(("127.0.0.1", port), timeout=1)
            break
        except OSError:
            if proc.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError("Renode did not open the console socket")
            time.sleep(0.2)
    sock.settimeout(None)
    return proc, sock.makefile("rb")


def usj_echo(port: int, report, ready: threading.Event) -> None:
    """The host of the USB-Serial-JTAG echo (tools/usb_echo_check.py's steps) on the model's socket.

    It connects once the app's banner is on the console (`ready`): the chip's ROM writes its boot
    messages to the USB-Serial-JTAG too, and a host already connected would receive them."""
    sys.path.insert(0, str(HERE.parent / "tools"))
    from usb_echo_check import STEPS  # noqa: E402 (needs pyserial only for its own main)
    if not ready.wait(30):
        report("USJ ECHO RESULT: FAIL the app did not start")
        return
    deadline = time.monotonic() + 30
    while True:
        try:
            sock = socket.create_connection(("127.0.0.1", port), timeout=1)
            break
        except OSError:
            if time.monotonic() > deadline:
                report("USJ ECHO RESULT: FAIL no socket")
                return
            time.sleep(0.2)
    sock.settimeout(0.2)
    with sock:
        for step, data in STEPS:
            sock.sendall(data)
            got = bytearray()
            end = time.monotonic() + 20
            while len(got) < len(data) and time.monotonic() < end:
                try:
                    chunk = sock.recv(4096)
                except socket.timeout:
                    continue
                if not chunk:
                    break
                got += chunk
            if bytes(got) != data:
                report(f"USJ ECHO RESULT: FAIL {step} (sent {len(data)}, got {len(got)} bytes)")
                return
        report(f"USJ ECHO RESULT: PASS {sum(len(d) for _, d in STEPS)} bytes echoed")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("emulator", choices=["qemu", "renode"])
    ap.add_argument("elf", type=Path)
    ap.add_argument("--platform", choices=sorted(PLATFORMS), default="fcu", help="emulated board/chip")
    ap.add_argument("--exe", type=Path, help="emulator executable (default: C:/opt/...)")
    ap.add_argument("--timeout", type=float, default=60.0, help="seconds (test mode)")
    ap.add_argument("--allow-unsupported", action="append", default=[], metavar="TEXT",
                    help="accept UNSUPPORTED tests whose name contains TEXT")
    ap.add_argument("--interactive", action="store_true", help="just show the console")
    ap.add_argument("--usj-echo", action="store_true", help="esp32s3: be the USB-Serial-JTAG host (echo check)")
    ap.add_argument("--onewire", type=int, metavar="PAD", help="esp32s3: a 1-Wire bus with four devices on this pad")
    ap.add_argument("--result", default="SELFTEST RESULT", metavar="PREFIX",
                    help='the result line: "<PREFIX>: PASS|FAIL ..." (default: SELFTEST RESULT)')
    args = ap.parse_args()
    result_line = re.compile(re.escape(args.result) + r": (PASS|FAIL)")

    exe = args.exe or (DEFAULT_QEMU if args.emulator == "qemu" else DEFAULT_RENODE)
    if not exe.exists():
        print(f"error: {exe} not found", file=sys.stderr)
        return 2
    usj_port = 0
    if args.usj_echo:
        if args.emulator != "qemu" or args.platform != "esp32s3":
            print("error: --usj-echo needs qemu --platform esp32s3", file=sys.stderr)
            return 2
        usj_port = free_port()
        proc, stream = start_qemu(exe, args.elf.resolve(), args.platform,
                                  ["-chardev", f"socket,id=usj,host=127.0.0.1,port={usj_port},server=on,wait=off",
                                   "-global", "driver=misc.esp32s3.usb_serial_jtag,property=chardev,value=usj"])
    elif args.onewire is not None:
        if args.emulator != "qemu" or args.platform != "esp32s3":
            print("error: --onewire needs qemu --platform esp32s3", file=sys.stderr)
            return 2
        proc, stream = start_qemu(exe, args.elf.resolve(), args.platform,
                                  ["-global", f"driver=misc.esp32s3.rmt,property=onewire-pad,value={args.onewire}"])
    else:
        starter = start_qemu if args.emulator == "qemu" else start_renode
        proc, stream = starter(exe, args.elf.resolve(), args.platform)

    result = None
    unsupported: list[str] = []
    deadline = time.monotonic() + args.timeout
    try:
        lines: list[bytes] = []
        done = threading.Event()

        usj_ready = threading.Event()  # --usj-echo: the app's banner seen

        def pump() -> None:
            try:
                for raw in iter(stream.readline, b""):
                    lines.append(raw)
                    text = raw.decode("utf-8", "replace")
                    sys.stdout.write(text.replace("\r", ""))
                    sys.stdout.flush()
                    if "USB-Serial-JTAG echo" in text:
                        usj_ready.set()
                    if result_line.search(text):
                        break
            except (OSError, ValueError):
                pass  # emulator terminated / console closed
            finally:
                done.set()

        threading.Thread(target=pump, daemon=True).start()
        if usj_port:
            def report(line: str) -> None:
                lines.append((line + "\n").encode())
                print(line, flush=True)
                done.set()
            def host() -> None:
                try:
                    usj_echo(usj_port, report, usj_ready)
                except Exception as e:  # noqa: BLE001 - any failure of the host side fails the test
                    report(f"USJ ECHO RESULT: FAIL host: {e!r}")
            threading.Thread(target=host, daemon=True).start()
        while not done.is_set():
            if not args.interactive and time.monotonic() > deadline:
                print(f"\nerror: no result within {args.timeout:.0f} s", file=sys.stderr)
                break
            if proc.poll() is not None:
                done.wait(1)
                break
            done.wait(0.2)
        text = b"".join(lines).decode("utf-8", "replace")
        if m := result_line.search(text):
            result = m.group(1)
        unsupported = [u.strip() for u in UNSUPPORTED.findall(text)]
    except KeyboardInterrupt:
        pass
    finally:
        proc.kill()
        proc.wait()

    if args.interactive:
        return 0
    unexpected = [u for u in unsupported if not any(a in u for a in args.allow_unsupported)]
    for u in unexpected:
        print(f"error: unexpected UNSUPPORTED test: {u}", file=sys.stderr)
    ok = result == "PASS" and not unexpected
    print(f"=> {args.emulator}: {'PASS' if ok else 'FAIL'}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
