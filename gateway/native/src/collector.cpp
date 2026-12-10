#include "collector.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <thread>

#include "json.h"
#include "log.h"
#include "modbus.h"
#include "ota.h"
#include "serial.h"

namespace {

struct Params {
  std::string port;
  int baud = 115200;
  int slave = 1;
};

struct Runtime {
  DeviceConfig cfg;
  Params params;
  int64_t next_due = 0;
  uint32_t fail_count = 0;
  bool online = false;
};

struct Transport {
  Serial serial;
  int baud = 0;
};

int point_width(const std::string& type) {
  if (type == "int32" || type == "uint32" || type == "float32") return 2;
  return 1;
}

bool decode_value(const std::string& type, const uint16_t* regs, double scale, double offset,
                  double* out) {
  if (type == "int16") {
    *out = static_cast<int16_t>(regs[0]) * scale + offset;
  } else if (type == "uint16") {
    *out = static_cast<double>(regs[0]) * scale + offset;
  } else if (type == "int32" || type == "uint32") {
    const uint32_t raw = (static_cast<uint32_t>(regs[0]) << 16) | regs[1];
    *out = (type == "int32" ? static_cast<double>(static_cast<int32_t>(raw))
                            : static_cast<double>(raw)) *
               scale + offset;
  } else if (type == "float32") {
    const uint32_t raw = (static_cast<uint32_t>(regs[0]) << 16) | regs[1];
    float f = 0;
    std::memcpy(&f, &raw, sizeof(f));
    *out = static_cast<double>(f) * scale + offset;
  } else {
    return false;
  }
  return true;
}

bool parse_params(const std::string& text, Params* p, std::string* err) {
  json::Value v;
  std::string e;
  if (!json::parse(text, &v, &e)) {
    *err = "params 不是合法 JSON：" + e;
    return false;
  }
  if (!v.is_object()) {
    *err = "params 必须是 JSON 对象";
    return false;
  }
  p->port = v["port"].as_string();
  p->baud = static_cast<int>(v["baud"].as_int(115200));
  p->slave = static_cast<int>(v["slave"].as_int(1));
  if (p->port.empty()) {
    *err = "params.port 不能为空（如 /dev/serial0）";
    return false;
  }
  if (p->baud != 4800 && p->baud != 9600 && p->baud != 19200 && p->baud != 38400 &&
      p->baud != 57600 && p->baud != 115200) {
    *err = "params.baud 不受支持（4800/9600/19200/38400/57600/115200）";
    return false;
  }
  if (p->slave < 1 || p->slave > 247) {
    *err = "params.slave 需在 1..247";
    return false;
  }
  return true;
}

bool read_device(const Runtime& rt, int fd, std::map<std::string, double>* values, MbResult* res) {
  std::map<int, std::vector<const PointConfig*>> by_func;
  for (const auto& p : rt.cfg.points) by_func[p.func].push_back(&p);

  for (const auto& kv : by_func) {
    int base = INT_MAX;
    int end = 0;
    for (const PointConfig* p : kv.second) {
      base = std::min(base, p->addr);
      end = std::max(end, p->addr + point_width(p->type));
    }
    const int count = end - base;
    if (base < 0 || count <= 0 || count > 125) {
      res->status = MbStatus::kBadFrame;
      return false;
    }
    std::vector<uint16_t> regs(static_cast<size_t>(count), 0);
    *res = mb_read_registers(fd, static_cast<uint8_t>(rt.params.slave),
                             static_cast<uint8_t>(kv.first), static_cast<uint16_t>(base),
                             static_cast<uint16_t>(count), regs.data(), rt.cfg.timeout_ms);
    if (res->status != MbStatus::kOk) return false;
    for (const PointConfig* p : kv.second) {
      double v = 0;
      if (decode_value(p->type, regs.data() + (p->addr - base), p->scale, p->offset, &v)) {
        (*values)[p->key] = v;
      }
    }
  }
  return true;
}

void update_latest(CollectorShared* shared, const std::string& id,
                   const std::function<void(DeviceLatest&)>& fn) {
  std::lock_guard<std::mutex> lock(shared->latest_mu);
  auto it = shared->latest.find(id);
  if (it == shared->latest.end()) {
    DeviceLatest d;
    d.id = id;
    it = shared->latest.emplace(id, std::move(d)).first;
  }
  fn(it->second);
}

void record_fail(CollectorShared* shared, Runtime* rt, const std::string& error) {
  rt->fail_count++;
  rt->online = rt->fail_count < 3;
  update_latest(shared, rt->cfg.id, [&](DeviceLatest& d) {
    d.online = rt->online;
    d.fail_count = rt->fail_count;
    d.last_error = error;
  });
}

void do_poll(CollectorShared* shared, Runtime* rt, std::map<std::string, Transport>* ports) {
  shared->stats.polls++;
  Transport& tr = (*ports)[rt->params.port];
  if (!tr.serial.is_open() || tr.baud != rt->params.baud) {
    tr.serial.close();
    std::string err;
    if (!tr.serial.open(rt->params.port, rt->params.baud, &err)) {
      shared->stats.fail++;
      record_fail(shared, rt, "serial: " + err);
      return;
    }
    tr.baud = rt->params.baud;
    LOGI("串口已打开 %s @%d", rt->params.port.c_str(), rt->params.baud);
  }

  std::map<std::string, double> values;
  MbResult res;
  bool ok = false;
  for (int attempt = 0; attempt <= rt->cfg.retries && !ok; ++attempt) {
    if (attempt > 0) shared->stats.retries++;
    ok = read_device(*rt, tr.serial.fd(), &values, &res);
  }

  if (!ok) {
    shared->stats.fail++;
    if (res.status == MbStatus::kCrcError) shared->stats.crc_errors++;
    // 传输层异常（USB 串口被拔、设备节点消失）说明这条 fd 已经废了：
    // 关掉它，下一轮轮询会自动重新 open，实现串口热插拔自愈。
    if (res.status == MbStatus::kIoError) {
      tr.serial.close();
      tr.baud = 0;
      shared->stats.reconnects++;
      LOGW("串口 %s 异常，已关闭并等待重连", rt->params.port.c_str());
    }
    record_fail(shared, rt, res.status_name());
    if (rt->fail_count == 3) {
      LOGW("设备 %s 离线（连续 %u 次失败，最后错误 %s）", rt->cfg.id.c_str(), rt->fail_count,
           res.status_name());
    }
    return;
  }

  shared->stats.ok++;
  rt->fail_count = 0;
  rt->online = true;
  const int64_t ts = now_ms();
  for (const auto& p : rt->cfg.points) {
    const auto it = values.find(p.key);
    if (it == values.end() || !shared->queue) continue;
    Sample s;
    s.ts = ts;
    s.device = rt->cfg.id;
    s.point = p.key;
    s.value = it->second;
    shared->queue->push_drop_oldest(s);
  }
  update_latest(shared, rt->cfg.id, [&](DeviceLatest& d) {
    d.online = true;
    d.last_seen = ts;
    d.rtt_ms = res.rtt_us / 1000;
    d.frames++;
    d.fail_count = 0;
    d.last_error.clear();
    d.values = values;
  });
}

}  // namespace

// ---------------- 网页 OTA 执行 ----------------

namespace {

bool read_image_file(const std::string& path, std::vector<uint8_t>* out) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  out->clear();
  uint8_t buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out->insert(out->end(), buf, buf + n);
  std::fclose(f);
  return !out->empty();
}

// 返回 true 表示处理了一次任务（调用方应跳过本轮轮询）。
bool run_ota_job(CollectorShared* shared, std::vector<Runtime>* runtimes,
                 std::map<std::string, Transport>* ports) {
  OtaStatus* st = shared->ota;
  if (!st || st->state.load() != kOtaQueued) return false;

  std::string dev;
  std::string path;
  int slave = 0;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    dev = st->device;
    path = st->path;
    slave = st->slave;
  }

  auto fail_job = [&](const std::string& msg) {
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->path.clear();
      st->message = msg;
    }
    st->state.store(kOtaFailed);
    LOGW("OTA 失败（%s）：%s", dev.c_str(), msg.c_str());
  };

  if (dev.empty() || path.empty()) {
    fail_job("升级任务不完整");
    return true;
  }

  const Runtime* target = nullptr;
  for (const auto& rt : *runtimes) {
    if (rt.cfg.id == dev) {
      target = &rt;
      break;
    }
  }
  if (!target) {
    fail_job("设备不存在或已被删除");
    return true;
  }

  std::vector<uint8_t> image;
  if (!read_image_file(path, &image)) {
    fail_job("固件文件无法读取");
    return true;
  }

  Transport& tr = (*ports)[target->params.port];
  if (!tr.serial.is_open() || tr.baud != target->params.baud) {
    tr.serial.close();
    std::string err;
    if (!tr.serial.open(target->params.port, target->params.baud, &err)) {
      fail_job("串口打开失败：" + err);
      return true;
    }
    tr.baud = target->params.baud;
  }

  st->state.store(kOtaFlashing);
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->message = "正在写入固件";
  }
  LOGI("OTA 开始：设备 %s（slave %d，%zu 字节）", dev.c_str(), slave, image.size());
  const int64_t t0 = mono_ms();
  std::string err;
  const bool ok = ota_transfer(tr.serial, slave, image, st, &err);
  const int64_t cost = mono_ms() - t0;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->path.clear();
    st->message = ok ? "升级完成，设备正在重启" : err;
  }
  st->state.store(ok ? kOtaDone : kOtaFailed);
  if (ok) {
    LOGI("OTA 完成：%s，用时 %lld ms", dev.c_str(), static_cast<long long>(cost));
  } else {
    LOGW("OTA 失败：%s：%s", dev.c_str(), err.c_str());
  }

  // 设备马上会重启，给它 1.5 秒再恢复轮询
  for (auto& rt : *runtimes) {
    if (rt.cfg.id == dev) {
      rt.fail_count = 0;
      rt.next_due = mono_ms() + 1500;
    }
  }
  return true;
}

}  // namespace

// ---------------- DeviceStore ----------------

void DeviceStore::reset(std::vector<DeviceConfig> devs) {
  std::lock_guard<std::mutex> lock(mu_);
  devs_ = std::move(devs);
  ++version_;
}

uint64_t DeviceStore::version() const {
  std::lock_guard<std::mutex> lock(mu_);
  return version_;
}

std::vector<DeviceConfig> DeviceStore::snapshot(uint64_t* version) const {
  std::lock_guard<std::mutex> lock(mu_);
  if (version) *version = version_;
  return devs_;
}

bool DeviceStore::upsert(const DeviceConfig& dev, std::string* err) {
  const std::string bad = validate_device(dev);
  if (!bad.empty()) {
    if (err) *err = bad;
    return false;
  }
  std::lock_guard<std::mutex> lock(mu_);
  for (auto& d : devs_) {
    if (d.id == dev.id) {
      d = dev;
      ++version_;
      return true;
    }
  }
  devs_.push_back(dev);
  ++version_;
  return true;
}

bool DeviceStore::remove(const std::string& id, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  for (auto it = devs_.begin(); it != devs_.end(); ++it) {
    if (it->id == id) {
      devs_.erase(it);
      ++version_;
      return true;
    }
  }
  if (err) *err = "设备不存在";
  return false;
}

bool DeviceStore::get(const std::string& id, DeviceConfig* out) const {
  std::lock_guard<std::mutex> lock(mu_);
  for (const auto& d : devs_) {
    if (d.id == id) {
      *out = d;
      return true;
    }
  }
  return false;
}

std::string validate_device(const DeviceConfig& dev) {
  if (dev.id.empty() || dev.id.size() > 64) return "设备 id 不能为空且不超过 64 字符";
  for (char c : dev.id) {
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_' && c != '.') {
      return "设备 id 只能包含字母、数字、-_. ";
    }
  }
  if (dev.name.empty()) return "设备名称不能为空";
  if (dev.driver != "modbus-rtu") return "当前只支持 modbus-rtu 驱动";
  if (dev.transport != "serial") return "当前只支持 serial 传输";
  if (dev.interval_ms < 100 || dev.interval_ms > 3600000) return "interval_ms 需在 100..3600000";
  if (dev.timeout_ms < 20 || dev.timeout_ms > 5000) return "timeout_ms 需在 20..5000";
  if (dev.retries < 0 || dev.retries > 5) return "retries 需在 0..5";
  Params p;
  std::string err;
  if (!parse_params(dev.params, &p, &err)) return err;
  if (dev.points.empty()) return "至少配置一个点位";
  std::vector<std::string> keys;
  for (const auto& pt : dev.points) {
    if (pt.key.empty() || pt.key.size() > 32) return "点位 key 不能为空且不超过 32 字符";
    for (char c : pt.key) {
      if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
        return "点位 key 只能包含字母、数字、下划线：" + pt.key;
      }
    }
    if (std::find(keys.begin(), keys.end(), pt.key) != keys.end()) {
      return "点位 key 重复：" + pt.key;
    }
    keys.push_back(pt.key);
    if (pt.type != "int16" && pt.type != "uint16" && pt.type != "int32" &&
        pt.type != "uint32" && pt.type != "float32") {
      return "点位 " + pt.key + " 的类型不受支持：" + pt.type;
    }
    if (pt.func != 3 && pt.func != 4) return "点位 " + pt.key + " 的 func 只能是 3 或 4";
    if (pt.addr < 0 || pt.addr > 65535) return "点位 " + pt.key + " 的地址超出范围";
    if (pt.scale == 0) return "点位 " + pt.key + " 的 scale 不能为 0";
  }
  return "";
}

// ---------------- 采集主循环 ----------------

void collector_run(CollectorShared* shared) {
  std::vector<Runtime> runtimes;
  std::map<std::string, Transport> ports;
  uint64_t last_version = 0;

  while (!shared->stop->load()) {
    uint64_t version = 0;
    std::vector<DeviceConfig> devs = shared->store.snapshot(&version);
    if (version != last_version) {
      runtimes.clear();
      for (auto& d : devs) {
        Runtime rt;
        rt.cfg = d;
        std::string err;
        if (!parse_params(d.params, &rt.params, &err)) {
          LOGW("设备 %s 参数非法，跳过：%s", d.id.c_str(), err.c_str());
          continue;
        }
        runtimes.push_back(std::move(rt));
      }
      last_version = version;
      shared->stats.reloads++;
      LOGI("设备配置已加载：%zu 台（版本 %llu）", runtimes.size(),
           static_cast<unsigned long long>(version));
    }

    // 网页 OTA：独占串口完成一次升级，本次循环不再轮询
    if (run_ota_job(shared, &runtimes, &ports)) continue;

    const int64_t now = mono_ms();
    bool worked = false;
    for (auto& rt : runtimes) {
      if (!rt.cfg.enabled) continue;
      if (rt.next_due > now) continue;
      rt.next_due = now + std::max(100, rt.cfg.interval_ms);
      do_poll(shared, &rt, &ports);
      worked = true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(worked ? 2 : 10));
  }
}
