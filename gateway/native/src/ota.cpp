#include "ota.h"

#include <algorithm>
#include <cstdio>

#include "log.h"
#include "types.h"

namespace {

uint16_t crc16(const uint8_t* p, size_t n) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < n; ++i) {
    crc ^= p[i];
    for (int b = 0; b < 8; ++b) crc = (crc & 1) ? static_cast<uint16_t>((crc >> 1) ^ 0xA001)
                                                : static_cast<uint16_t>(crc >> 1);
  }
  return crc;
}

uint32_t crc32(const uint8_t* p, size_t n) {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; ++i) {
    crc ^= p[i];
    for (int b = 0; b < 8; ++b) crc = (crc & 1) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
  }
  return ~crc;
}

void append_u32(std::vector<uint8_t>* v, uint32_t x) {
  v->push_back(static_cast<uint8_t>(x >> 24));
  v->push_back(static_cast<uint8_t>(x >> 16));
  v->push_back(static_cast<uint8_t>(x >> 8));
  v->push_back(static_cast<uint8_t>(x));
}

uint32_t read_u32(const std::vector<uint8_t>& v, size_t at) {
  return (static_cast<uint32_t>(v[at]) << 24) | (static_cast<uint32_t>(v[at + 1]) << 16) |
         (static_cast<uint32_t>(v[at + 2]) << 8) | v[at + 3];
}

// Send one PDU, wait for the response frame (silence based), return the PDU part.
bool transact(Serial& port, uint8_t slave, const std::vector<uint8_t>& pdu, int timeout_ms,
              std::vector<uint8_t>* resp, std::string* err) {
  std::vector<uint8_t> frame;
  frame.reserve(pdu.size() + 3);
  frame.push_back(slave);
  frame.insert(frame.end(), pdu.begin(), pdu.end());
  const uint16_t crc = crc16(frame.data(), frame.size());
  frame.push_back(static_cast<uint8_t>(crc & 0xFF));
  frame.push_back(static_cast<uint8_t>(crc >> 8));

  port.flush_input();
  if (!port.write_all(frame.data(), frame.size())) {
    *err = "串口写入失败";
    return false;
  }

  std::vector<uint8_t> buf;
  const int64_t deadline = mono_ms() + timeout_ms;
  while (mono_ms() < deadline) {
    uint8_t tmp[256];
    const long n = port.read_some(tmp, sizeof(tmp), 50);
    if (n < 0) {
      *err = "串口读取失败";
      return false;
    }
    if (n == 0) {
      if (!buf.empty()) break;  // frame ended: bus went quiet
      continue;
    }
    buf.insert(buf.end(), tmp, tmp + n);
    if (buf.size() > 1200) {
      *err = "响应过长";
      return false;
    }
  }

  if (buf.size() < 5) {
    *err = "响应超时";
    return false;
  }
  if (buf[0] != slave) {
    *err = "从站地址不匹配";
    return false;
  }
  const size_t body = buf.size() - 2;
  const uint16_t got = static_cast<uint16_t>(buf[body] | (buf[body + 1] << 8));
  const uint16_t want = crc16(buf.data(), body);
  if (got != want) {
    *err = "响应 CRC 校验失败";
    return false;
  }
  resp->assign(buf.begin() + 1, buf.begin() + static_cast<long>(body));
  return true;
}

}  // namespace

std::string ota_state_name(int state) {
  switch (state) {
    case kOtaIdle:
      return "idle";
    case kOtaQueued:
      return "queued";
    case kOtaFlashing:
      return "flashing";
    case kOtaDone:
      return "done";
    case kOtaFailed:
      return "failed";
    default:
      return "unknown";
  }
}

bool ota_transfer(Serial& port, int slave, const std::vector<uint8_t>& image, OtaStatus* st,
                  std::string* err) {
  if (image.empty()) {
    *err = "固件内容为空";
    return false;
  }
  if (image.size() > 24u * 1024u) {
    *err = "固件超过 24KB（Slot B 容量）";
    return false;
  }

  st->total.store(image.size());
  st->done.store(0);
  st->code.store(0);

  std::vector<uint8_t> resp;

  // ---- 0x41 BEGIN: size + crc32, device erases Slot B ----
  std::vector<uint8_t> begin;
  begin.push_back(0x41);
  append_u32(&begin, static_cast<uint32_t>(image.size()));
  append_u32(&begin, crc32(image.data(), image.size()));
  if (!transact(port, static_cast<uint8_t>(slave), begin, 6000, &resp, err)) return false;
  if (resp.size() < 2 || resp[0] != 0x41) {
    *err = "BEGIN 响应格式错误";
    return false;
  }
  if (resp[1] != 0) {
    st->code.store(resp[1]);
    *err = "设备拒绝开始升级（状态码 " + std::to_string(resp[1]) + "）";
    return false;
  }

  // ---- 0x42 DATA: 200-byte chunks ----
  const size_t kChunk = 200;
  for (size_t off = 0; off < image.size(); off += kChunk) {
    const size_t len = std::min(kChunk, image.size() - off);
    std::vector<uint8_t> pdu;
    pdu.reserve(len + 5);
    pdu.push_back(0x42);
    append_u32(&pdu, static_cast<uint32_t>(off));
    pdu.insert(pdu.end(), image.begin() + static_cast<long>(off),
               image.begin() + static_cast<long>(off + len));
    if (!transact(port, static_cast<uint8_t>(slave), pdu, 3000, &resp, err)) return false;
    if (resp.size() < 6 || resp[0] != 0x42) {
      *err = "DATA 响应格式错误";
      return false;
    }
    if (resp[1] != 0) {
      st->code.store(resp[1]);
      *err = "设备写入失败（状态码 " + std::to_string(resp[1]) + "）";
      return false;
    }
    const uint32_t acked = read_u32(resp, 2);
    if (acked != off + len) {
      *err = "设备确认偏移不匹配";
      return false;
    }
    st->done.store(off + len);
  }

  // ---- 0x43 FINISH: device verifies and reboots ----
  std::vector<uint8_t> finish;
  finish.push_back(0x43);
  if (!transact(port, static_cast<uint8_t>(slave), finish, 5000, &resp, err)) return false;
  if (resp.size() < 2 || resp[0] != 0x43) {
    *err = "FINISH 响应格式错误";
    return false;
  }
  if (resp[1] != 0) {
    st->code.store(resp[1]);
    *err = "设备校验失败（状态码 " + std::to_string(resp[1]) + "）";
    return false;
  }
  st->done.store(image.size());
  return true;
}
