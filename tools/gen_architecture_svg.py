#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""Writes docs/images/architecture.svg, the architecture picture of README.md and docs/architecture.md.

  python tools/gen_architecture_svg.py

The layers are the table below: edit it and run the script again.
"""
from __future__ import annotations

import pathlib
from html import escape

OUT = pathlib.Path(__file__).resolve().parents[1] / "docs" / "images" / "architecture.svg"

W = 1200          # picture width
M = 20            # outer margin
GAP = 12          # between groups and boxes
TITLE_H = 26      # group title band
BOX_H = 66        # one box: a title and two lines
ROW_GAP = 18      # between rows

# One row: groups side by side, (title, colour, weight, boxes); a box is "Title|line|line".
ROWS = [
    [("Application", "#e8eefc", 1, [
        "your main()|threads|services",
        "IEC 61131-3 programs|bytecode VM|verifier, debugger",
        "web app|embedded in the image|brotli",
        "display and menu|dashboard|one button"])],
    [("Register model: defined once, generated for every protocol (UniversalRegisterAccess)", "#fff4d6", 1, [])],
    [("Industrial protocols", "#e3f4ea", 6, [
        "OPC UA|Basic256Sha256|subscriptions",
        "Modbus|TCP and RTU|register bank",
        "MQTT|registers as topics|JSON",
        "BACnet/IP|COV, alarms|trend logs, BBMD",
        "EtherCAT|slave, CoE|LAN9253",
        "CANopen|slave, CiA 301|SDO, PDO, NMT"]),
     ("Web and remote access", "#f3e6f7", 3.5, [
        "HTTPS|WebSocket, API|logins, roles",
        "SSH|log terminal|public keys",
        "command terminal|generated|catalog"])],
    [("Network core: one thread, fair scheduling", "#e0f0f8", 3.5, [
        "NetRuntime|services|background steps",
        "TLS 1.3|wolfSSL|static pool",
        "IP stack|IPv4, UDP, TCP|DHCP, DNS, mDNS"]),
     ("USB device", "#fde8e0", 1.4, [
        "device stack|CDC-ACM, CDC-NCM|WebUSB"]),
     ("USB Power Delivery", "#fbeccb", 1.4, [
        "sink|fixed and PPS|UCPD"]),
     ("Storage", "#efeadf", 2.8, [
        "FAT12/16/32|long names|SD card with DMA",
        "FlashFs|in the MCU's flash|power-fail safe",
        "settings|typed|NVS in flash"])],
    [("Kernel: portable, header-only, no heap", "#e6e6f0", 1, [
        "scheduler|preemptive, round robin|preemption threshold",
        "synchronisation|notifications, semaphores|queues, pools",
        "time|timer wheel|zero-latency interrupts",
        "diagnostics|log journal, trace|run statistics"])],
    [("Ports: hardware only through concepts, configuration checked by the compiler", "#e9e9e9", 1, [
        "CPU ports|Cortex-M3, M4, M7, M33|Xtensa LX7",
        "shared STM32 drivers|GPIO, UART, I2C, SPI|timers, CAN, USB, ETH",
        "chips|STM32H743, H563, G431|F407, F103; ESP32-S3",
        "device drivers|INA226, HX711, TMC2209|LAN9253, ST7789 ...",
        "board packages|pins, clocks|PHY, console"])],
]


def text(x: float, y: float, s: str, size: int, weight: str = "normal", fill: str = "#1d2433") -> str:
    return (f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" font-weight="{weight}" fill="{fill}" '
            f'text-anchor="middle">{escape(s)}</text>')


def main() -> None:
    parts: list[str] = []
    y = M + 40
    parts.append(text(W / 2, M + 18, "rto5s", 22, "bold"))
    for row in ROWS:
        boxes_row = any(g[3] for g in row)
        h = TITLE_H + (BOX_H + GAP if boxes_row else 6)
        inner = W - 2 * M - GAP * (len(row) - 1)
        total = sum(g[2] for g in row)
        x = M
        for title, colour, weight, boxes in row:
            gw = inner * weight / total
            parts.append(f'<rect x="{x:.1f}" y="{y}" width="{gw:.1f}" height="{h}" rx="8" fill="{colour}" '
                         f'stroke="#8a93a6" stroke-width="1"/>')
            parts.append(text(x + gw / 2, y + 18, title, 14, "bold"))
            if boxes:
                bw = (gw - GAP * (len(boxes) + 1)) / len(boxes)
                bx = x + GAP
                for b in boxes:
                    head, *details = b.split("|")
                    parts.append(f'<rect x="{bx:.1f}" y="{y + TITLE_H}" width="{bw:.1f}" height="{BOX_H}" rx="5" '
                                 f'fill="#ffffff" stroke="#b5bccb" stroke-width="1"/>')
                    parts.append(text(bx + bw / 2, y + TITLE_H + 21, head, 13, "bold"))
                    for n, d in enumerate(details):
                        parts.append(text(bx + bw / 2, y + TITLE_H + 39 + 15 * n, d, 11, fill="#4a5468"))
                    bx += bw + GAP
            x += gw + GAP
        y += h + ROW_GAP
    note = "Everything above the ports is the same code on every target processor. Even for the host tests on the PC only the port is exchanged."
    parts.append(text(W / 2, y + 4, note, 12, fill="#4a5468"))
    height = y + 20
    svg = (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {height}" width="{W}" height="{height}" '
           f'font-family="Segoe UI, Helvetica, Arial, sans-serif">\n'
           f'<rect width="{W}" height="{height}" fill="#ffffff"/>\n' + "\n".join(parts) + "\n</svg>\n")
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(svg, encoding="utf-8", newline="\n")
    print(f"{OUT} ({W} x {height})")


if __name__ == "__main__":
    main()
