#!/bin/bash
# 5 分钟稳定性 soak：每 60s 采样 health 与进程资源
cd /home/pi/native || exit 1
for i in $(seq 1 5); do
  echo "[$(date +%H:%M:%S)] $(curl -s --max-time 3 localhost:8080/api/v1/health)"
  ps -o pcpu,rss -C gateway --no-headers | awk '{print "    cpu="$1"% rss="$2"KB"}'
  sleep 60
done
echo "=== soak done ==="
grep -c 'ERROR' /tmp/gw.log
