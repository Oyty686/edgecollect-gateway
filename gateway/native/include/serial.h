// POSIX 串口封装：termios 原始模式 + poll 超时读
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

class Serial {
 public:
  Serial() = default;
  ~Serial();
  Serial(const Serial&) = delete;
  Serial& operator=(const Serial&) = delete;

  // 打开并配置为 8N1、无流控、原始模式（不处理换行/回显）。
  bool open(const std::string& path, int baud, std::string* err = nullptr);
  void close();
  bool is_open() const { return fd_ >= 0; }
  int fd() const { return fd_; }
  const std::string& path() const { return path_; }

  // 返回读到的字节数；0 表示超时；-1 表示出错。
  long read_some(uint8_t* buf, size_t cap, int timeout_ms);

  // 写满 len 字节；失败返回 false。
  bool write_all(const uint8_t* buf, size_t len);

  // 丢弃接收缓冲里的残留（每次请求前调用，避免上一帧的尾巴污染本帧）。
  void flush_input();

 private:
  int fd_ = -1;
  std::string path_;
};
