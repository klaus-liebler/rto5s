#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""802.11 frames for the ESP32-S3 QEMU radio model (QEMU patch 0037, docs/esp32s3-wifi-hw/dma.md).

  python tools/wifi_frames.py beacons <out.pcap> [ssid] [channel]
  python tools/wifi_frames.py show <in.pcap>

`beacons` writes a pcap (link type 105, IEEE 802.11 without FCS) with one beacon of an open access
point (BSSID 02:00:00:00:a9:01, locally administered) and one protected data frame of it to the
model's station (02:00:00:00:53:01; a CCMP header and an opaque body), for ESP32S3_WIFI_RX_PCAP:
the model receives one of them every 10 ms, in turn. `show` lists the frames of a pcap (e.g. ESP32S3_WIFI_TX_PCAP) by type and addresses.
"""
import struct
import sys

LINKTYPE_IEEE802_11 = 105
BSSID = bytes.fromhex("020000 00a901".replace(" ", ""))
STATION = bytes.fromhex("02000000 5301".replace(" ", ""))


def beacon(ssid: str, channel: int) -> bytes:
    header = struct.pack("<HH6s6s6sH", 0x0080, 0, b"\xff" * 6, BSSID, BSSID, 0)
    body = struct.pack("<QHH", 0, 100, 0x0001)  # timestamp, interval 100 TU, ESS
    name = ssid.encode()
    body += bytes([0, len(name)]) + name
    body += bytes([1, 8, 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24])  # rates
    body += bytes([3, 1, channel])  # DS parameter set
    return header + body


def protected_data() -> bytes:
    """A data frame from the AP to the station (FromDS, Protected): CCMP header with PN 1 and key
    ID 0, 16 bytes of body, 8 bytes of MIC. The MAC drops it while its crypto control says so
    (datapath.hpp); nothing decrypts it."""
    header = struct.pack("<HH6s6s6sH", 0x4208, 0, STATION, BSSID, BSSID, 0x0010)
    ccmp = bytes([1, 0, 0, 0x20, 0, 0, 0, 0])
    return header + ccmp + bytes(range(16)) + bytes(8)


def write_pcap(path: str, frames: list[bytes]) -> None:
    with open(path, "wb") as f:
        f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, LINKTYPE_IEEE802_11))
        for frame in frames:
            f.write(struct.pack("<IIII", 0, 0, len(frame), len(frame)))
            f.write(frame)


def read_pcap(path: str) -> list[bytes]:
    data = open(path, "rb").read()
    frames, at = [], 24
    while at + 16 <= len(data):
        caplen = struct.unpack_from("<I", data, at + 8)[0]
        frames.append(data[at + 16:at + 16 + caplen])
        at += 16 + caplen
    return frames


def describe(frame: bytes) -> str:
    if len(frame) < 24:
        return f"short frame ({len(frame)} bytes)"
    fc = struct.unpack_from("<H", frame)[0]
    kind, subtype = (fc >> 2) & 3, (fc >> 4) & 15
    mac = lambda o: ":".join(f"{b:02x}" for b in frame[o:o + 6])
    return f"type {kind} subtype {subtype:2d}  {len(frame):4d} bytes  to {mac(4)}  from {mac(10)}  bssid {mac(16)}"


def main() -> int:
    if len(sys.argv) >= 3 and sys.argv[1] == "beacons":
        ssid = sys.argv[3] if len(sys.argv) > 3 else "rto5s-qemu"
        channel = int(sys.argv[4]) if len(sys.argv) > 4 else 6
        write_pcap(sys.argv[2], [beacon(ssid, channel), protected_data()])
        return 0
    if len(sys.argv) == 3 and sys.argv[1] == "show":
        for frame in read_pcap(sys.argv[2]):
            print(describe(frame))
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
