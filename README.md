# EdgeCollect 边缘采集网关

> 开源仓库：https://github.com/Oyty686/edgecollect-gateway ｜ 项目文档：[docs/项目文档.md](docs/项目文档.md) ｜ License: MIT

STM32 现场节点 + 树莓派 4 网关的工业数据采集系统。
STM32 以 **Modbus RTU 从站**暴露寄存器，树莓派做**主站轮询 → 协议转换 → 本地存储 → Web 发布**。

```
┌──────────────┐   Modbus RTU    ┌────────────────────────────────────┐
│ STM32F103C8T6│  115200 8N1     │ 树莓派 4B（C++17 单进程三线程）      │
│ 从站 0x01    │ ──────────────▶ │ collector ──▶ 有界队列 ──▶ writer    │
│ 温度/ADC/状态│   3 根杜邦线     │                              │       │
└──────────────┘                 │                         SQLite(WAL)│
                                 │                              │       │
                                 │ main: epoll HTTP + SSE ◀─────┘       │
                                 └───────────────┬────────────────────┘
                                                 │ HTTP / SSE
                                           浏览器 / curl / 脚本
```

## 目录结构

```
edge-gateway/
├── firmware/                     STM32 侧（PlatformIO + CMSIS 裸机）
│   ├── modbus/                   ★ 当前在用：Modbus RTU 从站 + OTA 接收（Slot A）
│   │   ├── stm32f103c8_app.ld    应用链接脚本（0x08002000）
│   │   └── releases/             已发布固件快照（fw-1.01.bin）
│   ├── bootloader/               ★ OTA bootloader（0x08000000，8KB 预算）
│   ├── bringup/                  链路验证固件（ASCII 心跳 + 内部温度）
│   ├── beacon/                   最小串口心跳（接线排障用，384 字节）
│   └── cubeide-legacy/           早期 CubeMX 模板（未纳入开源仓库）
├── gateway/
│   ├── native/                   ★ C++17 网关服务
│   │   ├── src/                  main / collector / db / http / modbus / serial / config / log / json
│   │   ├── include/
│   │   ├── etc/gateway.conf      进程级配置（设备配置在 SQLite 里）
│   │   ├── testdata/             设备 JSON 样例（sim02.json）
│   │   ├── deploy/               systemd unit
│   │   └── web/                  index.html / app.js / style.css（看板 + 设备管理）
│   └── serial_probe.py           Python 串口探针（诊断用）
├── tools/                        Python 运维脚本 + 树莓派测试脚本
├── docs/                         设计与测试文档、项目文档、截图
├── LICENSE                       MIT
└── README.md
```

> 早期 CubeMX 模板（约 11 万行 HAL）未纳入开源仓库，避免无关代码干扰。

## 项目文档

完整的架构、HTTP API、数据模型、OTA 协议、可靠性设计与测试结果见
**[docs/项目文档.md](docs/项目文档.md)**。

## 硬件

| 部件 | 型号 | 作用 |
|---|---|---|
| 现场节点 | STM32F103C8T6 最小系统板（64KB Flash / 20KB RAM） | 采集、Modbus 从站 |
| 网关 | 树莓派 4B（4GB，系统盘为 U 盘，无 SD 卡） | 主站轮询、存储、Web |
| 调试器 | ST-Link V2（SWD） | 烧录与调试 |
| 连线 | 3 根杜邦线（3.3V TTL UART） | STM32 ↔ 树莓派 |

## 接线（ST-Link 烧录用 SWD，与 UART 无关）

| STM32 | 树莓派 4 40Pin | 说明 |
|---|---|---|
| PA9  (USART1_TX) | Pin 10 (GPIO15/RXD) | 交叉连接 |
| PA10 (USART1_RX) | Pin 8  (GPIO14/TXD) | 交叉连接 |
| GND | Pin 6 (GND) | **必须共地** |

串口参数：**115200 8N1**。树莓派侧需要 `enable_uart=1` + `dtoverlay=disable-bt`（Pi 4 默认 serial0 是 mini UART）。

## STM32 固件

```powershell
cd firmware\modbus
python -m platformio run -t upload     # 已配置为经 tools/flash.py 写入 0x08002000
```

> ⚠️ 应用工程的 ELF 从 `0x08000000` 起算，PlatformIO 默认 ST-Link 上传会**覆盖 bootloader**。
> 因此 `platformio.ini` 改成了 `upload_protocol = custom`，走 `tools/flash.py` 显式写 `0x08002000`。
> 不要改回 `upload_protocol = stlink`。

救砖 / 首次部署（bootloader + 应用一起写，显式地址）：

```powershell
cd firmware\modbus
python tools\flash.py --part both      # boot → 0x08000000，app → 0x08002000
```

寄存器映射（保持寄存器，功能码 0x03）：

| 地址 | 含义 |
|---|---|
| 0x0000 | 温度 ×10（int16，单位 0.1°C，-40.0 ~ 80.0） |
| 0x0001 | ADC 原始值（内部温度传感器，12bit） |
| 0x0002 / 0x0003 | 运行秒数 高 / 低 16 位（大端字序） |
| 0x0004 | 已处理帧数 |
| 0x0005 | CRC 错误数 |
| 0x0006 | 固件版本 ×100（当前 1.02 → 102） |
| 0x0007 | 从站地址（当前 1） |

### OTA 升级（bootloader + 内部双槽）

64KB Flash 被切成：bootloader 8KB + **Slot A**（运行，24KB）+ **Slot B**（暂存，24KB）+ Meta 1KB。
新固件经 Modbus 自定义功能码 `0x41/0x42/0x43` 流式写入 Slot B，校验 CRC32 后写元数据并重启；
bootloader 把 B 拷贝到 A（断电可重入），再跳转执行。

- 完整设计：[docs/OTA设计.md](docs/OTA设计.md)
- 实测：2724 字节镜像 **1.08 秒**传输完成，3 秒后新版本可读
- 无版本回滚（64KB 放不下三份镜像），但断电、坏包、中断都不会变砖

首次部署需要 ST-Link 烧两次（先应用、后 bootloader），之后升级全部走网页或串口。

> 救砖/首次部署一条命令：`python tools\flash.py --part both`（见上方「STM32 固件」）。
> 曾经的坑：应用工程 `pio run -t upload` 会把 ELF 从 0x08000000 写入、冲掉 bootloader，现已改为自定义上传。

### 网页 OTA（推荐）

设备卡片右上角点「升级」→ 选 `.bin` → 网页右下角显示进度 → 约 2 秒后设备自动重启、版本号更新。

- 上传接口：`POST /api/v1/devices/{id}/ota`，body 为原始固件二进制（≤24KB）
- 进度接口：`GET /api/v1/ota` → `{state: queued|flashing|done|failed, done, total, message}`
- 执行者是采集线程：升级期间独占该串口，其他设备暂停轮询约 1–2 秒；升级完成后自动恢复
- 同一时间只允许一个升级任务（并发返回 409）

### 检查更新与版本回滚（固件库）

网关把每个固件版本存在 `releases/fw-<版本>.bin`，并记录到 `firmware_release` 表；设备卡片右上角「检查更新」一键对比设备上报版本与库中最新版本，可升级时卡片出现黄色「可升级 1.03」按钮，点一下即升级。

- 列表：`GET /api/v1/firmware` → `{releases:[{id,version_text,size,crc32,note,created_at}],latest_version,latest_id}`
- 入库：`POST /api/v1/firmware?version=103&note=说明`，body 为 `.bin`（`103` 表示 `1.03`，与设备寄存器 0x0006 的 ×100 对齐）
- 检查：`GET /api/v1/devices/{id}/firmware-check` → `{current_version,current_text,latest_version,latest_text,up_to_date,release_id,message}`
- 推送/回滚：`POST /api/v1/devices/{id}/ota?release=fw-1.02`（空 body），走同一套 OTA 流程

**回滚原理**：设备只有 A/B 两个槽，本身不保留旧镜像；回滚 = 从网关固件库把旧版本再烧一遍（约 2 秒），效果等价。所以「入库」是回滚的前提——每次发版都建议入库一次。

```powershell
curl.exe -X POST "http://192.168.1.100:8080/api/v1/firmware?version=103&note=fix-uptime" `
  --data-binary "@firmware/modbus/releases/fw-1.03.bin"
curl.exe -X POST "http://192.168.1.100:8080/api/v1/devices/stm32-01/ota?release=fw-1.02"
```

命令行同样可用（不经过网页）：

```powershell
python tools/pi_exec.py 192.168.1.100 --sudo "bash /home/pi/ota.sh /home/pi/fw.bin"
```

## 网关服务（C++17，树莓派上原生编译）

```bash
cd gateway/native
make
./gateway -c etc/gateway.conf
```

`etc/gateway.conf` 只放**进程级**参数：

```ini
db = data/gateway.db
listen = 0.0.0.0:8080
web_root = web
retention_days = 30
verbose = 0
```

### 设备配置：数据库 + 网页（核心设计）

设备与点位**不写在代码里，也不写死在配置文件里**，而是存在 SQLite 的 `device` / `point` 两张表里，
网页通过 REST 增删改，写库后内存中的 `DeviceStore` 版本号 +1，采集线程下一轮自动热重建 —— **不用改代码、不用重启进程**。

```bash
# 新增一台设备（只提交 JSON，C++ 一行不动）
curl -X POST http://<pi>:8080/api/v1/devices \
  -H 'Content-Type: application/json' \
  --data-binary @gateway/native/testdata/sim02.json
```

设备模型：

| 字段 | 说明 |
|---|---|
| `id` / `name` | 设备 ID（唯一）/ 显示名 |
| `driver` / `transport` | 目前 `modbus-rtu` + `serial` |
| `params` | `{"port":"/dev/serial0","baud":115200,"slave":1}`，**每台设备可挂在不同的串口** |
| `interval_ms` / `timeout_ms` / `retries` | 轮询周期、单次超时、超时重试 |
| `points[]` | 点表：`key/label/unit/type/func/addr/scale/offset` |

点位类型支持 `int16/uint16/int32/uint32/float32`；多寄存器值按 Modbus 大端字序（高字在前），
同一功能码的连续点位会合并成一次读，减少总线往返。

网页打开 `http://<pi>:8080/` 即可：设备卡片（实时值/在线状态/RTT）、实时曲线、设备管理表格与新增表单。


### HTTP API

| 接口 | 说明 |
|---|---|
| `GET /`、`/app.js`、`/style.css` | 实时页面（设备卡片 + 曲线 + 设备管理） |
| `GET /api/v1/health` | 运行统计：轮询/成功/失败/重试/CRC/丢弃/DB 行数/SSE 连接数/MQTT 连接与待发消息数 |
| `GET /api/v1/devices` | 设备列表（含配置、点位、最新值、在线状态） |
| `POST /api/v1/devices` | 新增设备（JSON），热加载 |
| `PUT /api/v1/devices/{id}` | 修改设备 |
| `DELETE /api/v1/devices/{id}` | 删除设备 |
| `GET /api/v1/latest` | 所有设备最新值快照 |
| `GET /api/v1/series?device=&point=&from=&to=&limit=` | 单点历史序列 |
| `GET /api/v1/stream` | SSE，每秒推送一帧全量快照 |
| `POST /api/v1/devices/{id}/ota` | 上传原始固件二进制（≤24KB），排队远程升级；带 `?release=` 则从固件库推送 |
| `GET /api/v1/ota` | 升级进度：`state/done/total/message` |
| `GET /api/v1/firmware` | 固件库列表与最新版本 |
| `POST /api/v1/firmware?version=&note=` | 固件入库（body 为 `.bin`） |
| `GET /api/v1/devices/{id}/firmware-check` | 版本检查：当前/最新/是否需升级 |


### 线程模型

| 线程 | 职责 |
|---|---|
| main | epoll 事件循环（监听 + timerfd + SSE 广播 + 静态文件） |
| collector | 轮询从站、超时重试、离线判定、投递有界队列 |
| writer | 批量事务写 SQLite（单写者）、同步 outbox、每 5s 同步 device_status、每小时清理过期样本 |
| mqtt | 消费 outbox、QoS1 发布、断线重连与补发（`mqtt=0` 时不创建） |

可靠性设计：断线自动重连、队列满丢最旧并计数、`SIGTERM` 排空队列后 checkpoint、`kill -9` 后 WAL 自动恢复。

### MQTT 发布与断网补传

网关内置一个极简 MQTT 3.1.1 客户端（`src/mqtt.cpp`，无第三方依赖，QoS1），
把每个采样点发布到 `edge/<设备ID>/<点位>`：

```json
{"ts":1796349336985,"device":"stm32-01","point":"temp","value":29.4}
```

可靠性走 **outbox（发件箱）**：采样和待发消息在同一个数据库里，先落库再发布，
收到 PUBACK 才从 `outbox` 删除。broker 掉线时消息只增不减，恢复后按 id 顺序补发，
`/api/v1/health` 里能看到 `outbox_pending`。

```bash
# 在自己电脑上订阅（树莓派 broker 默认监听 1883）
mosquitto_sub -h 192.168.1.100 -t 'edge/#' -v
```

配置（`etc/gateway.conf`）：

```ini
mqtt = 1
mqtt_host = 127.0.0.1     # 生产环境改成真实 broker 地址
mqtt_port = 1883
mqtt_client_id = edgecollect-gw
mqtt_topic_prefix = edge
mqtt_keepalive = 60
```

语义说明：QoS1 是 **at-least-once**，进程在「PUBACK 之后、删 outbox 之前」崩溃时，
重启后会重复发布少量消息（消费者按 `ts+device+point` 去重即可）。这是有意的取舍，
比丢数据好。

## 测试

`docs/测试报告.md` 记录了四个阶段共 **22 项**测试：

- M1–M4 阶段（T1–T7）：从站离线注入、HTTP 边界、SSE 并发、`kill -9`、SIGTERM、60s、5 分钟 soak
- 配置化重构（T8–T10）：网页 CRUD、热加载（不重启进程）、第二台虚拟设备零代码接入
- 运维能力（T11–T13）：systemd 崩溃拉起、串口热插拔自愈、配置导出/导入
- 消息链路与整机（T14–T16）：MQTT 发布、断网补传（outbox）、重启自启与自动重连
- OTA（T17–T20）：命令行升级、中断回滚安全、**网页上传升级**、网页 OTA 错误路径（404/超限/空文件）
- 固件库（T21–T22）：版本检查、按 release 回退旧版本

`tools/pi_test.sh`、`tools/pi_test2.sh`、`tools/pi_soak.sh` 可一键复跑。

![实时页面与网页配置](docs/shots/web-config.png)

![网页新增设备](docs/shots/web-editor.png)

![MQTT 已连接、待发 0](docs/shots/web-mqtt.png)

![网页 OTA：每张设备卡右上角「升级」](docs/shots/web-ota-upload.png)

## 部署（systemd）

服务已安装并启用（`/etc/systemd/system/edge-gateway.service`），开机自启、崩溃自动拉起：

```bash
sudo systemctl status edge-gateway      # 状态
sudo systemctl restart edge-gateway     # 改完代码 make 后重启
journalctl -u edge-gateway -f           # 看日志
sudo systemctl disable --now edge-gateway   # 临时关掉（调试时手动跑）
```

服务以 `pi` 用户运行，`Restart=always`、`RestartSec=2`，崩溃 2 秒后自动拉起（WAL 保证数据不丢）。

**注意**：虚拟从站（socat + `sim_rtu_slave.py`）不在服务里，树莓派重启后需要手动
`bash /home/pi/start_sim.sh` 才能让 `sim-02` 重新上线；真机 `stm32-01` 不受影响。

## 运维脚本（Windows → 树莓派）

| 脚本 | 用途 |
|---|---|
| `tools/pi_put.py` | 上传文件/目录到树莓派 |
| `tools/pi_exec.py` | 远程执行命令 |
| `tools/pi_check.py` | 系统体检（型号/网络/串口/服务） |
| `tools/pi_setup.py` | 一键装依赖、连 WiFi、上传探针 |
| `tools/modbus_poll.py` | Modbus 从站验证（Python 参考实现） |
| `tools/uart_watch.py` | 带时间戳的串口抓包 |
| `tools/raw_dump.py` | 原始字节 dump（链路排障） |
| `tools/pi_test.sh` | 从站离线注入 + HTTP 边界 + SSE 并发 |
| `tools/pi_test2.sh` | kill -9 崩溃恢复 + SIGTERM 优雅退出 |
| `tools/pi_soak.sh` | 5 分钟稳定性 soak |
| `tools/api_test.sh` | 配置化 REST 回归（CRUD + 校验 + 恢复） |
| `tools/sim_rtu_slave.py` | Python Modbus RTU 虚拟从站（slave 2） |
| `tools/pi_start_sim.sh` | socat 虚拟串口对 + 起模拟从站 |
| `tools/pi_clean.py` | 清理测试期异常样本 |
| `tools/pi_restart.sh` | 编译并重启网关 |
| `tools/pi_config_test.py` | 配置导出/导入往返 + 校验回归 |
| `tools/pi_dev_state.py` | 打印设备在线状态与 health |
| `tools/pi_health.py` | 打印 health 关键字段（MQTT/outbox/轮询计数） |
| `tools/ota_push.py` | Modbus RTU 推送固件到 STM32（OTA 主机） |
| `tools/ota.sh` | 树莓派上执行升级：暂停网关 → 推送 → 恢复 |
| `firmware/modbus/tools/flash.py` | ST-Link 显式地址烧录（`--part app/boot/both`），也是 `pio run -t upload` 的实际执行者 |

## 当前进度

- [x] 树莓派 4 + U 盘系统写入、SSH / WiFi / 串口启用
- [x] STM32 工具链（PlatformIO + ST-Link）
- [x] UART 双向链路验证（含回环与单线排障）
- [x] STM32 Modbus RTU 从站固件（温度/ADC/uptime/版本，大端 uptime，复位门控）
- [x] 网关 **M1**：串口 + Modbus 主站 + 每秒采集
- [x] 网关 **M2**：SQLite WAL 落库 + 有界队列 + 采集线程 + 保留策略
- [x] 网关 **M3**：epoll HTTP REST
- [x] 网关 **M4**：SSE 实时推送 + 网页曲线
- [x] **配置化**：设备/点位存 SQLite，网页增删改，热加载，每设备独立串口
- [x] 第二台设备（虚拟从站）零代码接入验证
- [x] 配置导出 / 导入（整表替换，历史采样保留）
- [x] 串口热插拔自愈（传输层异常关闭 fd，下一轮自动重开）
- [x] systemd 开机自启 + 崩溃自动拉起（`kill -9` 4 秒内恢复）
- [x] **MQTT 发布 + 断网补传**（outbox 表，QoS1，自研 3.1.1 客户端，零依赖）
- [x] **OTA 升级**（bootloader + Slot A/B 双槽、CRC32、断电可重入，无回滚）
- [x] **网页 OTA**：设备卡片上传固件 → 采集线程独占串口写入 → 进度条 → 自动重启换版
- [ ] 24 小时长稳 / 真实传感器接入

## 开源协议

本项目采用 [MIT License](LICENSE)。

## 链接

- GitHub：https://github.com/Oyty686/edgecollect-gateway
- 项目文档：[docs/项目文档.md](docs/项目文档.md)
- OTA 设计：[docs/OTA设计.md](docs/OTA设计.md)
- 测试报告：[docs/测试报告.md](docs/测试报告.md)
