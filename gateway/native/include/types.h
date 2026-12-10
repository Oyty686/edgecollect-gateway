// 网关核心数据类型：设备/点位配置、采样、设备实时状态、全局配置
#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// 一个数据点：设备上一个可读的测量值（温度、电压、流量……）
struct PointConfig {
  std::string key;              // 点位标识，唯一，同时作为 API 字段与数据库列值，如 "temp"
  std::string label = "";       // 显示名，如 "温度"
  std::string unit = "";        // 單位，如 "°C"
  std::string type = "int16";   // int16 | uint16 | int32 | uint32 | float32
  int func = 3;                 // 3=保持寄存器(0x03) 4=输入寄存器(0x04)
  int addr = 0;                 // 起始寄存器地址（0 起）
  double scale = 1.0;           // 工程值 = 原始值 * scale + offset
  double offset = 0.0;
};

// 一台被采集设备的完整配置
struct DeviceConfig {
  std::string id;               // 唯一标识，如 "stm32-01"
  std::string name;             // 显示名，如 "STM32 主控板"
  std::string driver = "modbus-rtu";  // 协议驱动：modbus-rtu / modbus-tcp
  std::string transport = "serial";   // serial / tcp
  std::string params = "{}";    // 传输参数 JSON：{"port":"/dev/serial0","baud":115200,"slave":1}
  int interval_ms = 1000;
  int timeout_ms = 300;
  int retries = 1;
  bool enabled = true;
  std::vector<PointConfig> points;
};

// 一条采样：某一时刻、某设备、某点位的值
struct Sample {
  int64_t ts = 0;               // UTC 毫秒
  std::string device;
  std::string point;
  double value = 0;
};

// 设备实时状态（内存快照，也会落 device_status 表）
struct DeviceLatest {
  std::string id;
  bool online = false;
  int64_t last_seen = 0;
  int rtt_ms = -1;
  uint32_t frames = 0;
  uint32_t crc_errors = 0;
  uint32_t fail_count = 0;
  std::string last_error;
  std::map<std::string, double> values;  // point -> 工程值
};

// 进程级配置（设备配置在数据库里）
struct Config {
  std::string db_path = "data/gateway.db";
  std::string listen = "0.0.0.0";
  int port = 8080;
  std::string web_root = "web";
  int retention_days = 30;
  int verbose = 0;

  // MQTT 发布（断网时消息落 outbox 表，恢复后补发）
  int mqtt_enabled = 0;
  std::string mqtt_host = "127.0.0.1";
  int mqtt_port = 1883;
  std::string mqtt_client_id = "edgecollect";
  std::string mqtt_topic_prefix = "edge";
  int mqtt_keepalive = 60;
};

// 待发布消息（outbox 表的一行）
struct OutboxMsg {
  int64_t id = 0;        // 0 表示尚未入库
  int64_t ts = 0;
  std::string topic;
  std::string payload;
};

// 固件库中的一条版本记录（网关侧保存的历史镜像，用于检查更新与回滚）
struct FirmwareRelease {
  std::string id;        // "fw-1.03"
  int version = 0;       // 103（显示为 1.03，与设备寄存器 0x0006 的 ×100 对应）
  int64_t size = 0;
  uint32_t crc32 = 0;
  std::string path;      // releases/fw-1.03.bin
  std::string note = "";
  int64_t created_at = 0;
};

inline int64_t now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

inline int64_t mono_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
