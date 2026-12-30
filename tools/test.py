#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Builds and runs the tests a change needs (the rule is in CLAUDE.md, "Which tests run").

  python tools/test.py               changes in the working tree
  python tools/test.py --since REV   ... and the commits since REV
  python tools/test.py --all         everything: every host test, every emulator test
  python tools/test.py --dry-run     only show the selection

A changed package runs all its host tests and the emulator tests that cover it. An unchanged package
runs its basic tests: the first test of each of its test files. A change that belongs to no package
(CMake, shared headers, test fixtures) runs all host tests.
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TESTS = ROOT / "tests"
CHIPS = ["arm", "arm-g431", "arm-h743", "arm-f103", "arm-f407", "esp32s3"]
SELFTEST = {preset: "selftest" for preset in CHIPS}  # the kernel self-test (apps/selftest)
NET = {"arm-h743": "net_renode"}  # the target hardware (FCU revision 3); the same test on the H563 runs with its port

# package: changed paths, its test files (glob in tests/), emulator tests and other ctests (preset: ctest -R)
PACKAGES: dict[str, tuple[str, list[str], dict[str, str]]] = {
    # the application configuration (rtos/app_config.hpp): the defaults are read by every package, the
    # header mechanism has its own program (tests/app_config, ctest app_config)
    "config": (r"include/rtos/(app_)?config\.hpp|tests/app_config/", ["app_config"], {"host": "app_config"}),
    "kernel": (r"include/rtos/(kernel|sync)/|port/(cortex_m|stm32|xtensa_lx7)/|apps/selftest/", ["kernel", "cortex_m_port", "sync", "seqlock", "sync_foreign", "block_pool"], SELFTEST),
    "foreign": (r"include/rtos/foreign/", ["foreign_heap"], {"esp32s3": "."}),  # OS adapter objects of foreign code (Wi-Fi blobs)
    "h563": (r"port/(stm32h563|cortex_m33)/|boards/fcu/", ["cortex_m_port", "port_config"], {"arm": "."}),
    "g431": (r"port/(stm32g431|cortex_m4)/|apps/stm32g431/", ["cortex_m_port", "port_config_g4"], {"arm-g431": "."}),
    "h743": (r"port/(stm32h743|cortex_m7|cortex_m4)/|boards/fcu_rev3/|apps/(stm32h743|hwtest|switchbench)/", ["cortex_m_port", "port_config_h7"], {"arm-h743": "."}),
    "f103": (r"port/(stm32f103|cortex_m3)/|apps/stm32f103/", ["port_config_f1"], {"arm-f103": "."}),
    "f407": (r"port/(stm32f407|cortex_m4)/|apps/stm32f407/", ["cortex_m_port", "port_config_f4"], {"arm-f407": "."}),
    "esp32s3": (r"port/(esp32s3|xtensa_lx7)/|apps/esp32s3/|cmake/xtensa-esp32s3|tools/esp_image\.py|tools/ulp_embed\.py|tools/riscv/|tools/gen_esp32s3_(signals|wifi_osi|wifi_regulatory|phy_init_data)\.py|tools/wifi_(frames|trace_diff|phy_trace_check)\.py|emulation/qemu-esp32/|tests/esp32s3_profile/|boards/no_profile/",
                ["port_config_esp32s3", "esp32s3_wifi_mac"], {"esp32s3": "."}),
    "emulation": (r"emulation/(run|qemu/|renode)", [], {preset: "." for preset in CHIPS}),
    "log": (r"include/rtos/log/", ["log"], {}),
    "audio": (r"(include/rtos|src)/audio/|third_party/minimp3/|tests/audio/", ["audio"], {}),  # MP3 on minimp3
    "update": (r"(include/rtos|src)/update/", ["update"], {}),  # update files, firmware and package slots
    "web": (r"include/rtos/web/|web/protocol/", ["web_manager", "wifi_dual"], {}),  # web manager, its plugins and driver adapters
    "wifi": (r"(include/rtos|src)/wifi/", ["wifi80211", "wifi_wpa", "wifi_link", "wifi_ap", "wifi_dual", "wifi_power_save", "wifi_iq"], {"esp32s3": "esp32s3_wifi"}),  # 802.11 upper MAC
    "net": (r"include/rtos/net/|src/net/|apps/net/|emulation/net_test|tests/net_(slots/|grant)|web/",  # web/: fcu_net's web app
            ["net", "net_slots", "ipv6", "net_services", "dhcp*", "tcp_server", "tls", "http*", "websocket*", "fuzz", "ssh", "ssh_shell", "mqtt", "modbus"],
            {**NET, "host": "net_slots"}),  # net_slots: programs that must not compile (tests/net_slots)
    "auth": (r"(include/rtos|src)/auth/", ["auth"], {}),
    "modbus": (r"include/rtos/modbus/", ["modbus"], NET),
    "json": (r"include/rtos/json/|tests/json_suite", ["json", "mqtt"], {}),
    "mqtt": (r"include/rtos/(mqtt/|net/mqtt)", ["mqtt"], NET),
    "opcua": (r"include/rtos/opcua/|src/opcua/|tests/open62541/", ["opcua*"], NET),
    "bacnet": (r"(include/rtos|src)/bacnet/|(emulation/conformance|tests|third_party)/vts/", ["bacnet*"],
               {**NET, "host": "bacnet_vts"}),  # bacnet_vts: the BACnet VTS scripts (tests/vts)
    "ethercat": (r"include/rtos/ethercat/|include/rtos/devices/lan9253", ["ethercat", "canopen"],
                 {"host": "canopen_python|canopen_lely"}),  # the CANopen slave serves the same dictionary
    "canopen": (r"include/rtos/canopen/|tests/canopen_interop/|emulation/conformance/canopen/|tools/canopen/",
                ["canopen"], {"host": "canopen_python|canopen_lely"}),  # independent masters (tests/canopen_interop)
    "plc": (r"include/rtos/plc/|src/plc/|tests/plc_corpus/|apps/plc(bench|slots)/", ["plc*"], {"arm": "plcslots"}),
    "storage": (r"include/rtos/storage/", ["flash_fs", "flash_disk", "sd_card", "nvs", "plc_slot*", "auth"], {"arm": "flashfs|sdcard|plcslots"}),
    "fs": (r"include/rtos/fs/|tests/fat_compat/", ["fat", "fs_path", "flash_disk", "flash_fs"], {"arm": "sdcard|flashfs"}),
    "control": (r"include/rtos/control/", ["control"], {}),  # PID controllers
    "motion": (r"include/rtos/motion/", ["motion", "*stepper"], {"arm": "stepper"}),
    "w5500": (r"include/rtos/devices/(w5500|spi)\.hpp|apps/w5500/|emulation/(w5500_test|renode/W5500)", ["w5500"], {"arm": "w5500"}),  # Ethernet on SPI
    "spi": (r"include/rtos/devices/spi\.hpp|apps/spi_dma/|/spi(_dma)?\.hpp|/(gpdma|gdma)\.hpp|/stm32h7/dma\.hpp|emulation/renode/(spi_loop|STM32H5_(SPI|GPDMA)|STM32H7_DMA)",
            ["port_config*"], {"arm": "spi_dma|hx711|w5500", "arm-h743": "spi_dma", "esp32s3": "spi_dma"}),  # SPI masters, by DMA too
    "onewire": (r"include/rtos/devices/(onewire|ds18b20)|apps/onewire/|/onewire(_usart|_rmt)?\.hpp|emulation/renode/(STM32_OneWire|onewire)|patches/0038",
                ["onewire", "onewire_line"], {"arm": "onewire", "arm-f103": "onewire", "esp32s3": "onewire"}),  # 1-Wire masters on USART and RMT
    "devices": (r"include/rtos/devices/", ["devices", "sensors", "onewire", "i2c_target", "display"], {"arm": "hx711|i2c"}),
    "led": (r"include/rtos/led/", ["led", "port_config_esp32s3"], {}),  # addressable LEDs; the ESP32-S3 RMT line is tested with the port
    "display": (r"include/rtos/display/|tests/display/|fonts/", ["display", "ui"], {}),
    "ui": (r"include/rtos/ui/", ["ui"], {}),
    "serial": (r"include/rtos/(serial|terminal)/", ["serial_frame", "terminal"], {}),
    "usb": (r"include/rtos/usb(_pd)?/", ["usb*", "fusb302"], {"arm-h743": "usb_renode", "esp32s3": "esp32s3_usb"}),
    "dwc2": (r"port/dwc2/", ["usb_otg_fs"], {"arm-h743": "usb_renode", "esp32s3": "esp32s3_usb"}),  # the shared DWC2 USB core
}
# The C# code generators (tools/builder): dotnet test, fully when they changed or with --all. Their
# output is checked by the C++ tests of what they generate, so unchanged they run nothing here.
BUILDER = r"tools/builder/"
NO_TESTS = r"docs/|README|CLAUDE|task\.md|performance_comparisons/|tools/|tests/fuzz/|\.git"


def git(*args: str) -> list[str]:
    return subprocess.run(["git", "-C", str(ROOT), *args], capture_output=True, text=True, check=True).stdout.split("\n")


def suites(file: Path) -> list[tuple[str, str]]:
    """(suite, test) in the order of the file."""
    return re.findall(r"^\s*(?:TYPED_)?TEST(?:_F|_P)?\((\w+),\s*(\w+)\)", file.read_text(encoding="utf-8"), re.M)


def patterns(suite: str, test: str = "*") -> list[str]:
    return [f"{suite}.{test}", f"{suite}/*.{test}", f"*/{suite}.{test}/*"]  # plain, typed, parameterized


def generate(preset: str) -> bool:
    """The builder generates what the build tree compiles in (register maps, ...) before CMake runs."""
    return run("dotnet", "run", "--project", str(ROOT / "tools/builder/rto5s_builder"), "--", "Generate", "--preset", preset)


def run(*cmd: str) -> bool:
    print("$", " ".join(c if len(c) < 200 else c[:200] + "..." for c in cmd), flush=True)
    return subprocess.run(cmd, cwd=ROOT).returncode == 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--since", default="HEAD")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    changed = [f for f in git("diff", "--name-only", args.since) + git("ls-files", "--others", "--exclude-standard") if f]
    full_files: set[Path] = set()
    emulator: dict[str, set[str]] = {}
    packages, everything = [], args.all
    for name, (paths, files, emulated) in PACKAGES.items():
        if any(re.match(paths, f) for f in changed):
            packages.append(name)
            full_files |= {p for g in files for p in TESTS.glob(f"{g}_test.cpp")}
            for preset, regex in emulated.items():
                emulator.setdefault(preset, set()).add(regex)
    for f in changed:
        if re.fullmatch(r"tests/\w+_test\.cpp", f):
            full_files.add(ROOT / f)
        elif not re.match(NO_TESTS, f) and not any(re.match(p[0], f) for p in PACKAGES.values()):
            print("belongs to no package, all host tests:", f)
            everything = True
    if args.all:
        emulator = {"host": {"bacnet_vts", "canopen_python|canopen_lely"}} | {preset: {"."} for preset in CHIPS}

    selected: list[str] = []
    for file in sorted(TESTS.glob("*_test.cpp")):
        found = suites(file)
        if file in full_files:
            selected += [p for s in dict.fromkeys(s for s, _ in found) for p in patterns(s)]
        elif found:
            selected += patterns(*found[0])
    builder = args.all or any(re.match(BUILDER, f) for f in changed)
    if builder:
        packages.append("builder")
    print("changed packages:", ", ".join(packages) or "none")
    print("emulator tests:", ", ".join(f"{p}: {'|'.join(sorted(r))}" for p, r in emulator.items()) or "none")
    if args.dry_run:
        return 0

    ok = not builder or run("dotnet", "test", str(ROOT / "tools/builder/builder.slnx"))
    ok = ok and generate("host") and run("cmake", "--preset", "host") and run("cmake", "--build", "--preset", "host")
    exe = str(ROOT / "build/host/tests/rtos_tests.exe")
    ok = ok and run(exe, "--gtest_brief=1", *([] if everything else ["--gtest_filter=" + ":".join(selected)]))
    for preset, regex in emulator.items():
        ok = ok and generate(preset) and run("cmake", "--preset", preset) and run("cmake", "--build", "--preset", preset) \
            and run("ctest", "--preset", preset, "-R", "|".join(sorted(regex)))
    print("=> passed" if ok else "=> FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
