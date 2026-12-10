# bringup — STM32 链路验证固件

目标：在写 Modbus 之前，先证明 STM32 ↔ 树莓派的物理链路、波特率、共地都没问题。

## 构建 / 烧录

```powershell
cd C:\dev\edgecollect-gateway\firmware\bringup
python -m platformio run              # 只编译
python -m platformio run -t upload    # 编译 + 烧录（ST-Link SWD）
python -m platformio device monitor   # 可选：用 USB-TTL 看串口输出
```

板卡：`bluepill_f103c8`（STM32F103C8T6，64KB Flash / 20KB RAM）
烧录协议：`stlink`（OpenOCD）

## 固件行为

时钟：HSI/2 × 16 = **64 MHz**（不依赖外部晶振，克隆板也能跑）

上电输出一行：

```
BOOT,bringup-1,sysclk=64MHz
```

之后每 1000 ms 输出一帧：

```
DATA,<序号>,<运行毫秒>,<温度×10>,<ADC原始值>
DATA,0,1000,286,1618
```

- `286` = 28.6 °C（内部温度传感器，V25=1.43V，斜率 4.3mV/°C，VDDA 按 3.3V 计算）
- `1618` = ADC1 通道 16 的原始值，用于观察噪声与精度

收到任意字节时按行回显（验证 Pi → STM32 方向）：

```
ECHO,hello
```

板载 LED（PC13）随每帧翻转，约 1 Hz 闪烁。

## 引脚

| 功能 | 引脚 | 说明 |
|---|---|---|
| USART1_TX | PA9 | 接 Pi Pin 10 (GPIO15/RXD) |
| USART1_RX | PA10 | 接 Pi Pin 8 (GPIO14/TXD) |
| 心跳 LED | PC13 | 板载 LED，低电平点亮 |

## 已知边界

- 这是**联调垫片**，不是最终固件。没有帧头/CRC/应答，不适合正式运行。
- 下一版：Modbus RTU 从站（保持寄存器：温度、电压、状态、版本号），带 CRC16 与 3.5 字符静默判帧。
