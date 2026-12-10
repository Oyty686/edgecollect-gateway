#!/usr/bin/env python3
"""modbus_poll.py — 最小 Modbus RTU 主站（验证 STM32 从站用）

用法：
    python3 modbus_poll.py /dev/serial0 1 0 8
    python3 modbus_poll.py /dev/serial0 1 0 8 --repeat 10

寄存器映射（STM32 端）：
    0x0000  温度 x10 (°C)
    0x0001  ADC 原始值（内部温度传感器，12bit）
    0x0002  运行秒数低 16 位
    0x0003  运行秒数高 16 位
    0x0004  已处理帧数
    0x0005  CRC 错误计数
    0x0006  固件版本（0x0100 = 1.0）
    0x0007  从站地址
"""

import sys
import time

import serial


def crc16(data: bytes) -> int:
    crc = 0xFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0xA001
            else:
                crc >>= 1
    return crc


def build_request(addr: int, func: int, start: int, count: int) -> bytes:
    pdu = bytes([addr, func, start >> 8, start & 0xFF, count >> 8, count & 0xFF])
    crc = crc16(pdu)
    return pdu + bytes([crc & 0xFF, crc >> 8])


def poll_once(ser: serial.Serial, slave: int, start: int, count: int) -> bool:
    req = build_request(slave, 0x03, start, count)
    ser.reset_input_buffer()
    ser.write(req)

    # 响应帧：从站地址(1) + 功能码(1) + 字节数(1) + 数据(2N) + CRC(2)
    expected = 5 + count * 2
    resp = ser.read(expected)

    if len(resp) != expected:
        print(f"  [FAIL] 收到 {len(resp)} 字节，期望 {expected}：{resp.hex(' ')}")
        return False

    if crc16(resp[:-2]) != (resp[-2] | (resp[-1] << 8)):
        print(f"  [FAIL] CRC 不匹配：{resp.hex(' ')}")
        return False

    if resp[1] & 0x80:
        print(f"  [FAIL] 异常响应，异常码 = 0x{resp[2]:02X}")
        return False

    values = [(resp[3 + i * 2] << 8) | resp[4 + i * 2] for i in range(count)]

    if start == 0:
        temp_c = values[0] / 10.0
        print(
            f"  [OK] 温度={temp_c:5.1f}C  adc={values[1]:5d}  "
            f"uptime={values[2] + (values[3] << 16):6d}s  "
            f"fwd={values[4]:3d}  crcerr={values[5]}  "
            f"ver=0x{values[6]:04X}  addr={values[7]}"
            if count >= 8
            else f"  [OK] {values}"
        )
    else:
        print(f"  [OK] {values}")
    return True


def main() -> int:
    if len(sys.argv) < 5:
        print(__doc__)
        return 2

    port = sys.argv[1]
    slave = int(sys.argv[2], 0)
    start = int(sys.argv[3], 0)
    count = int(sys.argv[4], 0)
    repeat = 1
    if "--repeat" in sys.argv:
        repeat = int(sys.argv[sys.argv.index("--repeat") + 1], 0)

    ser = serial.Serial(port, 115200, timeout=0.3)
    print(f"{port} @115200  从站={slave}  起始=0x{start:04X}  数量={count}  重复={repeat}")

    ok = 0
    for i in range(repeat):
        if poll_once(ser, slave, start, count):
            ok += 1
        else:
            print(f"  请求帧：{build_request(slave, 0x03, start, count).hex(' ')}")
        if repeat > 1:
            time.sleep(0.2)

    print(f"=== {ok}/{repeat} 成功 ===")
    return 0 if ok == repeat else 1


if __name__ == "__main__":
    sys.exit(main())
