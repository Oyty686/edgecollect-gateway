#!/usr/bin/env python3
"""把 STM32 固件烧到正确地址（绕过 PlatformIO 默认上传对 OTA bootloader 的破坏）。

为什么需要这个脚本：
    firmware/modbus 的 ELF 段地址是 0x08000000 起，`pio run -t upload` 会让
    OpenOCD 直接往 0x08000000 写镜像，把 OTA bootloader 覆盖掉（表现为设备直
    接不响应、LED 常亮）。本脚本显式把 .bin 写到 0x08002000（Slot A）。

用法：
    python tools/flash.py                # 只烧应用（0x08002000）
    python tools/flash.py --part boot    # 只烧 bootloader（0x08000000）
    python tools/flash.py --part both    # 两个都烧（救砖/首次部署）
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[1]          # firmware/modbus
BUILD = PROJECT / ".pio" / "build" / "bluepill"
BOOT = PROJECT.parent / "bootloader" / ".pio" / "build" / "bluepill"


def find_openocd() -> str:
    exe = shutil.which("openocd")
    if exe:
        return exe
    home = Path(os.environ.get("USERPROFILE") or os.environ.get("HOME") or "~").expanduser()
    for cand in (
        home / ".platformio" / "packages" / "tool-openocd" / "bin" / "openocd.exe",
        home / ".platformio" / "packages" / "tool-openocd" / "bin" / "openocd",
    ):
        if cand.exists():
            return str(cand)
    raise SystemExit("找不到 openocd，请先 pip install platformio 或安装 openocd")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--part", choices=["app", "boot", "both"], default="app")
    ap.add_argument("--verify", action="store_true", default=True)
    args = ap.parse_args()

    jobs = []
    if args.part in ("app", "both"):
        jobs.append((BUILD / "firmware.bin", "0x08002000"))
    if args.part in ("boot", "both"):
        jobs.append((BOOT / "firmware.bin", "0x08000000"))
    for path, _ in jobs:
        if not path.exists():
            raise SystemExit(f"缺少固件：{path}\n先执行 python -m platformio run 编译")

    cmd = [
        find_openocd(),
        "-f", "interface/stlink.cfg",
        "-f", "target/stm32f1x.cfg",
        "-c", "init",
        "-c", "reset halt",
    ]
    # OpenOCD 的 -c 参数里反斜杠会被 TCL 当转义，这里统一成正斜杠
    for path, addr in jobs:
        cmd += ["-c", f'program {path.as_posix()} {addr} verify']
    cmd += ["-c", "reset run", "-c", "shutdown"]

    print(":: " + " ".join(jobs[0][0].name for _ in [0]) + " -> " + ", ".join(f"{p.name}@{a}" for p, a in jobs))
    proc = subprocess.run(cmd, capture_output=True, text=True)
    tail = "\n".join(line for line in (proc.stdout + proc.stderr).splitlines() if line.strip())
    print(tail[-1500:])
    if "Verified OK" not in tail:
        print("!! 烧录失败", file=sys.stderr)
        return 1
    print("OK: 烧录并校验通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
