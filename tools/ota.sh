#!/bin/bash
# 在树莓派上以 root 运行：暂停网关 → OTA 推送 → 恢复网关。
# 用法： sudo bash /home/pi/ota.sh /home/pi/firmware.bin
set -u
BIN="${1:?用法: ota.sh <firmware.bin>}"

echo "== 暂停网关采集 =="
systemctl stop edge-gateway
sleep 0.5

echo "== 推送固件 =="
python3 /home/pi/ota_push.py "$BIN" --port /dev/serial0 --slave 1 "${@:2}"
RC=$?

echo "== 恢复网关 =="
systemctl start edge-gateway
sleep 1
systemctl is-active edge-gateway

exit $RC
