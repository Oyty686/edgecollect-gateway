#!/usr/bin/env python3
"""抓取网关 /api/v1/health 并打印关键字段（本机直接访问，不走 SSH）。"""
import json
import sys
import urllib.request

URL = sys.argv[1] if len(sys.argv) > 1 else "http://192.168.1.100:8080/api/v1/health"
KEYS = (sys.argv[2].split(",") if len(sys.argv) > 2 else
        ["polls", "ok", "fail", "mqtt_connected", "mqtt_published",
         "outbox_pending", "mqtt_reconnects", "db_rows", "uptime_s"])

with urllib.request.urlopen(URL, timeout=4) as resp:
    data = json.load(resp)

print("  ".join(f"{k}={data.get(k)}" for k in KEYS))
