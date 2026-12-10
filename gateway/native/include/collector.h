// 采集器：按设备配置轮询 Modbus RTU，把点位值写入队列并更新实时快照。
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "queue.h"
#include "types.h"

struct CollectorStats {
  std::atomic<uint64_t> polls{0};
  std::atomic<uint64_t> ok{0};
  std::atomic<uint64_t> fail{0};
  std::atomic<uint64_t> retries{0};
  std::atomic<uint64_t> crc_errors{0};
  std::atomic<uint64_t> reloads{0};
  std::atomic<uint64_t> reconnects{0};  // 传输层异常后关闭串口、等待重开的次数
};

// 设备配置的线程安全内存副本：HTTP 写入后 bump 版本，采集线程自动重载。
class DeviceStore {
 public:
  void reset(std::vector<DeviceConfig> devs);
  uint64_t version() const;
  std::vector<DeviceConfig> snapshot(uint64_t* version) const;
  bool upsert(const DeviceConfig& dev, std::string* err);
  bool remove(const std::string& id, std::string* err);
  bool get(const std::string& id, DeviceConfig* out) const;

 private:
  mutable std::mutex mu_;
  std::vector<DeviceConfig> devs_;
  uint64_t version_ = 1;
};

// 返回空串表示配置合法；否则返回人话错误信息（REST 直接回给前端）。
std::string validate_device(const DeviceConfig& dev);

struct OtaStatus;

struct CollectorShared {
  DeviceStore store;
  mutable std::mutex latest_mu;
  std::map<std::string, DeviceLatest> latest;  // device id -> 实时状态
  BoundedQueue<Sample>* queue = nullptr;       // 指向 main 里的有界队列
  CollectorStats stats;
  std::atomic<bool>* stop = nullptr;

  // MQTT 发布状态（mqtt 线程更新，health 读取）
  std::atomic<bool> mqtt_connected{false};
  std::atomic<uint64_t> mqtt_published{0};
  std::atomic<uint64_t> mqtt_reconnects{0};

  // 网页 OTA：HTTP 线程投递任务，采集线程独占串口执行
  OtaStatus* ota = nullptr;
};

// 采集主循环，运行在独立线程，直到 *stop 为 true。
void collector_run(CollectorShared* shared);
