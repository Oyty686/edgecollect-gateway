"""Raw UART dump helper (runs on the Pi)."""
import sys
import time

import serial

port = sys.argv[1] if len(sys.argv) > 1 else "/dev/serial0"
dur = float(sys.argv[2]) if len(sys.argv) > 2 else 3.0

s = serial.Serial(port, 115200, timeout=0.2)
s.reset_input_buffer()
end = time.time() + dur
buf = bytearray()
while time.time() < end:
    b = s.read(512)
    if b:
        buf += b
s.close()

print(f"port={port} duration={dur}s bytes={len(buf)}")
if buf:
    print("hex  :", buf[:400].hex(" "))
    print("ascii:", repr(bytes(buf[:400])))
else:
    print("没有收到任何字节")
