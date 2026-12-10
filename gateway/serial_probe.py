#!/usr/bin/env python3
"""
EdgeCollect - 串口探针

用途：验收 STM32 <-> 树莓派 的 UART 链路，并解析 bringup 固件的数据帧。

用法：
    python3 serial_probe.py                              # 默认 /dev/serial0 115200
    python3 serial_probe.py --port /dev/ttyUSB0          # 用 USB-TTL 时
    python3 serial_probe.py --send hello                 # 反向测试：发一行给 STM32
    python3 serial_probe.py --duration 30                # 测 30 秒后退出

固件帧格式（bringup-1）：
    BOOT,bringup-1,sysclk=64MHz
    DATA,<seq>,<uptime_ms>,<temp_x10>,<adc_raw>
    ECHO,<原文>
"""

import argparse
import sys
import time
from collections import deque

try:
    import serial
except ImportError:
    sys.exit("缺少 pyserial：sudo apt install -y python3-serial  或  pip install pyserial")


def parse_data(parts):
    """DATA,seq,ms,tdc,raw -> dict ；格式不符返回 None"""
    if len(parts) != 5:
        return None
    try:
        return {
            "seq": int(parts[1]),
            "ms": int(parts[2]),
            "temp_c": int(parts[3]) / 10.0,
            "adc": int(parts[4]),
        }
    except ValueError:
        return None


def main():
    ap = argparse.ArgumentParser(description="EdgeCollect 串口探针")
    ap.add_argument("--port", default="/dev/serial0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--send", help="打开串口后发送这一行（自动补 \\r\\n）")
    ap.add_argument("--duration", type=float, default=0, help="运行秒数，0 表示一直跑")
    args = ap.parse_args()

    try:
        ser = serial.Serial(args.port, args.baud, timeout=1.0)
    except serial.SerialException as e:
        sys.exit(f"打不开串口 {args.port}: {e}\n"
                 f"检查：ls -l /dev/serial0、dialout 组、串口是否被 getty 占用")

    print(f"已打开 {args.port} @ {args.baud} 8N1，Ctrl+C 退出")

    if args.send:
        ser.write((args.send + "\r\n").encode())
        ser.flush()
        print(f">>> 已发送: {args.send!r}（期待 STM32 回 ECHO）")

    temps = deque(maxlen=60)
    total = 0
    gaps = 0
    last_seq = None
    bad = 0
    t_start = time.time()
    t_window = t_start
    window_count = 0

    try:
        while True:
            raw = ser.readline()
            if not raw:
                if args.duration and time.time() - t_start >= args.duration:
                    break
                continue

            line = raw.decode("ascii", errors="replace").strip()
            if not line:
                continue
            parts = line.split(",")
            tag = parts[0]

            if tag == "BOOT":
                print(f"[BOOT] {','.join(parts[1:])}")
            elif tag == "ECHO":
                print(f"[ECHO] {','.join(parts[1:])}   <-- 反向链路 OK")
            elif tag == "DATA":
                d = parse_data(parts)
                if d is None:
                    bad += 1
                    print(f"[BAD ] {line}")
                    continue

                if last_seq is not None and d["seq"] != last_seq + 1:
                    gaps += 1
                    print(f"[GAP ] 序号 {last_seq} -> {d['seq']}（丢了 {d['seq'] - last_seq - 1} 帧）")
                last_seq = d["seq"]

                total += 1
                window_count += 1
                temps.append(d["temp_c"])
                print(f"[#{d['seq']:>4}] t={d['ms']:>7}ms  temp={d['temp_c']:>5.1f}C  adc={d['adc']}")

                now = time.time()
                if now - t_window >= 5.0:
                    rate = window_count / (now - t_window)
                    avg = sum(temps) / len(temps)
                    print(f"---- {now - t_window:.0f}s: {window_count} 帧, {rate:.2f} 帧/秒, "
                          f"平均 {avg:.1f}C, 序号缺口 {gaps} ----")
                    t_window, window_count = now, 0
            else:
                print(f"[RAW ] {line}")

            if args.duration and time.time() - t_start >= args.duration:
                break
    except KeyboardInterrupt:
        pass
    finally:
        ser.close()
        elapsed = time.time() - t_start
        print(f"\n==== 结束：{total} 帧 / {elapsed:.1f}s"
              f"（{total / elapsed if elapsed else 0:.2f} 帧/秒），"
              f"缺口 {gaps}，解析失败 {bad} ====")


if __name__ == "__main__":
    main()
