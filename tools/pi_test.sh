#!/bin/bash
# EdgeCollect 网关故障注入 / 边界测试（在树莓派上运行）
cd /home/pi/native || exit 1

echo "=== T1 双从站：1 在线、2 不存在（应判离线）==="
rm -f data/test2.db*
sed -e 's/^slaves = 1/slaves = 1,2/' \
    -e 's/^listen = 0.0.0.0:8080/listen = 0.0.0.0:8081/' \
    -e 's#^db = data/gateway.db#db = data/test2.db#' \
    etc/gateway.conf > /tmp/gw2.conf
(nohup ./gateway -c /tmp/gw2.conf > /tmp/gw2.log 2>&1 &)
sleep 9
echo "--- latest ---"
curl -s localhost:8081/api/v1/latest
echo
echo "--- health ---"
curl -s localhost:8081/api/v1/health
echo
echo "--- log tail ---"
tail -3 /tmp/gw2.log
pkill -f '[g]w2.conf'
sleep 0.5

echo
echo "=== T2 HTTP 状态码 / 路径穿越 ==="
for u in /nope /api/v1/nope; do
  code=$(curl -s -o /dev/null -w '%{http_code}' "localhost:8080$u")
  echo "$u -> $code"
done
code=$(curl -s -o /dev/null -w '%{http_code}' --path-as-is "localhost:8080/../etc/passwd")
echo "path-traversal -> $code"
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST localhost:8080/api/v1/health)
echo "POST -> $code"
code=$(curl -s -o /dev/null -w '%{http_code}' -I localhost:8080/)
echo "HEAD / -> $code"

echo
echo "=== T3 SSE 并发 3 客户端 5 秒 ==="
for i in 1 2 3; do
  (curl -s -N --max-time 5 localhost:8080/api/v1/stream > /tmp/sse_$i.log 2>&1 &)
done
sleep 2
curl -s localhost:8080/api/v1/health
echo
sleep 4
echo "--- sse 客户端到达帧数 ---"
for i in 1 2 3; do echo "client$i: $(grep -c '^data:' /tmp/sse_$i.log)"; done
sleep 1
echo "--- 断开后 sse_clients ---"
curl -s localhost:8080/api/v1/health
echo
