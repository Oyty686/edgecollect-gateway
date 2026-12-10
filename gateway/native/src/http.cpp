#include "http.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <set>
#include <fstream>
#include <set>
#include <sstream>

#include "json.h"
#include "log.h"
#include "ota.h"

namespace {

const char* status_text(int code) {
  switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 500: return "Internal Server Error";
    default: return "OK";
  }
}

std::string mime_type(const std::string& path) {
  const size_t dot = path.rfind('.');
  const std::string ext = dot == std::string::npos ? "" : path.substr(dot);
  if (ext == ".html") return "text/html; charset=utf-8";
  if (ext == ".css") return "text/css; charset=utf-8";
  if (ext == ".js") return "application/javascript; charset=utf-8";
  if (ext == ".json") return "application/json; charset=utf-8";
  if (ext == ".svg") return "image/svg+xml";
  if (ext == ".png") return "image/png";
  return "application/octet-stream";
}

std::string url_decode(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int hi = hex(s[i + 1]);
      const int lo = hex(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(s[i]);
  }
  return out;
}

std::map<std::string, std::string> parse_query(const std::string& q) {
  std::map<std::string, std::string> out;
  size_t start = 0;
  while (start <= q.size()) {
    const size_t amp = q.find('&', start);
    const std::string kv = q.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
    if (!kv.empty()) {
      const size_t eq = kv.find('=');
      if (eq == std::string::npos) {
        out[url_decode(kv)] = "";
      } else {
        out[url_decode(kv.substr(0, eq))] = url_decode(kv.substr(eq + 1));
      }
    }
    if (amp == std::string::npos) break;
    start = amp + 1;
  }
  return out;
}

bool set_nonblock(int fd) {
  const int flags = fcntl(fd, F_GETFL, 0);
  return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

json::Value point_to_json(const PointConfig& p) {
  json::Value o = json::Value::object();
  o["key"] = p.key;
  o["label"] = p.label;
  o["unit"] = p.unit;
  o["type"] = p.type;
  o["func"] = p.func;
  o["addr"] = p.addr;
  o["scale"] = p.scale;
  o["offset"] = p.offset;
  return o;
}

json::Value device_to_json(const DeviceConfig& d, const DeviceLatest* st) {
  json::Value o = json::Value::object();
  o["id"] = d.id;
  o["name"] = d.name;
  o["driver"] = d.driver;
  o["transport"] = d.transport;
  o["interval_ms"] = d.interval_ms;
  o["timeout_ms"] = d.timeout_ms;
  o["retries"] = d.retries;
  o["enabled"] = d.enabled;
  o["params"] = d.params;

  json::Value pts = json::Value::array();
  for (const auto& p : d.points) pts.push(point_to_json(p));
  o["points"] = pts;

  json::Value status = json::Value::object();
  status["online"] = st ? st->online : false;
  status["last_seen"] = st ? st->last_seen : 0;
  status["rtt_ms"] = st ? st->rtt_ms : -1;
  status["frames"] = st ? static_cast<int64_t>(st->frames) : 0;
  status["fail_count"] = st ? static_cast<int64_t>(st->fail_count) : 0;
  status["last_error"] = st ? st->last_error : "";
  json::Value vals = json::Value::object();
  if (st) {
    for (const auto& kv : st->values) vals[kv.first] = kv.second;
  }
  status["values"] = vals;
  o["status"] = status;
  return o;
}

// 仅配置、不含运行状态的设备 JSON（用于配置导出/导入）
json::Value device_config_json(const DeviceConfig& d) {
  json::Value o = json::Value::object();
  o["id"] = d.id;
  o["name"] = d.name;
  o["driver"] = d.driver;
  o["transport"] = d.transport;
  o["interval_ms"] = d.interval_ms;
  o["timeout_ms"] = d.timeout_ms;
  o["retries"] = d.retries;
  o["enabled"] = d.enabled;
  o["params"] = d.params;
  json::Value pts = json::Value::array();
  for (const auto& p : d.points) pts.push(point_to_json(p));
  o["points"] = pts;
  return o;
}

bool parse_device_json(const json::Value& v, DeviceConfig* d, std::string* err) {
  if (!v.is_object()) {
    *err = "请求体必须是 JSON 对象";
    return false;
  }
  d->id = v["id"].as_string();
  d->name = v["name"].as_string();
  d->driver = v["driver"].as_string("modbus-rtu");
  d->transport = v["transport"].as_string("serial");
  const json::Value& params = v["params"];
  if (params.is_object()) {
    d->params = params.dump();
  } else if (params.is_string()) {
    d->params = params.as_string();
  }
  d->interval_ms = static_cast<int>(v["interval_ms"].as_int(1000));
  d->timeout_ms = static_cast<int>(v["timeout_ms"].as_int(300));
  d->retries = static_cast<int>(v["retries"].as_int(1));
  d->enabled = v["enabled"].as_bool(true);

  const json::Value& pts = v["points"];
  if (!pts.is_array()) {
    *err = "points 必须是数组";
    return false;
  }
  d->points.clear();
  for (const auto& pv : pts.elements()) {
    if (!pv.is_object()) {
      *err = "points 里的元素必须是对象";
      return false;
    }
    PointConfig p;
    p.key = pv["key"].as_string();
    p.label = pv["label"].as_string();
    p.unit = pv["unit"].as_string();
    p.type = pv["type"].as_string("int16");
    p.func = static_cast<int>(pv["func"].as_int(3));
    p.addr = static_cast<int>(pv["addr"].as_int(0));
    p.scale = pv["scale"].as_double(1.0);
    p.offset = pv["offset"].as_double(0.0);
    d->points.push_back(std::move(p));
  }
  return true;
}

uint32_t crc32_of(const std::string& data) {
  uint32_t crc = 0xFFFFFFFFu;
  for (unsigned char ch : data) {
    crc ^= ch;
    for (int i = 0; i < 8; ++i) crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
  }
  return ~crc;
}

std::string version_text(int version) {
  char buf[16];
  std::snprintf(buf, sizeof buf, "%d.%02d", version / 100, version % 100);
  return buf;
}

bool ends_with(const std::string& s, const std::string& tail) {
  return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

json::Value release_json(const FirmwareRelease& r) {
  json::Value o = json::Value::object();
  o["id"] = r.id;
  o["version"] = static_cast<int64_t>(r.version);
  o["version_text"] = version_text(r.version);
  o["size"] = r.size;
  o["crc32"] = static_cast<int64_t>(r.crc32);
  o["note"] = r.note;
  o["created_at"] = r.created_at;
  return o;
}

}  // namespace

HttpServer::HttpServer(const Config& cfg, CollectorShared* shared, Database* reader,
                       Database* writer)
    : cfg_(cfg), shared_(shared), reader_(reader), writer_(writer) {
  started_ms_ = now_ms();
}

HttpServer::~HttpServer() {
  for (auto& kv : conns_) ::close(kv.first);
  conns_.clear();
  if (timer_fd_ >= 0) ::close(timer_fd_);
  if (listen_fd_ >= 0) ::close(listen_fd_);
  if (epfd_ >= 0) ::close(epfd_);
}

bool HttpServer::start(std::string* err) {
  std::string host = cfg_.listen;
  int port = cfg_.port;
  std::string h;
  if (cfg_.listen.find(':') != std::string::npos) {
    if (!split_listen(cfg_.listen, &h, &port)) {
      if (err) *err = "listen 配置非法：" + cfg_.listen;
      return false;
    }
    host = h;
  }
  port_ = port;

  listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) {
    if (err) *err = std::strerror(errno);
    return false;
  }
  int one = 1;
  setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port_));
  if (host.empty() || host == "0.0.0.0") {
    addr.sin_addr.s_addr = INADDR_ANY;
  } else if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
    if (err) *err = "监听地址非法：" + host;
    return false;
  }
  if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    if (err) *err = std::string("bind 失败：") + std::strerror(errno);
    return false;
  }
  if (::listen(listen_fd_, 128) != 0) {
    if (err) *err = std::string("listen 失败：") + std::strerror(errno);
    return false;
  }
  set_nonblock(listen_fd_);

  epfd_ = ::epoll_create1(0);
  if (epfd_ < 0) {
    if (err) *err = std::strerror(errno);
    return false;
  }
  epoll_event ev{};
  ev.events = EPOLLIN;
  ev.data.fd = listen_fd_;
  ::epoll_ctl(epfd_, EPOLL_CTL_ADD, listen_fd_, &ev);

  timer_fd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
  itimerspec its{};
  its.it_interval.tv_sec = 1;
  its.it_value.tv_sec = 1;
  ::timerfd_settime(timer_fd_, 0, &its, nullptr);
  ev.events = EPOLLIN;
  ev.data.fd = timer_fd_;
  ::epoll_ctl(epfd_, EPOLL_CTL_ADD, timer_fd_, &ev);

  LOGI("HTTP 服务已启动：http://%s:%d/", host.empty() ? "0.0.0.0" : host.c_str(), port_);
  return true;
}

bool HttpServer::add_conn(int fd) {
  Conn c;
  c.fd = fd;
  c.last_active = now_ms();
  conns_[fd] = std::move(c);
  epoll_event ev{};
  ev.events = EPOLLIN;
  ev.data.fd = fd;
  if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
    close_conn(fd);
    return false;
  }
  return true;
}

void HttpServer::close_conn(int fd) {
  auto it = conns_.find(fd);
  if (it == conns_.end()) return;
  if (it->second.sse) --sse_clients_;
  ::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
  ::close(fd);
  conns_.erase(it);
}

bool HttpServer::flush(Conn* c) {
  size_t off = 0;
  while (off < c->out.size()) {
    const ssize_t n = ::send(c->fd, c->out.data() + off, c->out.size() - off, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      return false;
    }
    off += static_cast<size_t>(n);
  }
  if (off) c->out.erase(0, off);
  const bool want = !c->out.empty();
  if (want != c->want_write) {
    c->want_write = want;
    epoll_event ev{};
    ev.events = EPOLLIN;
    if (want) ev.events |= EPOLLOUT;
    ev.data.fd = c->fd;
    ::epoll_ctl(epfd_, EPOLL_CTL_MOD, c->fd, &ev);
  }
  if (c->out.size() > (4u << 20)) return false;
  return true;
}

void HttpServer::send_text(Conn* c, int status, const std::string& content_type,
                           const std::string& body) {
  std::ostringstream os;
  os << "HTTP/1.1 " << status << ' ' << status_text(status) << "\r\n"
     << "Content-Type: " << content_type << "\r\n"
     << "Content-Length: " << body.size() << "\r\n"
     << "Connection: keep-alive\r\n"
     << "Access-Control-Allow-Origin: *\r\n"
     << "\r\n"
     << body;
  c->out += os.str();
  if (!flush(c)) close_conn(c->fd);
}

void HttpServer::send_json(Conn* c, int status, const std::string& body) {
  send_text(c, status, "application/json; charset=utf-8", body);
}

void HttpServer::send_error(Conn* c, int status, const std::string& message) {
  json::Value o = json::Value::object();
  o["error"] = message;
  send_json(c, status, o.dump());
}

std::string HttpServer::build_devices() {
  json::Value arr = json::Value::array();
  std::vector<DeviceConfig> devs = shared_->store.snapshot(nullptr);
  std::map<std::string, DeviceLatest> latest;
  {
    std::lock_guard<std::mutex> lock(shared_->latest_mu);
    latest = shared_->latest;
  }
  for (const auto& d : devs) {
    const auto it = latest.find(d.id);
    arr.push(device_to_json(d, it == latest.end() ? nullptr : &it->second));
  }
  return arr.dump();
}

std::string HttpServer::build_snapshot() {
  json::Value root = json::Value::object();
  root["ts"] = now_ms();
  json::Value arr = json::Value::array();
  std::vector<DeviceConfig> devs = shared_->store.snapshot(nullptr);
  std::map<std::string, DeviceLatest> latest;
  {
    std::lock_guard<std::mutex> lock(shared_->latest_mu);
    latest = shared_->latest;
  }
  for (const auto& d : devs) {
    const auto it = latest.find(d.id);
    arr.push(device_to_json(d, it == latest.end() ? nullptr : &it->second));
  }
  root["devices"] = arr;
  return root.dump();
}

std::string HttpServer::build_health() {
  json::Value o = json::Value::object();
  o["uptime_s"] = (now_ms() - started_ms_) / 1000;
  o["polls"] = static_cast<int64_t>(shared_->stats.polls.load());
  o["ok"] = static_cast<int64_t>(shared_->stats.ok.load());
  o["fail"] = static_cast<int64_t>(shared_->stats.fail.load());
  o["retries"] = static_cast<int64_t>(shared_->stats.retries.load());
  o["crc_errors"] = static_cast<int64_t>(shared_->stats.crc_errors.load());
  o["reloads"] = static_cast<int64_t>(shared_->stats.reloads.load());
  o["reconnects"] = static_cast<int64_t>(shared_->stats.reconnects.load());
  o["dropped"] = shared_->queue ? static_cast<int64_t>(shared_->queue->dropped_total()) : 0;
  o["sse_clients"] = sse_clients_;
  o["db_bytes"] = reader_ ? reader_->db_bytes() : 0;
  std::string err;
  o["db_rows"] = reader_ ? reader_->count_samples(&err) : -1;
  o["devices"] = static_cast<int64_t>(shared_->store.snapshot(nullptr).size());
  o["mqtt_enabled"] = cfg_.mqtt_enabled ? 1 : 0;
  o["mqtt_connected"] = shared_->mqtt_connected.load() ? 1 : 0;
  o["mqtt_published"] =
      static_cast<int64_t>(shared_->mqtt_published.load());
  o["mqtt_reconnects"] =
      static_cast<int64_t>(shared_->mqtt_reconnects.load());
  o["outbox_pending"] = reader_ ? reader_->outbox_count(&err) : -1;
  return o.dump();
}

void HttpServer::serve_static(Conn* c, const std::string& path) {
  std::string rel = path == "/" ? "/index.html" : path;
  if (rel.find("..") != std::string::npos) {
    send_error(c, 403, "forbidden");
    return;
  }
  if (!rel.empty() && rel[0] == '/') rel = rel.substr(1);
  const std::string file = cfg_.web_root + "/" + rel;
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    send_error(c, 404, "not found");
    return;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  send_text(c, 200, mime_type(file), ss.str());
}

void HttpServer::dispatch(Conn* c, const std::string& method, const std::string& path,
                          const std::string& query, const std::string& body) {
  const auto q = parse_query(query);

  if (method == "GET" && path == "/api/v1/stream") {
    c->sse = true;
    ++sse_clients_;
    c->out +=
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream; charset=utf-8\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "Access-Control-Allow-Origin: *\r\n\r\n";
    c->out += "event: snapshot\ndata: " + build_snapshot() + "\n\n";
    flush(c);
    return;
  }

  if (method == "GET" && path == "/api/v1/health") {
    send_json(c, 200, build_health());
    return;
  }
  if (method == "GET" && (path == "/api/v1/latest" || path == "/api/v1/snapshot")) {
    send_json(c, 200, build_snapshot());
    return;
  }
  // 配置导出：只含设备/点位，不含运行状态
  if (method == "GET" && path == "/api/v1/config") {
    json::Value o = json::Value::object();
    o["version"] = 1;
    json::Value arr = json::Value::array();
    for (const auto& d : shared_->store.snapshot(nullptr)) arr.push(device_config_json(d));
    o["devices"] = arr;
    send_json(c, 200, o.dump());
    return;
  }

  // 配置导入：整表替换 + 热重载（历史采样保留）
  if (method == "POST" && path == "/api/v1/config") {
    json::Value v;
    std::string err;
    if (!json::parse(body, &v, &err)) {
      send_error(c, 400, "JSON 解析失败：" + err);
      return;
    }
    const json::Value& arr = v.is_object() ? v["devices"] : v;
    if (!arr.is_array()) {
      send_error(c, 400, "devices 必须是数组");
      return;
    }
    std::vector<DeviceConfig> devs;
    std::set<std::string> ids;
    for (const auto& dv : arr.elements()) {
      DeviceConfig d;
      if (!parse_device_json(dv, &d, &err)) {
        send_error(c, 400, err);
        return;
      }
      const std::string bad = validate_device(d);
      if (!bad.empty()) {
        send_error(c, 400, "设备 " + d.id + "：" + bad);
        return;
      }
      if (!ids.insert(d.id).second) {
        send_error(c, 400, "设备 ID 重复：" + d.id);
        return;
      }
      devs.push_back(std::move(d));
    }
    if (devs.empty()) {
      send_error(c, 400, "配置为空，至少保留一台设备");
      return;
    }
    if (!writer_->replace_devices(devs, &err)) {
      send_error(c, 500, err);
      return;
    }
    shared_->store.reset(devs);
    {
      std::lock_guard<std::mutex> lock(shared_->latest_mu);
      std::map<std::string, DeviceLatest> next;
      for (const auto& d : devs) {
        const auto it = shared_->latest.find(d.id);
        if (it != shared_->latest.end()) next[d.id] = it->second;
      }
      shared_->latest.swap(next);
    }
    LOGI("配置已导入：%zu 台设备", devs.size());
    send_json(c, 200, build_devices());
    return;
  }

  if (method == "GET" && path == "/api/v1/devices") {
    send_json(c, 200, build_devices());
    return;
  }

  // OTA 状态（网页轮询）
  if (method == "GET" && path == "/api/v1/ota") {
    OtaStatus* ota = shared_->ota;
    json::Value o = json::Value::object();
    if (!ota) {
      o["state"] = "disabled";
      send_json(c, 200, o.dump());
      return;
    }
    std::string dev;
    std::string msg;
    {
      std::lock_guard<std::mutex> lock(ota->mu);
      dev = ota->device;
      msg = ota->message;
    }
    o["state"] = ota_state_name(ota->state.load());
    o["device"] = dev;
    o["done"] = static_cast<int64_t>(ota->done.load());
    o["total"] = static_cast<int64_t>(ota->total.load());
    o["message"] = msg;
    send_json(c, 200, o.dump());
    return;
  }

  // ---- 固件库：列表 / 入库（检查更新与版本回溯的基础）----
  if (method == "GET" && path == "/api/v1/firmware") {
    std::vector<FirmwareRelease> rels;
    std::string err;
    if (!reader_->firmware_list(&rels, &err)) {
      send_error(c, 500, err);
      return;
    }
    json::Value arr = json::Value::array();
    for (const auto& r : rels) arr.push(release_json(r));
    json::Value o = json::Value::object();
    o["releases"] = arr;
    o["latest_version"] = rels.empty() ? 0 : static_cast<int64_t>(rels.front().version);
    o["latest_id"] = rels.empty() ? "" : rels.front().id;
    send_json(c, 200, o.dump());
    return;
  }

  // body 为原始 .bin，version=103 表示 1.03（与设备寄存器 0x0006 的 ×100 对齐）
  if (method == "POST" && path == "/api/v1/firmware") {
    const int version = q.count("version") ? std::atoi(q.at("version").c_str()) : 0;
    if (version < 1 || version > 65535) {
      send_error(c, 400, "缺少或非法的 version 参数（version=103 表示 1.03）");
      return;
    }
    if (body.empty()) {
      send_error(c, 400, "固件内容为空");
      return;
    }
    if (body.size() > 24u * 1024u) {
      send_error(c, 400, "固件超过 24KB（Slot B 容量）");
      return;
    }
    ::mkdir("releases", 0755);
    const std::string id = "fw-" + version_text(version);
    const std::string stored = "releases/" + id + ".bin";
    FILE* fp = std::fopen(stored.c_str(), "wb");
    if (!fp) {
      send_error(c, 500, "无法写入 releases 目录");
      return;
    }
    const size_t written = std::fwrite(body.data(), 1, body.size(), fp);
    std::fclose(fp);
    if (written != body.size()) {
      send_error(c, 500, "固件写入不完整");
      return;
    }
    FirmwareRelease rel;
    rel.id = id;
    rel.version = version;
    rel.size = static_cast<int64_t>(body.size());
    rel.crc32 = crc32_of(body);
    rel.path = stored;
    rel.note = q.count("note") ? q.at("note") : "";
    rel.created_at = now_ms();
    std::string err;
    if (!writer_->firmware_save(rel, &err)) {
      send_error(c, 500, err);
      return;
    }
    LOGI("固件入库：%s（%zu 字节，crc32=0x%08X）", id.c_str(), body.size(), rel.crc32);
    send_json(c, 200, release_json(rel).dump());
    return;
  }

  // 检查更新：GET /api/v1/devices/{id}/firmware-check
  if (method == "GET" && ends_with(path, "/firmware-check") &&
      path.rfind("/api/v1/devices/", 0) == 0 && path.size() > 16 + 15) {
    const std::string id = path.substr(16, path.size() - 16 - 15);
    DeviceConfig dev;
    if (!shared_->store.get(id, &dev)) {
      send_error(c, 404, "设备不存在");
      return;
    }
    double current = -1;
    {
      std::lock_guard<std::mutex> lock(shared_->latest_mu);
      const auto it = shared_->latest.find(id);
      if (it != shared_->latest.end()) {
        const auto v = it->second.values.find("ver");
        if (v != it->second.values.end()) current = v->second;
      }
    }
    std::vector<FirmwareRelease> rels;
    std::string err;
    if (!reader_->firmware_list(&rels, &err)) {
      send_error(c, 500, err);
      return;
    }
    const int cur = current >= 0 ? static_cast<int>(std::lround(current * 100)) : -1;
    const int latest = rels.empty() ? 0 : rels.front().version;
    json::Value o = json::Value::object();
    o["device"] = id;
    o["current_version"] = static_cast<int64_t>(cur);
    o["current_text"] = cur > 0 ? version_text(cur) : "";
    o["latest_version"] = static_cast<int64_t>(latest);
    o["latest_text"] = latest > 0 ? version_text(latest) : "";
    o["release_id"] = rels.empty() ? "" : rels.front().id;
    o["up_to_date"] = (cur > 0 && latest > 0) ? cur >= latest : true;
    if (cur < 0) {
      o["message"] = "设备没有上报版本号（缺少 ver 点位）";
    } else if (latest == 0) {
      o["message"] = "固件库为空，请先上传固件";
    } else if (cur >= latest) {
      o["message"] = "已是最新版本 " + version_text(cur);
    } else {
      o["message"] = "可升级：" + version_text(cur) + " → " + version_text(latest);
    }
    send_json(c, 200, o.dump());
    return;
  }

  // OTA 上传：POST /api/v1/devices/{id}/ota，body 为原始固件二进制
  if (method == "POST" && path.rfind("/api/v1/devices/", 0) == 0 &&
      path.size() > 20 && path.compare(path.size() - 4, 4, "/ota") == 0) {
    const std::string id = path.substr(16, path.size() - 16 - 4);
    DeviceConfig dev;
    if (!shared_->store.get(id, &dev)) {
      send_error(c, 404, "设备不存在");
      return;
    }
    OtaStatus* ota = shared_->ota;
    if (!ota) {
      send_error(c, 500, "OTA 未初始化");
      return;
    }
    if (ota->busy()) {
      send_error(c, 409, "已有升级任务在进行，请等待完成");
      return;
    }
    json::Value params;
    std::string perr;
    if (!json::parse(dev.params, &params, &perr)) {
      send_error(c, 400, "设备参数损坏：" + perr);
      return;
    }
    const int slave = static_cast<int>(params["slave"].as_int(1));
    if (slave < 1 || slave > 247) {
      send_error(c, 400, "设备从站地址非法");
      return;
    }
    // 两种入口：①带 ?release=fw-1.02 从固件库推送（回滚/升级）
    //           ②原始 body 上传临时镜像
    std::string job_path;
    size_t job_size = 0;
    if (q.count("release")) {
      FirmwareRelease rel;
      std::string rerr;
      if (!reader_->firmware_get(q.at("release"), &rel, &rerr)) {
        send_error(c, 404, "固件库中不存在该版本：" + q.at("release"));
        return;
      }
      job_path = rel.path;
      job_size = static_cast<size_t>(rel.size);
      if (job_size == 0 || job_size > 24u * 1024u) {
        send_error(c, 400, "固件库中的镜像大小异常");
        return;
      }
    } else {
      if (body.empty()) {
        send_error(c, 400, "固件内容为空");
        return;
      }
      if (body.size() > 24u * 1024u) {
        send_error(c, 400, "固件超过 24KB（Slot B 容量）");
        return;
      }
      job_path = "data/ota-" + id + ".bin";
      FILE* fp = std::fopen(job_path.c_str(), "wb");
      if (!fp) {
        send_error(c, 500, "无法写入临时文件");
        return;
      }
      const size_t written = std::fwrite(body.data(), 1, body.size(), fp);
      std::fclose(fp);
      if (written != body.size()) {
        send_error(c, 500, "临时文件写入不完整");
        return;
      }
      job_size = body.size();
    }

    {
      std::lock_guard<std::mutex> lock(ota->mu);
      ota->device = id;
      ota->slave = slave;
      ota->path = job_path;
      ota->message = q.count("release") ? ("从固件库推送 " + q.at("release")) : "已排队，等待采集线程";
    }
    ota->total.store(job_size);
    ota->done.store(0);
    ota->code.store(0);
    ota->state.store(kOtaQueued);
    LOGI("收到 OTA 固件：%s（%zu 字节，slave %d，来源 %s）", id.c_str(), job_size, slave,
         job_path.c_str());

    json::Value o = json::Value::object();
    o["ok"] = true;
    o["device"] = id;
    o["bytes"] = static_cast<int64_t>(job_size);
    send_json(c, 200, o.dump());
    return;
  }

  // /api/v1/devices/{id}
  if (path.rfind("/api/v1/devices/", 0) == 0) {
    const std::string id = path.substr(std::string("/api/v1/devices/").size());
    if (id.empty() || id.find('/') != std::string::npos) {
      send_error(c, 404, "not found");
      return;
    }
    if (method == "DELETE") {
      std::string err;
      if (!writer_->delete_device(id, &err)) {
        send_error(c, 500, err);
        return;
      }
      shared_->store.remove(id, nullptr);
      {
        std::lock_guard<std::mutex> lock(shared_->latest_mu);
        shared_->latest.erase(id);
      }
      LOGI("设备已删除：%s", id.c_str());
      send_json(c, 200, R"({"ok":true})");
      return;
    }
    if (method == "PUT") {
      json::Value v;
      std::string err;
      if (!json::parse(body, &v, &err)) {
        send_error(c, 400, "JSON 解析失败：" + err);
        return;
      }
      DeviceConfig dev;
      if (!parse_device_json(v, &dev, &err)) {
        send_error(c, 400, err);
        return;
      }
      dev.id = id;
      const std::string bad = validate_device(dev);
      if (!bad.empty()) {
        send_error(c, 400, bad);
        return;
      }
      if (!writer_->upsert_device(dev, &err) || !shared_->store.upsert(dev, &err)) {
        send_error(c, 500, err);
        return;
      }
      LOGI("设备已更新：%s（%zu 个点位）", dev.id.c_str(), dev.points.size());
      send_json(c, 200, build_devices());
      return;
    }
    send_error(c, 405, "method not allowed");
    return;
  }

  if (method == "POST" && path == "/api/v1/devices") {
    json::Value v;
    std::string err;
    if (!json::parse(body, &v, &err)) {
      send_error(c, 400, "JSON 解析失败：" + err);
      return;
    }
    DeviceConfig dev;
    if (!parse_device_json(v, &dev, &err)) {
      send_error(c, 400, err);
      return;
    }
    const std::string bad = validate_device(dev);
    if (!bad.empty()) {
      send_error(c, 400, bad);
      return;
    }
    if (!writer_->upsert_device(dev, &err) || !shared_->store.upsert(dev, &err)) {
      send_error(c, 500, err);
      return;
    }
    LOGI("设备已新增：%s（%zu 个点位）", dev.id.c_str(), dev.points.size());
    send_json(c, 200, build_devices());
    return;
  }

  if (method == "GET" && path == "/api/v1/series") {
    const auto dev = q.find("device");
    const auto pt = q.find("point");
    if (dev == q.end() || pt == q.end()) {
      send_error(c, 400, "缺少 device 或 point 参数");
      return;
    }
    const int64_t to = q.count("to") ? std::atoll(q.at("to").c_str()) : now_ms();
    const int64_t from = q.count("from") ? std::atoll(q.at("from").c_str()) : to - 300000;
    int limit = q.count("limit") ? std::atoi(q.at("limit").c_str()) : 1000;
    if (limit < 1) limit = 1;
    if (limit > 5000) limit = 5000;
    std::vector<Sample> rows;
    std::string err;
    if (!reader_->query_series(dev->second, pt->second, from, to, limit, &rows, &err)) {
      send_error(c, 500, err);
      return;
    }
    json::Value o = json::Value::object();
    o["device"] = dev->second;
    o["point"] = pt->second;
    json::Value arr = json::Value::array();
    for (const auto& r : rows) {
      json::Value pair = json::Value::array();
      pair.push(r.ts);
      pair.push(r.value);
      arr.push(pair);
    }
    o["points"] = arr;
    send_json(c, 200, o.dump());
    return;
  }

  if (method == "GET" && (path == "/api/v1/health" || path == "/healthz")) {
    send_json(c, 200, build_health());
    return;
  }
  if (method == "GET" && (path == "/" || (path.rfind("/api/", 0) != 0 &&
                                          path.find('.') != std::string::npos))) {
    serve_static(c, path);
    return;
  }
  send_error(c, 404, "not found");
}

bool HttpServer::do_read(Conn* c) {
  char buf[8192];
  while (true) {
    const ssize_t n = ::recv(c->fd, buf, sizeof(buf), 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      return false;
    }
    if (n == 0) return false;
    c->in.append(buf, static_cast<size_t>(n));
    c->last_active = now_ms();
    if (c->in.size() > (1u << 20)) return false;
  }
  return handle_request(c);
}

bool HttpServer::handle_request(Conn* c) {
  while (true) {
    const size_t he = c->in.find("\r\n\r\n");
    if (he == std::string::npos) break;
    const std::string head = c->in.substr(0, he);
    size_t clen = 0;
    {
      std::istringstream hs(head);
      std::string line;
      std::getline(hs, line);  // request line
      while (std::getline(hs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string name = line.substr(0, colon);
        for (auto& ch : name) ch = static_cast<char>(std::tolower(ch));
        if (name == "content-length") clen = static_cast<size_t>(std::atoll(line.c_str() + colon + 1));
      }
    }
    const size_t total = he + 4 + clen;
    if (c->in.size() < total) break;

    std::istringstream first(head);
    std::string method;
    std::string target;
    std::string version;
    first >> method >> target >> version;
    std::string path = target;
    std::string query;
    const size_t qmark = target.find('?');
    if (qmark != std::string::npos) {
      path = target.substr(0, qmark);
      query = target.substr(qmark + 1);
    }
    const std::string body = c->in.substr(he + 4, clen);
    c->in.erase(0, total);

    if (method == "OPTIONS") {
      c->out += "HTTP/1.1 204 No Content\r\nAccess-Control-Allow-Origin: *\r\n"
                "Access-Control-Allow-Methods: GET,POST,PUT,DELETE,OPTIONS\r\n"
                "Access-Control-Allow-Headers: Content-Type\r\nContent-Length: 0\r\n\r\n";
      if (!flush(c)) return false;
      continue;
    }
    dispatch(c, method, path, query, body);
    const int fd = c->fd;
    if (conns_.find(fd) == conns_.end()) return false;
  }
  return true;
}

void HttpServer::tick() {
  uint64_t expirations = 0;
  while (::read(timer_fd_, &expirations, sizeof(expirations)) == sizeof(expirations)) {
  }
  const int64_t now = now_ms();
  const std::string snap = build_snapshot();
  std::vector<int> dead;
  for (auto& kv : conns_) {
    Conn& c = kv.second;
    if (c.sse) {
      c.out += "event: snapshot\ndata: " + snap + "\n\n";
      if (!flush(&c)) dead.push_back(c.fd);
    } else if (now - c.last_active > 60000) {
      dead.push_back(c.fd);
    }
  }
  for (int fd : dead) close_conn(fd);
}

void HttpServer::run(std::atomic<bool>* stop) {
  epoll_event events[64];
  while (!stop->load()) {
    const int n = ::epoll_wait(epfd_, events, 64, 200);
    if (n < 0) {
      if (errno == EINTR) continue;
      LOGE("epoll_wait 失败：%s", std::strerror(errno));
      break;
    }
    for (int i = 0; i < n; ++i) {
      const int fd = events[i].data.fd;
      if (fd == listen_fd_) {
        while (true) {
          const int cfd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK);
          if (cfd < 0) break;
          set_nonblock(cfd);
          add_conn(cfd);
        }
        continue;
      }
      if (fd == timer_fd_) {
        tick();
        continue;
      }
      auto it = conns_.find(fd);
      if (it == conns_.end()) continue;
      Conn& c = it->second;
      if (events[i].events & (EPOLLERR | EPOLLHUP)) {
        close_conn(fd);
        continue;
      }
      if (events[i].events & EPOLLOUT) {
        if (!flush(&c)) {
          close_conn(fd);
          continue;
        }
      }
      if (events[i].events & EPOLLIN) {
        if (!do_read(&c)) {
          close_conn(fd);
          continue;
        }
      }
    }
  }
}
