# OTA 固件升级设计

> 目标：在只有 64KB Flash、没有外部存储的 STM32F103C8T6 上，实现「网关经 Modbus RTU 下发固件 → 设备自校验 → 重启进 bootloader 安装」的可靠升级。

## 1. 约束

| 约束 | 数值 | 影响 |
|---|---|---|
| Flash | 64KB，1KB/页 | 放不下「三份镜像」，没有版本回滚 |
| RAM | 20KB | 放不下整包固件，必须流式写入 |
| 现场总线 | Modbus RTU 115200 | 单帧 ≤256 字节，需要分块 + 确认 |
| 供电 | 5V USB | 升级过程可能断电，必须可恢复 |

## 2. Flash 布局

| 区域 | 地址 | 大小 | 内容 |
|---|---|---|---|
| Bootloader | `0x08000000` | 8KB | 校验、拷贝、跳转 |
| Slot A | `0x08002000` | 24KB | **应用镜像（唯一运行位置）** |
| Slot B | `0x08008000` | 24KB | 升级暂存区 |
| Meta | `0x0800E000` | 1KB | `{magic, pending, size, crc, crc_meta}` |
| 保留 | `0x0800E400` | 7KB | 未使用 |

应用链接在 `0x08002000`（`stm32f103c8_app.ld`），启动时第一件事是 `SCB->VTOR = 0x08002000`。

## 3. 为什么是「拷贝」而不是「直接跳 Slot B」

应用是位置相关的（绝对地址、向量表偏移）。如果让它从 Slot B 运行，就需要两套链接地址或位置无关代码（PIC），复杂且容易出错。

因此：**应用永远只从 Slot A 运行**。新固件先写进 Slot B，重启后由 bootloader 在 0x08000000（不参与擦写）把 B 拷贝到 A，再跳转。bootloader 只有 1KB 左右，完全在 8KB 预算内。

## 4. 升级时序

```
网关                          设备（app）                      bootloader
 |  FC41 BEGIN(size,crc)  --> 擦除 Slot B
 |  <-- status=0
 |  FC42 DATA(off,chunk)  --> 写 Slot B                       |
 |  <-- status=0, acked(off+len)
 |  ... 重复 ...
 |  FC43 FINISH           --> 校验 CRC32 + size
 |                             写 Meta{pending=1,size,crc}
 |  <-- status=0
 |                              300ms 后 NVIC_SystemReset()
 |                                              --> 读 Meta
 |                                                  校验 Slot B
 |                                                  擦 Slot A
 |                                                  拷贝 B -> A
 |                                                  校验 A 的 CRC
 |                                                  清 pending
 |                                                  --> 跳 Slot A
 |  FC03 读 0x0006 版本    <-- 1.01（新版本）
```

实测：2724 字节镜像传输 **1.08 秒**（约 2.5 KB/s），从 FINISH 到新版本可读约 **3 秒**。

## 5. Modbus 协议（厂商自定义功能码 0x41–0x45）

| 功能码 | 请求负载 | 响应 | 说明 |
|---|---|---|---|
| `0x41` BEGIN | size(4, BE) + crc32(4, BE) | status(1) | 擦除 Slot B，约 0.5–1s |
| `0x42` DATA | offset(4, BE) + data(偶数长度) | status(1) + acked(4) | 写入并回显已确认偏移 |
| `0x43` FINISH | 无 | status(1) | 校验并置 pending，随后重启 |
| `0x44` ABORT | 无 | status(1) | 放弃本次升级 |
| `0x45` INFO | 无 | 版本(2) + 槽大小(4) | 查询能力 |

状态码：`0` 成功、`1` 状态错误、`2` 偏移/长度非法、`3` 越界、`4` Flash 操作失败。

## 6. 可靠性分析

| 故障 | 结果 | 恢复方式 |
|---|---|---|
| 传输中途断电 | Meta 未写，Slot A 完好 | 重新升级即可 |
| 传输中途单帧 CRC 错 | 主机收不到确认，自行重试 | — |
| 数据写坏但 CRC 对不上 | FINISH 返回 `3`，拒绝安装 | 重新升级 |
| 拷贝中断电 | Meta.pending 仍为 1，Slot B 完好 | **下次上电自动重新拷贝**（拷贝是幂等的：先整槽擦除再写） |
| bootloader 自身损坏 | 无法启动 | ST-Link 重刷（唯一需要物理接触的场景） |

**没有版本回滚**：64KB 放不下「运行中 + 新版本 + 上一版本」三份镜像。拷贝到 Slot A 之后就回不到旧版本了。若以后外挂 W25Q64（3–6 元），可以改成「双镜像 + 启动确认 + 回滚」，那才是真正的 A/B 升级。

## 7. 使用方法

首次部署（需要一次 ST-Link，之后就不用了）：

```powershell
cd firmware\modbus;   python -m platformio run -t upload   # 先烧 Slot A 的应用
cd ..\bootloader;     python -m platformio run -t upload   # 再烧 bootloader
```

> 顺序不能反：bootloader 覆盖 `0x08000000`，如果先烧 bootloader 而 Slot A 还是空的，设备会停在错误闪烁。

之后每次升级 —— **方式 A：网页（推荐，不用登录树莓派）**

1. 改 `firmware/modbus/src/main.c` 的 `FW_VERSION` 并编译：`cd firmware\modbus; python -m platformio run`
2. 浏览器打开 `http://192.168.1.100:8080/`，在目标设备卡片右上角点「升级」，选 `.pio/build/bluepill/firmware.bin`
3. 右下角进度条走完约 2 秒，设备自动重启，卡片上的「固件版本」变成新版本

网页路径的内部流程：`POST /api/v1/devices/{id}/ota`（原始二进制）→ 落盘 `data/ota-<id>.bin` → 置 `queued` → 采集线程下一轮取任务、独占该串口跑 FC41/42/43 → 置 `done/failed`；前端每 250ms 轮询 `GET /api/v1/ota` 画进度。**升级期间该串口上的其他设备暂停轮询 1–2 秒**，其余串口不受影响。

**方式 B：命令行**（网关可以继续跑，`ota.sh` 会自己停/起服务）：

```powershell
# 1. 上传 bin
python tools/pi_put.py firmware\modbus\.pio\build\bluepill\firmware.bin /home/pi/fw.bin

# 2. 在树莓派上升级（自动暂停/恢复网关）
python tools/pi_exec.py 192.168.1.100 --sudo "bash /home/pi/ota.sh /home/pi/fw.bin"
```

`ota.sh` 的流程：`systemctl stop edge-gateway` → 推送 → `systemctl start edge-gateway`。升级期间采集暂停约 10 秒，历史数据不受影响。

## 8. 已知局限

- 无回滚、无签名（局域网内可信环境足够，公网部署需要加 ECDSA 验签）
- 升级时必须停网关（总线是单主站模型）
- bootloader 不做 UART 救砖，砖了只能 ST-Link
- 暂存区 24KB 上限，当前应用 2.7KB，余量很大
