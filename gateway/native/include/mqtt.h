// 极简 MQTT 3.1.1 发布客户端（QoS1），不依赖第三方库。
// 只实现网关需要的子集：CONNECT/CONNACK、PUBLISH/PUBACK、PINGREQ/PINGRESP。
#pragma once

#include <cstdint>
#include <string>

struct Config;

class MqttClient {
 public:
  MqttClient() = default;
  ~MqttClient();
  MqttClient(const MqttClient&) = delete;
  MqttClient& operator=(const MqttClient&) = delete;

  bool connect_to(const Config& cfg, std::string* err);
  bool publish(const std::string& topic, const std::string& payload, std::string* err);
  void disconnect();
  void keepalive_tick();
  bool connected() const { return fd_ >= 0; }

 private:
  bool send_all(const void* data, size_t len, std::string* err);
  bool read_packet(uint8_t* type, std::string* body, int timeout_ms, std::string* err);
  bool wait_puback(uint16_t pid, std::string* err);

  int fd_ = -1;
  uint16_t next_pid_ = 1;
  int64_t last_send_ms_ = 0;
  int keepalive_sec_ = 60;
};
