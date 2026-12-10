#!/bin/bash
# 启动虚拟 Modbus RTU 从站（socat pty 对 + Python 模拟器）
pkill -f sim_rtu_slave.py 2>/dev/null
pkill -f 'socat -d -d pty' 2>/dev/null
sleep 1
rm -f /tmp/ttyV0 /tmp/ttyV1

setsid socat -d -d pty,raw,echo=0,link=/tmp/ttyV0 pty,raw,echo=0,link=/tmp/ttyV1 \
  >/tmp/socat.log 2>&1 < /dev/null &
sleep 1

setsid python3 /home/pi/sim_rtu_slave.py /tmp/ttyV1 2 \
  >/tmp/sim.log 2>&1 < /dev/null &
sleep 1
echo "socat: $(pgrep -f 'socat -d -d pty' | wc -l), sim: $(pgrep -f sim_rtu_slave.py | wc -l)"
ls -l /tmp/ttyV0 /tmp/ttyV1 2>&1
head -2 /tmp/sim.log
