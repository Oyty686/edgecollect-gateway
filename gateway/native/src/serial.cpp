#include "serial.h"

#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>

namespace {

speed_t baud_to_speed(int baud) {
  switch (baud) {
    case 9600: return B9600;
    case 19200: return B19200;
    case 38400: return B38400;
    case 57600: return B57600;
    case 115200: return B115200;
    case 230400: return B230400;
    default: return 0;
  }
}

int64_t now_us() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

}  // namespace

Serial::~Serial() { close(); }

bool Serial::open(const std::string& path, int baud, std::string* err) {
  close();

  const speed_t speed = baud_to_speed(baud);
  if (speed == 0) {
    if (err) *err = "unsupported baud rate: " + std::to_string(baud);
    return false;
  }

  const int fd = ::open(path.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
  if (fd < 0) {
    if (err) *err = "open " + path + ": " + std::strerror(errno);
    return false;
  }

  termios tio{};
  if (tcgetattr(fd, &tio) != 0) {
    if (err) *err = "tcgetattr: " + std::string(std::strerror(errno));
    ::close(fd);
    return false;
  }

  cfmakeraw(&tio);  // 关闭回显、行缓冲、信号字符、CR/LF 转换
  tio.c_cflag |= (CLOCAL | CREAD);
  tio.c_cflag &= ~CRTSCTS;
  tio.c_cflag &= ~CSTOPB;
  tio.c_cflag &= ~PARENB;
  tio.c_cflag = (tio.c_cflag & ~CSIZE) | CS8;
  tio.c_cc[VMIN] = 0;
  tio.c_cc[VTIME] = 0;
  cfsetispeed(&tio, speed);
  cfsetospeed(&tio, speed);

  if (tcsetattr(fd, TCSANOW, &tio) != 0) {
    if (err) *err = "tcsetattr: " + std::string(std::strerror(errno));
    ::close(fd);
    return false;
  }
  tcflush(fd, TCIOFLUSH);

  fd_ = fd;
  path_ = path;
  return true;
}

void Serial::close() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

long Serial::read_some(uint8_t* buf, size_t cap, int timeout_ms) {
  if (fd_ < 0) return -1;

  pollfd p{};
  p.fd = fd_;
  p.events = POLLIN;

  const int64_t deadline = now_us() + static_cast<int64_t>(timeout_ms) * 1000;
  for (;;) {
    int64_t remain_us = deadline - now_us();
    if (remain_us <= 0) return 0;
    int remain_ms = static_cast<int>(remain_us / 1000) + 1;

    const int rc = poll(&p, 1, remain_ms);
    if (rc < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (rc == 0) return 0;

    if (p.revents & (POLLERR | POLLNVAL)) return -1;
    if (!(p.revents & POLLIN)) continue;

    const ssize_t n = ::read(fd_, buf, cap);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN) continue;
      return -1;
    }
    return static_cast<long>(n);
  }
}

bool Serial::write_all(const uint8_t* buf, size_t len) {
  if (fd_ < 0) return false;
  size_t off = 0;
  while (off < len) {
    const ssize_t n = ::write(fd_, buf + off, len - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN) {
        pollfd p{fd_, POLLOUT, 0};
        poll(&p, 1, 100);
        continue;
      }
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

void Serial::flush_input() {
  if (fd_ >= 0) tcflush(fd_, TCIFLUSH);
}
