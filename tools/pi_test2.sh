#!/bin/bash
# EdgeCollect 崩溃恢复 / 优雅退出测试（在树莓派上运行）
cd /home/pi/native || exit 1

echo "=== T4 kill -9 崩溃恢复 ==="
before=$(curl -s localhost:8080/api/v1/health)
echo "before: $before"
rows_before=$(echo "$before" | python3 -c 'import sys,json;print(json.load(sys.stdin)["db_rows"])')
pkill -9 -x gateway
sleep 1
echo "--- 崩溃后数据库检查（WAL 恢复）---"
python3 - <<'EOF'
import sqlite3
c = sqlite3.connect('/home/pi/native/data/gateway.db')
print('integrity_check:', c.execute('PRAGMA integrity_check').fetchone()[0])
print('sample rows    :', c.execute('select count(*) from sample').fetchone()[0])
print('duplicate ts   :', c.execute('select count(*)-count(distinct ts) from sample').fetchone()[0])
print('device_status  :', c.execute('select count(*) from device_status').fetchone()[0])
EOF

echo "--- 重启 ---"
(nohup ./gateway -c etc/gateway.conf >> /tmp/gw.log 2>&1 &)
sleep 3
after=$(curl -s localhost:8080/api/v1/health)
echo "after:  $after"
rows_after=$(echo "$after" | python3 -c 'import sys,json;print(json.load(sys.stdin)["db_rows"])')
echo "rows_before=$rows_before rows_after=$rows_after（应 >= before，且差值≈停机秒数）"

echo
echo "=== T5 SIGTERM 优雅退出 ==="
pkill -TERM -x gateway
sleep 2
tail -4 /tmp/gw.log
echo "剩余进程: $(pgrep -x gateway | wc -l)"
echo "WAL 文件: $(ls -1 data/gateway.db-wal 2>/dev/null | wc -l)（优雅退出并 checkpoint 后应为 0 字节或不存在）"
ls -l data/gateway.db* 2>/dev/null | awk '{print $5, $9}'

echo "--- 再次启动 ---"
(nohup ./gateway -c etc/gateway.conf >> /tmp/gw.log 2>&1 &)
sleep 3
curl -s localhost:8080/api/v1/health
echo
