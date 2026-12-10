#!/usr/bin/env python3
"""配置导出/导入回归：GET /config → POST /config 往返，空配置应被拒绝。"""
import json
import urllib.error
import urllib.request

BASE = "http://127.0.0.1:8080/api/v1"


def call(path, data=None, method=None):
    body = None if data is None else json.dumps(data).encode()
    req = urllib.request.Request(
        BASE + path, data=body, method=method,
        headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=5) as r:
        return json.load(r)


cfg = call("/config")
print("导出:", [d["id"] for d in cfg["devices"]], "version=", cfg.get("version"))

devs = call("/config", cfg, "POST")
print("导入:", [d["id"] for d in devs])

print("校验空配置:", end=" ")
try:
    call("/config", {"devices": []}, "POST")
    print("UNEXPECTED OK")
except urllib.error.HTTPError as e:
    print(e.code, json.loads(e.read().decode()).get("error"))

print("校验坏设备:", end=" ")
try:
    call("/config", {"devices": [{"id": "x", "params": {"slave": 0}, "points": []}]}, "POST")
    print("UNEXPECTED OK")
except urllib.error.HTTPError as e:
    print(e.code, json.loads(e.read().decode()).get("error"))
