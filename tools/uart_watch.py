#!/usr/bin/env python3
"""uart_watch.py — 带时间戳的串口监视器（诊断用）

用途：在用户移动接线时，记录"第几秒收到了多少字节"，从而判断
到底哪一次插针产生了数据。

用法：
    python3 uart_watch.py /dev/serial0 180
"""

import sys
import time

import serial


def main() -> int:
    port = sys.argv[1] if len(sys.argv) > 1 else "/dev/serial0"
    duration = float(sys.argv[2]) if len(sys.argv) > 2 else 60.0

    ser = serial.Serial(port, 115200, timeout=0.2)
    print(f"watching {port} @115200 for {duration:.0f}s ...", flush=True)

    t0 = time.time()
    total = 0
    while time.time() - t0 < duration:
        data = ser.read(4096)
        if data:
            total += len(data)
            print(f"[{time.time() - t0:6.2f}s] +{len(data)}B  {data!r}", flush=True)

    print(f"=== END total={total} bytes in {duration:.0f}s ===", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
