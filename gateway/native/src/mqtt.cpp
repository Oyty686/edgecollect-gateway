#include "mqtt.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>

#include "log.h"
#include "types.h"

namespace {

constexpr int kIoTimeoutMs = 3000;

void append_u16(std::string* b, uint16_t v) {
  b->push_back(static_cast<char>((v >> 8) & 0xFF));
  b->push_back(static_cast<char>(v & 0xFF));
}

std::string encode_remaining(size_t n) {
  std::string out;
  do {
    uint8_t byte = static_cast<uint8_t>(n % 128);
    n /= 128;
    if (n > 0) byte |= 0x80;
    out.push_back(static_cast<char>(byte));
  } while (n > 0);
  return out;
}

bool set_timeouts(int fd) {
  struct timeval tv{};
  tv.tv_sec = kIoTimeoutMs / 1000;
  tv.tv_usec = (kIoTimeoutMs % 1000) * 1000;
  if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) return false;
  if (::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) return false;
  return true;
}

// 非阻塞 connect + poll 超时，避免目标不可达时卡住两分钟。
int connect_with_timeout(const std::string& host, int port, std::string* err) {
  struct addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* res = nullptr;
  const std::string service = std::to_string(port);
  const int rc = ::getaddrinfo(host.c_str(), service.c_str(), &hints, &res);
  if (rc != 0) {
    if (err) *err = std::string("解析主机失败：") + ::gai_strerror(rc);
    return -1;
  }

  int fd = -1;
  std::string last_err = "无可用地址";
  for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
    const int s = ::socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
    if (s < 0) continue;
    int flags = ::fcntl(s, F_GETFL, 0);
    if (flags >= 0) ::fcntl(s, F_SETFL, flags | O_NONBLOCK);
    int r = ::connect(s, ai->ai_addr, ai->ai_addrlen);
    if (r != 0 && errno != EINPROGRESS) {
      last_err = std::strerror(errno);
      ::close(s);
      continue;
    }
    if (r != 0) {
      struct pollfd pfd{};
      pfd.fd = s;
      pfd.events = POLLOUT;
      const int pr = ::poll(&pfd, 1, kIoTimeoutMs);
      int soerr = 0;
      socklen_t len = sizeof(soerr);
      if (pr <= 0 || ::getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &len) != 0 || soerr != 0) {
        last_err = pr <= 0 ? "连接超时" : std::strerror(soerr);
        ::close(s);
        continue;
      }
    }
    if (flags >= 0) ::fcntl(s, F_SETFL, flags);
    fd = s;
    break;
  }
  ::freeaddrinfo(res);
  if (fd < 0 && err) *err = "连接失败：" + last_err;
  return fd;
}

}  // namespace

MqttClient::~MqttClient() { disconnect(); }

void MqttClient::disconnect() {
  if (fd_ >= 0) {
    const char bye[2] = {static_cast<char>(0xE0), 0x00};  // DISCONNECT
    ::send(fd_, bye, 2, MSG_NOSIGNAL);
    ::close(fd_);
    fd_ = -1;
  }
}

bool MqttClient::send_all(const void* data, size_t len, std::string* err) {
  const char* p = static_cast<const char*>(data);
  size_t off = 0;
  while (off < len) {
    const ssize_t n = ::send(fd_, p + off, len - off, MSG_NOSIGNAL);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      if (err) *err = std::string("发送失败：") + std::strerror(errno);
      return false;
    }
    off += static_cast<size_t>(n);
  }
  last_send_ms_ = mono_ms();
  return true;
}

bool MqttClient::read_packet(uint8_t* type, std::string* body, int /*timeout_ms*/,
                             std::string* err) {
  uint8_t hdr = 0;
  if (::recv(fd_, &hdr, 1, 0) != 1) {
    if (err) *err = std::string("读取失败：") + std::strerror(errno);
    return false;
  }
  *type = static_cast<uint8_t>(hdr >> 4);

  size_t remaining = 0;
  size_t mult = 1;
  for (int i = 0; i < 4; ++i) {
    uint8_t b = 0;
    if (::recv(fd_, &b, 1, 0) != 1) {
      if (err) *err = std::string("读取长度失败：") + std::strerror(errno);
      return false;
    }
    remaining += static_cast<size_t>(b & 0x7F) * mult;
    if ((b & 0x80) == 0) break;
    mult *= 128;
  }
  if (remaining > 1024 * 1024) {
    if (err) *err = "报文过大";
    return false;
  }
  body->assign(remaining, '\0');
  size_t off = 0;
  while (off < remaining) {
    const ssize_t n = ::recv(fd_, &(*body)[off], remaining - off, 0);
    if (n <= 0) {
      if (err) *err = std::string("读取负载失败：") + std::strerror(errno);
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

bool MqttClient::wait_puback(uint16_t pid, std::string* err) {
  for (int attempt = 0; attempt < 3; ++attempt) {
    uint8_t type = 0;
    std::string body;
    if (!read_packet(&type, &body, kIoTimeoutMs, err)) return false;
    if (type == 4 /*PUBACK*/ && body.size() >= 2) {
      const uint16_t got = static_cast<uint16_t>((static_cast<uint8_t>(body[0]) << 8) |
                                                 static_cast<uint8_t>(body[1]));
      if (got == pid) return true;
      continue;
    }
    if (type == 13 /*PINGRESP*/) continue;
    // 其它报文（SUBACK 等）忽略，继续等
  }
  if (err) *err = "等待 PUBACK 超时";
  return false;
}

bool MqttClient::connect_to(const Config& cfg, std::string* err) {
  disconnect();
  keepalive_sec_ = cfg.mqtt_keepalive > 0 ? cfg.mqtt_keepalive : 60;

  const int fd = connect_with_timeout(cfg.mqtt_host, cfg.mqtt_port, err);
  if (fd < 0) return false;
  if (!set_timeouts(fd)) {
    if (err) *err = "设置 socket 超时失败";
    ::close(fd);
    return false;
  }
  fd_ = fd;

  std::string body;
  body += static_cast<char>(0x00);  // 协议名长度高字节
  body += static_cast<char>(0x04);
  body += "MQTT";
  body += static_cast<char>(0x04);  // 协议级别 3.1.1
  body += static_cast<char>(0x02);  // clean session
  append_u16(&body, static_cast<uint16_t>(keepalive_sec_));
  const std::string cid = cfg.mqtt_client_id;
  append_u16(&body, static_cast<uint16_t>(cid.size()));
  body += cid;

  std::string pkt;
  pkt += static_cast<char>(0x10);  // CONNECT
  pkt += encode_remaining(body.size());
  pkt += body;
  if (!send_all(pkt.data(), pkt.size(), err)) {
    disconnect();
    return false;
  }

  uint8_t type = 0;
  std::string rbody;
  if (!read_packet(&type, &rbody, kIoTimeoutMs, err)) {
    disconnect();
    return false;
  }
  if (type != 2 || rbody.size() < 2) {
    if (err) *err = "CONNACK 格式错误";
    disconnect();
    return false;
  }
  const uint8_t rc = static_cast<uint8_t>(rbody[1]);
  if (rc != 0) {
    if (err) *err = "CONNACK 拒绝，返回码 " + std::to_string(rc);
    disconnect();
    return false;
  }
  next_pid_ = 1;
  return true;
}

bool MqttClient::publish(const std::string& topic, const std::string& payload,
                         std::string* err) {
  if (fd_ < 0) {
    if (err) *err = "尚未连接";
    return false;
  }
  const uint16_t pid = next_pid_++;
  if (next_pid_ == 0) next_pid_ = 1;

  std::string body;
  append_u16(&body, static_cast<uint16_t>(topic.size()));
  body += topic;
  append_u16(&body, pid);
  body += payload;

  std::string pkt;
  pkt += static_cast<char>(0x32);  // PUBLISH，QoS1
  pkt += encode_remaining(body.size());
  pkt += body;

  if (!send_all(pkt.data(), pkt.size(), err)) {
    disconnect();
    return false;
  }
  if (!wait_puback(pid, err)) {
    disconnect();
    return false;
  }
  return true;
}

void MqttClient::keepalive_tick() {
  if (fd_ < 0) return;
  if (mono_ms() - last_send_ms_ < static_cast<int64_t>(keepalive_sec_) * 500) return;
  const char ping[2] = {static_cast<char>(0xC0), 0x00};
  if (::send(fd_, ping, 2, MSG_NOSIGNAL) == 2) {
    last_send_ms_ = mono_ms();
  } else {
    LOGW("MQTT PINGREQ 发送失败：%s", std::strerror(errno));
    disconnect();
  }
}
