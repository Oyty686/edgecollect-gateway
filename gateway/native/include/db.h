// SQLite 持久层：设备/点位配置、采样写入、状态与查询。
// 每个线程持有独立 Database 实例（独立连接），避免共享连接的锁竞争。
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "types.h"

struct sqlite3;

class Database {
 public:
  Database() = default;
  ~Database();
  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;

  bool open(const std::string& path, std::string* err);
  bool init_schema(std::string* err);
  void close();

  // ---- 配置（设备 / 点位）----
  bool load_devices(std::vector<DeviceConfig>* out, std::string* err);
  bool upsert_device(const DeviceConfig& dev, std::string* err);
  bool delete_device(const std::string& id, std::string* err);
  // 配置导入：整表替换（事务内完成，采样数据不受影响）
  bool replace_devices(const std::vector<DeviceConfig>& devs, std::string* err);
  int64_t device_count(std::string* err);

  // ---- 采样 ----
  bool insert_batch(const std::vector<Sample>& batch, std::string* err);
  bool update_device_status(const DeviceLatest& st, std::string* err);
  bool query_series(const std::string& device, const std::string& point, int64_t from,
                    int64_t to, int limit, std::vector<Sample>* out, std::string* err);
  bool latest_values(std::vector<DeviceLatest>* out, std::string* err);
  int64_t count_samples(std::string* err);
  int64_t max_ts(std::string* err);
  int64_t prune_before(int64_t ts, std::string* err);
  bool checkpoint(std::string* err);
  bool integrity_check(std::string* result, std::string* err);
  int64_t db_bytes() const;

  // ---- MQTT outbox（断网补传）----
  bool outbox_push(const std::vector<OutboxMsg>& msgs, std::string* err);
  bool outbox_pop(int limit, std::vector<OutboxMsg>* out, std::string* err);
  bool outbox_delete(const std::vector<int64_t>& ids, std::string* err);
  int64_t outbox_count(std::string* err);

  // ---- 固件库（版本回溯 / 检查更新）----
  bool firmware_save(const FirmwareRelease& rel, std::string* err);
  bool firmware_list(std::vector<FirmwareRelease>* out, std::string* err);
  bool firmware_get(const std::string& id, FirmwareRelease* out, std::string* err);

  sqlite3* handle() { return db_; }

 private:
  bool upsert_locked(const DeviceConfig& dev, std::string* err);

  sqlite3* db_ = nullptr;
  std::string path_;
  std::mutex mu_;
};
