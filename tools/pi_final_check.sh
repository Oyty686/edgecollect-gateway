#!/bin/bash
# 配置化重构收尾回归：健康、设备、热加载、第二设备在线
B=http://localhost:8080/api/v1
echo "=== health ==="
curl -s -m 3 $B/health
echo
echo "=== devices ==="
curl -s -m 3 $B/devices | python3 -c "
import json,sys
d=json.load(sys.stdin)
for x in d:
    st=x.get('status',{})
    vals=','.join(f'{k}={v}' for k,v in st.get('values',{}).items())
    print(f\"{x['id']:10s} {x['name']:12s} online={st.get('online')} rtt={st.get('rtt_ms')}ms points={len(x['points'])} {vals}\")
"
echo "=== sim slave ==="
pgrep -af sim_rtu_slave.py | head -1
echo "=== gateway ==="
pgrep -x gateway
