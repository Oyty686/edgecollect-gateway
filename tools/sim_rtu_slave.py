#!/usr/bin/env python3
"""Modbus RTU 从站模拟器（用于验证网关「只加配置就能接第三台设备」）.

用法:  python3 sim_rtu_slave.py <串口设备> [从站地址]
典型:  socat -d -d pty,raw,echo=0,link=/tmp/ttyV0 pty,raw,echo=0,link=/tmp/ttyV1 &
       python3 sim_rtu_slave.py /tmp/ttyV1 2
"""

import sys
import time

import serial

SLAVE = int(sys.argv[2]) if len(sys.argv) > 2 else 2
REGS = {
    0: 265,      # 温度 x10 -> 26.5 °C
    1: 1230,     # 电压 x100 -> 12.30 V
    2: 0,        # uptime 高字
    3: 0,        # uptime 低字
    4: 0,        # 帧计数
    5: 0,        # CRC 错误
    6: 100,      # 固件版本 1.00
    7: SLAVE,    # 从站地址
}
BOOT = time.time()


def crc16(buf):
    crc = 0xFFFF
    for b in buf:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return crc


def with_crc(pdu):
    c = crc16(pdu)
    return bytes(pdu) + bytes([c & 0xFF, c >> 8])


def exception(fc, code):
    return with_crc([SLAVE, fc | 0x80, code])


def handle(frame):
    if len(frame) < 4:
        return None
    body, crc = frame[:-2], frame[-2] | (frame[-1] << 8)
    if crc16(body) != crc or body[0] != SLAVE:
        return None
    fc = body[1]
    if fc in (3, 4):
        if len(body) != 6:
            return exception(fc, 3)
        start = (body[2] << 8) | body[3]
        count = (body[4] << 8) | body[5]
        if not 1 <= count <= 125:
            return exception(fc, 3)
        if start + count > len(REGS):
            return exception(fc, 2)
        data = []
        for i in range(start, start + count):
            v = REGS.get(i, 0)
            data += [v >> 8, v & 0xFF]
        return with_crc([SLAVE, fc, len(data)] + data)
    if fc == 6:
        if len(body) != 6:
            return exception(fc, 3)
        reg = (body[2] << 8) | body[3]
        val = (body[4] << 8) | body[5]
        REGS[reg] = val
        return with_crc(body)
    return exception(fc, 1)


def main():
    port = sys.argv[1]
    ser = serial.Serial(port, 115200, timeout=0.02)
    print(f"RTU 模拟器就绪：{port} slave={SLAVE}", flush=True)
    buf = bytearray()
    last = 0.0
    while True:
        chunk = ser.read(64)
        now = time.time()
        if chunk:
            buf += chunk
            last = now
        if buf and now - last > 0.005:          # 5 ms 静默 = 一帧结束
            frame = bytes(buf)
            buf.clear()
            REGS[3] = int(time.time() - BOOT) & 0xFFFF
            REGS[2] = (int(time.time() - BOOT) >> 16) & 0xFFFF
            resp = handle(frame)
            if resp:
                ser.write(resp)
                REGS[4] = (REGS[4] + 1) & 0xFFFF


if __name__ == "__main__":
    main()
