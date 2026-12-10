#!/bin/bash
# 网关 REST CRUD 回归测试（在树莓派上运行）
set -u
B=http://127.0.0.1:8080/api/v1
PY="python3 -c"

ids() { $PY 'import sys,json;d=json.load(sys.stdin);print([(x["id"],"online" if x["status"]["online"] else "offline") for x in d])'; }

echo "== 1. health =="
curl -s -m 3 $B/health; echo

echo "== 2. 初始设备 =="
curl -s -m 3 $B/devices | ids

echo "== 3. 新增 sim-02（只加配置，不改代码） =="
curl -s -m 3 -X POST $B/devices -H 'Content-Type: application/json' --data-binary @/home/pi/native/testdata/sim02.json | ids

echo "== 4. 非法从站地址应 400 =="
code=$(curl -s -m 3 -o /tmp/bad.json -w '%{http_code}' -X POST $B/devices \
  -H 'Content-Type: application/json' \
  -d '{"id":"bad","name":"x","params":{"port":"/dev/serial0","slave":300},"points":[{"key":"a","addr":0}]}')
echo "HTTP $code -> $(cat /tmp/bad.json)"

echo "== 5. 新增后立刻删除 tmp-03 =="
curl -s -m 3 -X POST $B/devices -H 'Content-Type: application/json' \
  -d '{"id":"tmp-03","name":"临时","params":{"port":"/dev/serial0","baud":115200,"slave":3},"points":[{"key":"temp","type":"int16","func":3,"addr":0,"scale":0.1}]}' >/dev/null
curl -s -m 3 -X DELETE $B/devices/tmp-03; echo

echo "== 6. 编辑 sim-02 名称 =="
curl -s -m 3 -X PUT $B/devices/sim-02 -H 'Content-Type: application/json' \
  -d '{"name":"模拟节点 02b","params":{"port":"/dev/serial0","baud":115200,"slave":2},"points":[{"key":"temp","label":"温度","unit":"C","type":"int16","func":3,"addr":0,"scale":0.1}]}' \
  | $PY 'import sys,json;d=json.load(sys.stdin);print([(x["id"],x["name"]) for x in d])'

echo "== 7. series 查询 =="
curl -s -m 3 "$B/series?device=stm32-01&point=temp&limit=3"; echo

echo "== 8. 最终设备列表（等 3 秒让采集线程判定 sim-02 离线） =="
sleep 3
curl -s -m 3 $B/devices | ids
curl -s -m 3 $B/health; echo
