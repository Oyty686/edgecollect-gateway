# gateway — 树莓派侧网关（开发中）

协议转换与数据服务：串口采集 → 解析/校验 → SQLite 持久化 → Web / MQTT 发布。

## 目录规划

```
gateway/
├── serial_probe.py       已验证：串口抓包与帧解析（当前阶段就靠它验收链路）
├── collector.py          采集主循环（未写）
├── modbus.py             Modbus RTU 主站（未写）
├── storage.py            SQLite WAL 写入（未写）
├── web/                  HTTP REST + SSE + 看板（未写）
└── requirements.txt
```

## 当前可用：serial_probe.py

```bash
sudo apt install -y python3-serial
python3 serial_probe.py --port /dev/serial0 --baud 115200
```

输出示例：

```
[BOOT] bringup-1 sysclk=64MHz
[#0] t=1000ms temp=28.6C adc=1618
[#1] t=2000ms temp=28.7C adc=1607
...
---- 10s 统计: 10 帧, 1.00 帧/秒, 缺口 0 ----
```

反向测试（发一行给 STM32，应看到 `[ECHO]`）：

```bash
python3 serial_probe.py --send hello
```

## 设计约束

- 树莓派 4 的 `/dev/serial0` 默认是 mini UART，必须先 `dtoverlay=disable-bt` 才能用稳定的 PL011（`ttyAMA0`）
- 串口读取放在独立线程，主线程负责数据库与网络，避免阻塞
- SQLite 单写线程 + WAL + 批量事务；不要多线程同时写
