#!/bin/bash
# 重启网关（脱离 SSH 会话）
cd /home/pi/native || exit 1
pkill -x gateway
sleep 1
setsid ./gateway -c etc/gateway.conf > gateway.log 2>&1 < /dev/null &
sleep 1
pgrep -x gateway && echo RESTARTED
