// Modbus RTU 主站（最小实现）：只做 0x03 读保持寄存器
#pragma once

#include <cstdint>

enum class MbStatus {
  kOk = 0,
  kTimeout,      // 从站没在超时时间内回包
  kIoError,      // 串口读写失败
  kCrcError,     // CRC 校验不通过
  kBadFrame,     // 地址/功能码/字节数不符
  kException,    // 从站返回异常码（0x81|功能码）
};

struct MbResult {
  MbStatus status = MbStatus::kTimeout;
  uint8_t exception_code = 0;  // status == kException 时有效
  int rtt_us = 0;              // 请求发出到收完响应的耗时

  const char* status_name() const;
};

// 通用读寄存器：func 取 0x03（保持寄存器）或 0x04（输入寄存器）。
// count 需在 1..125，regs 由调用方提供至少 count 个。
MbResult mb_read_registers(int fd, uint8_t slave, uint8_t func, uint16_t start, uint16_t count,
                           uint16_t* regs, int timeout_ms);

inline MbResult mb_read_holding(int fd, uint8_t slave, uint16_t start, uint16_t count,
                                uint16_t* regs, int timeout_ms) {
  return mb_read_registers(fd, slave, 0x03, start, count, regs, timeout_ms);
}

inline MbResult mb_read_input(int fd, uint8_t slave, uint16_t start, uint16_t count,
                              uint16_t* regs, int timeout_ms) {
  return mb_read_registers(fd, slave, 0x04, start, count, regs, timeout_ms);
}
