#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "collector.h"
#include "config.h"
#include "db.h"
#include "http.h"
#include "log.h"
#include "mqtt.h"
#include "ota.h"
#include "queue.h"
#include "types.h"

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int) { g_stop.store(true); }

void usage(const char* argv0) {
  std::fprintf(stderr,
               "用法: %s [-c 配置文件] [-v]\n"
               "  -c 配置文件  默认 etc/gateway.conf\n"
               "  -v           输出 debug 日志\n",
               argv0);
}

// 把一批采样转成 MQTT 待发消息（写进 outbox，由 mqtt 线程异步发布）
std::vector<OutboxMsg> make_outbox(const Config& cfg, const std::vector<Sample>& batch) {
  std::vector<OutboxMsg> out;
  out.reserve(batch.size());
  char buf[320];
  for (const auto& s : batch) {
    OutboxMsg m;
    m.ts = s.ts;
    m.topic = cfg.mqtt_topic_prefix + "/" + s.device + "/" + s.point;
    std::snprintf(buf, sizeof(buf),
                  "{\"ts\":%lld,\"device\":\"%s\",\"point\":\"%s\",\"value\":%.6g}",
                  static_cast<long long>(s.ts), s.device.c_str(), s.point.c_str(), s.value);
    m.payload = buf;
    out.push_back(std::move(m));
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  ::signal(SIGINT, on_signal);
  ::signal(SIGTERM, on_signal);
  ::signal(SIGPIPE, SIG_IGN);

  Config cfg;
  std::string cfg_path = "etc/gateway.conf";
  int verbose_flag = -1;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "-c" && i + 1 < argc) {
      cfg_path = argv[++i];
    } else if (a == "-v") {
      verbose_flag = 1;
    } else if (a == "-h" || a == "--help") {
      usage(argv[0]);
      return 0;
    } else {
      usage(argv[0]);
      return 1;
    }
  }

  std::string err;
  if (!load_config(cfg_path, &cfg, &err)) {
    std::fprintf(stderr, "%s\n", err.c_str());
    return 1;
  }
  if (verbose_flag >= 0) cfg.verbose = verbose_flag;
  logx::set_level(cfg.verbose ? logx::kDebug : logx::kInfo);
  print_config(cfg);

  Database writer;
  Database reader;
  if (!writer.open(cfg.db_path, &err) || !writer.init_schema(&err)) {
    LOGE("数据库初始化失败：%s", err.c_str());
    return 1;
  }
  if (!reader.open(cfg.db_path, &err)) {
    LOGE("数据库读取连接失败：%s", err.c_str());
    return 1;
  }

  CollectorShared shared;
  std::vector<DeviceConfig> devs;
  if (!writer.load_devices(&devs, &err)) {
    LOGE("加载设备配置失败：%s", err.c_str());
    return 1;
  }
  shared.store.reset(devs);
  LOGI("已加载 %zu 台设备配置", devs.size());

  std::vector<DeviceLatest> seeds;
  if (reader.latest_values(&seeds, &err)) {
    for (auto& d : seeds) {
      d.online = false;
      shared.latest[d.id] = d;
    }
  }

  BoundedQueue<Sample> queue(4096);
  shared.queue = &queue;
  shared.stop = &g_stop;

  OtaStatus ota;
  shared.ota = &ota;

  HttpServer http(cfg, &shared, &reader, &writer);
  if (!http.start(&err)) {
    LOGE("HTTP 服务启动失败：%s", err.c_str());
    return 1;
  }

  std::thread collector_thread(collector_run, &shared);
  std::thread mqtt_thread;
  if (cfg.mqtt_enabled) {
    mqtt_thread = std::thread([&] {
      Database mdb;
      std::string e;
      if (!mdb.open(cfg.db_path, &e)) {
        LOGE("MQTT 线程打开数据库失败：%s", e.c_str());
        return;
      }
      MqttClient client;
      int64_t last_attempt = 0;
      while (!g_stop.load()) {
        if (!client.connected()) {
          shared.mqtt_connected.store(false);
          const int64_t now = mono_ms();
          if (now - last_attempt >= 1000) {
            last_attempt = now;
            if (client.connect_to(cfg, &e)) {
              LOGI("MQTT 已连接 %s:%d（client_id=%s）", cfg.mqtt_host.c_str(),
                   cfg.mqtt_port, cfg.mqtt_client_id.c_str());
              shared.mqtt_connected.store(true);
              shared.mqtt_reconnects.fetch_add(1);
            } else {
              LOGW("MQTT 连接失败：%s", e.c_str());
            }
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(500));
          continue;
        }

        std::vector<OutboxMsg> msgs;
        if (!mdb.outbox_pop(100, &msgs, &e)) {
          LOGW("读取 outbox 失败：%s", e.c_str());
          std::this_thread::sleep_for(std::chrono::seconds(1));
          continue;
        }
        if (msgs.empty()) {
          client.keepalive_tick();
          std::this_thread::sleep_for(std::chrono::milliseconds(300));
          continue;
        }

        std::vector<int64_t> sent;
        sent.reserve(msgs.size());
        bool ok = true;
        for (const auto& m : msgs) {
          if (!client.publish(m.topic, m.payload, &e)) {
            LOGW("MQTT 发布失败：%s", e.c_str());
            ok = false;
            break;
          }
          sent.push_back(m.id);
          shared.mqtt_published.fetch_add(1);
        }
        if (!sent.empty() && !mdb.outbox_delete(sent, &e)) {
          LOGE("删除已发消息失败：%s", e.c_str());
        }
        if (!ok) {
          client.disconnect();
          shared.mqtt_connected.store(false);
          std::this_thread::sleep_for(std::chrono::seconds(1));
        }
      }
      client.disconnect();
      shared.mqtt_connected.store(false);
    });
  }
  std::thread writer_thread([&] {
    std::vector<Sample> batch;
    batch.reserve(512);
    int64_t last_status = mono_ms();
    int64_t last_prune = mono_ms();
    while (!g_stop.load()) {
      Sample s;
      if (queue.pop(&s, 200)) {
        batch.push_back(s);
        while (batch.size() < 512 && queue.pop(&s, 0)) batch.push_back(s);
        std::string e;
        if (!writer.insert_batch(batch, &e)) {
          LOGE("写库失败：%s", e.c_str());
        } else if (cfg.mqtt_enabled) {
          const std::vector<OutboxMsg> msgs = make_outbox(cfg, batch);
          if (!writer.outbox_push(msgs, &e)) LOGE("写 outbox 失败：%s", e.c_str());
        }
        batch.clear();
      }
      const int64_t now = mono_ms();
      if (now - last_status >= 5000) {
        last_status = now;
        std::map<std::string, DeviceLatest> snap;
        {
          std::lock_guard<std::mutex> lock(shared.latest_mu);
          snap = shared.latest;
        }
        for (const auto& kv : snap) {
          std::string e;
          writer.update_device_status(kv.second, &e);
        }
      }
      if (now - last_prune >= 3600000 && cfg.retention_days > 0) {
        last_prune = now;
        const int64_t cutoff =
            now_ms() - static_cast<int64_t>(cfg.retention_days) * 86400000;
        std::string e;
        const int64_t removed = writer.prune_before(cutoff, &e);
        writer.checkpoint(&e);
        if (removed > 0) LOGI("清理历史数据 %lld 行", static_cast<long long>(removed));
      }
    }
  });

  http.run(&g_stop);

  collector_thread.join();
  queue.close();
  writer_thread.join();
  if (mqtt_thread.joinable()) mqtt_thread.join();

  std::vector<Sample> rest;
  Sample s;
  while (queue.pop(&s, 0)) rest.push_back(s);
  if (!rest.empty()) {
    std::string e;
    writer.insert_batch(rest, &e);
  }
  std::string ck;
  writer.checkpoint(&ck);
  LOGI("进程退出：剩余未写 %zu 条，polls=%llu ok=%llu fail=%llu", rest.size(),
       static_cast<unsigned long long>(shared.stats.polls.load()),
       static_cast<unsigned long long>(shared.stats.ok.load()),
       static_cast<unsigned long long>(shared.stats.fail.load()));
  return 0;
}
