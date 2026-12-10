#!/usr/bin/env python3
"""打印设备在线状态与 health。

用法：
  python tools/pi_dev_state.py                 # 默认 192.168.1.100
  python tools/pi_dev_state.py 127.0.0.1       # 在树莓派本机运行
"""
import json
import sys
import urllib.request

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.1.100"
BASE = f"http://{HOST}:8080/api/v1"

with urllib.request.urlopen(f"{BASE}/devices", timeout=4) as r:
    devs = json.load(r)
for d in devs:
    st = d.get("status", {})
    vals = ",".join(f"{k}={v:g}" for k, v in st.get("values", {}).items())
    print(f"{d['id']:10s} online={str(st.get('online')):5s} rtt={st.get('rtt_ms')}ms {vals}")

with urllib.request.urlopen(f"{BASE}/health", timeout=4) as r:
    print(json.load(r))
