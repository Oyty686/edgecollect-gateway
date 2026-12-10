#include "modbus.h"

#include "log.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <poll.h>
#include <termios.h>
#include <unistd.h>

namespace {

void log_hex(const char* tag, const uint8_t* p, size_t n) {
  char out[3 * 64 + 1];
  size_t o = 0;
  for (size_t i = 0; i < n && o + 4 < sizeof(out); ++i) {
    o += static_cast<size_t>(std::snprintf(out + o, sizeof(out) - o, "%02X ", p[i]));
  }
  LOGD("%s (%zu): %s", tag, n, out);
}

int64_t now_us() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

uint16_t crc16(const uint8_t* data, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (int b = 0; b < 8; ++b) {
      crc = (crc & 1) ? static_cast<uint16_t>((crc >> 1) ^ 0xA001)
                      : static_cast<uint16_t>(crc >> 1);
    }
  }
  return crc;
}

// 在 deadline 之前尽量读满 want 字节；返回实际读到的数量。
size_t recv_until(int fd, uint8_t* buf, size_t want, int64_t deadline) {
  size_t got = 0;
  while (got < want) {
    const int64_t remain = deadline - now_us();
    if (remain <= 0) break;

    pollfd p{};
    p.fd = fd;
    p.events = POLLIN;
    const int rc = poll(&p, 1, static_cast<int>(remain / 1000) + 1);
    if (rc < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (rc == 0) break;
    if (p.revents & (POLLERR | POLLNVAL)) break;

    const ssize_t n = ::read(fd, buf + got, want - got);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN) continue;
      break;
    }
    if (n == 0) break;
    got += static_cast<size_t>(n);
  }
  return got;
}

}  // namespace

const char* MbResult::status_name() const {
  switch (status) {
    case MbStatus::kOk: return "ok";
    case MbStatus::kTimeout: return "timeout";
    case MbStatus::kIoError: return "io_error";
    case MbStatus::kCrcError: return "crc_error";
    case MbStatus::kBadFrame: return "bad_frame";
    case MbStatus::kException: return "exception";
  }
  return "unknown";
}

MbResult mb_read_registers(int fd, uint8_t slave, uint8_t func, uint16_t start, uint16_t count,
                           uint16_t* regs, int timeout_ms) {
  MbResult res;
  if (count < 1 || count > 125) {
    res.status = MbStatus::kBadFrame;
    return res;
  }

  uint8_t req[8];
  req[0] = slave;
  req[1] = func;
  req[2] = static_cast<uint8_t>(start >> 8);
  req[3] = static_cast<uint8_t>(start & 0xFF);
  req[4] = static_cast<uint8_t>(count >> 8);
  req[5] = static_cast<uint8_t>(count & 0xFF);
  const uint16_t crc = crc16(req, 6);
  req[6] = static_cast<uint8_t>(crc & 0xFF);
  req[7] = static_cast<uint8_t>(crc >> 8);

  tcflush(fd, TCIFLUSH);
  log_hex("tx", req, sizeof(req));

  const int64_t t_start = now_us();
  const int64_t deadline = t_start + static_cast<int64_t>(timeout_ms) * 1000;

  size_t off = 0;
  while (off < sizeof(req)) {
    const ssize_t n = ::write(fd, req + off, sizeof(req) - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN) {
        pollfd p{fd, POLLOUT, 0};
        poll(&p, 1, 50);
        continue;
      }
      res.status = MbStatus::kIoError;
      return res;
    }
    off += static_cast<size_t>(n);
  }

  // 先收 5 字节头：地址 + 功能码 + (字节数 或 异常码) + CRC16
  uint8_t buf[5 + 250];
  size_t got = recv_until(fd, buf, 5, deadline);
  log_hex("rx", buf, got);
  if (got < 5) {
    res.status = MbStatus::kTimeout;
    return res;
  }

  if (buf[0] != slave) {
    res.status = MbStatus::kBadFrame;
    return res;
  }

  const uint8_t resp_func = buf[1];
  if (resp_func & 0x80) {  // 异常响应固定 5 字节
    const uint16_t crc_rx = static_cast<uint16_t>(buf[4] << 8 | buf[3]);
    if (crc16(buf, 3) != crc_rx) {
      res.status = MbStatus::kCrcError;
      return res;
    }
    res.status = MbStatus::kException;
    res.exception_code = buf[2];
    res.rtt_us = static_cast<int>(now_us() - t_start);
    return res;
  }

  if (resp_func != func) {
    res.status = MbStatus::kBadFrame;
    return res;
  }

  const uint8_t byte_count = buf[2];
  const size_t expected = 5 + byte_count;
  if (expected > sizeof(buf)) {
    res.status = MbStatus::kBadFrame;
    return res;
  }
  if (byte_count != count * 2) {
    res.status = MbStatus::kBadFrame;
    return res;
  }

  got += recv_until(fd, buf + got, expected - got, deadline);
  if (got < expected) {
    res.status = MbStatus::kTimeout;
    return res;
  }

  const uint16_t crc_rx = static_cast<uint16_t>(buf[expected - 1] << 8 | buf[expected - 2]);
  if (crc16(buf, expected - 2) != crc_rx) {
    res.status = MbStatus::kCrcError;
    return res;
  }

  for (uint16_t i = 0; i < count; ++i) {
    regs[i] = static_cast<uint16_t>(buf[3 + i * 2] << 8 | buf[4 + i * 2]);
  }

  res.status = MbStatus::kOk;
  res.rtt_us = static_cast<int>(now_us() - t_start);
  return res;
}
