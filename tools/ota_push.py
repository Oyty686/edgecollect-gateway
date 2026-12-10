#!/usr/bin/env python3
"""在树莓派上通过 Modbus RTU 给 STM32 推送新固件（OTA）。

用法（树莓派上、网关服务已停止）：
    python3 ota_push.py firmware.bin [--port /dev/serial0] [--slave 1]

协议（厂商自定义功能码）：
    0x41 BEGIN : size(4) + crc32(4)      -> status(1)
    0x42 DATA  : offset(4) + payload(N)  -> status(1) + acked(4)
    0x43 FINISH: 无负载                   -> status(1)，随后设备重启进 bootloader
    0x44 ABORT : 无负载                   -> status(1)

状态码：0=成功 1=状态错误 2=偏移/长度错误 3=越界 4=Flash 失败。
"""

import argparse
import sys
import time
import zlib

import serial

FC_BEGIN = 0x41
FC_DATA = 0x42
FC_FINISH = 0x43
FC_ABORT = 0x44
CHUNK = 200


def crc16(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if (crc & 1) else crc >> 1
    return crc


def build(slave: int, pdu: bytes) -> bytes:
    body = bytes([slave]) + pdu
    return body + crc16(body).to_bytes(2, "little")


def read_frame(ser: serial.Serial, timeout: float = 2.0) -> bytes:
    """读到总线静默为止（设备侧判帧同理）。"""
    deadline = time.time() + timeout
    data = bytearray()
    while time.time() < deadline:
        chunk = ser.read(1)
        if chunk:
            data += chunk
            deadline = time.time() + 0.05
        elif data:
            break
    return bytes(data)


def transact(ser: serial.Serial, slave: int, pdu: bytes, timeout: float) -> bytes:
    ser.reset_input_buffer()
    ser.write(build(slave, pdu))
    ser.flush()
    frame = read_frame(ser, timeout)
    if len(frame) < 5:
        raise RuntimeError(f"响应太短（{len(frame)} 字节）")
    if crc16(frame[:-2]) != int.from_bytes(frame[-2:], "little"):
        raise RuntimeError("响应 CRC 错误")
    if frame[0] != slave:
        raise RuntimeError(f"从站地址不匹配：{frame[0]}")
    return frame


def fw_version(ser: serial.Serial, slave: int) -> int:
    """读保持寄存器 0x0006（固件版本 ×100）。"""
    f = transact(ser, slave, bytes([0x03, 0x00, 0x06, 0x00, 0x01]), 1.0)
    return int.from_bytes(f[3:5], "big")


def push(port: str, slave: int, bin_path: str, stop_after: int = 0) -> int:
    with open(bin_path, "rb") as fp:
        image = fp.read()
    size = len(image)
    crc = zlib.crc32(image) & 0xFFFFFFFF
    print(f"镜像 {bin_path}: {size} 字节, CRC32 = 0x{crc:08X}")

    ser = serial.Serial(port, 115200, timeout=0.05)
    time.sleep(0.1)

    # 1) BEGIN：设备擦除暂存区（24 页，约 0.5~1 秒，超时给宽一点）
    f = transact(ser, slave, bytes([FC_BEGIN]) + size.to_bytes(4, "big") + crc.to_bytes(4, "big"), 6.0)
    if f[2] != 0:
        print(f"[FAIL] BEGIN 返回 {f[2]}")
        return 1
    print("BEGIN ok，暂存区已擦除")

    # 2) DATA：200 字节一块
    sent = 0
    t0 = time.time()
    while sent < size:
        if stop_after and sent >= stop_after:
            # 负向测试：主动中断，设备应保持旧固件继续运行
            f = transact(ser, slave, bytes([FC_ABORT]), 2.0)
            print(f"[TEST] 已中断传输（{sent} 字节后 ABORT），设备返回 {f[2]}")
            ser.close()
            return 0
        block = image[sent:sent + CHUNK]
        pdu = bytes([FC_DATA]) + sent.to_bytes(4, "big") + block
        f = transact(ser, slave, pdu, 3.0)
        if f[2] != 0:
            print(f"[FAIL] 偏移 {sent} 返回 {f[2]}")
            return 1
        acked = int.from_bytes(f[3:7], "big")
        if acked != sent + len(block):
            print(f"[FAIL] 确认偏移不符：期望 {sent + len(block)}，收到 {acked}")
            return 1
        sent += len(block)
        if sent % (CHUNK * 5) == 0 or sent == size:
            print(f"  已写入 {sent}/{size} 字节 ({(sent / size) * 100:.1f}%)")

    dt = time.time() - t0
    print(f"传输完成 {size} 字节，用时 {dt:.2f}s（{size / dt / 1024:.1f} KB/s）")

    # 3) FINISH：校验 + 写元数据，设备 300ms 后自动重启
    f = transact(ser, slave, bytes([FC_FINISH]), 5.0)
    if f[2] != 0:
        print(f"[FAIL] FINISH 返回 {f[2]}")
        return 1
    print("FINISH ok，设备正在重启并由 bootloader 安装…")
    ser.close()

    # 4) 等待重启 + bootloader 拷贝，然后读版本
    before = None
    for _ in range(20):
        time.sleep(0.5)
        try:
            ser = serial.Serial(port, 115200, timeout=0.2)
            before = fw_version(ser, slave)
            ser.close()
            break
        except Exception:
            continue
    if before is None:
        print("[WARN] 重启后暂时没读到版本，请稍后手动确认")
        return 0
    print(f"重启后固件版本 = {before / 100:.2f}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("bin")
    ap.add_argument("--port", default="/dev/serial0")
    ap.add_argument("--slave", type=int, default=1)
    ap.add_argument("--stop-after", type=int, default=0,
                    help="负向测试：写入这么多字节后中断（不应安装新固件）")
    args = ap.parse_args()
    return push(args.port, args.slave, args.bin, args.stop_after)


if __name__ == "__main__":
    sys.exit(main())
