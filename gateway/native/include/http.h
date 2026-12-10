// 单线程 epoll HTTP 服务：REST + SSE + 静态页面（C++17，无第三方库）
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <string>

#include "collector.h"
#include "config.h"
#include "db.h"

class HttpServer {
 public:
  HttpServer(const Config& cfg, CollectorShared* shared, Database* reader, Database* writer);
  ~HttpServer();
  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;

  bool start(std::string* err);
  void run(std::atomic<bool>* stop);
  int port() const { return port_; }
  int sse_clients() const { return sse_clients_; }

 private:
  struct Conn {
    int fd = -1;
    std::string in;
    std::string out;
    bool sse = false;
    bool want_write = false;
    int64_t last_active = 0;
  };

  bool add_conn(int fd);
  void close_conn(int fd);
  bool do_read(Conn* c);
  bool handle_request(Conn* c);
  void dispatch(Conn* c, const std::string& method, const std::string& path,
                const std::string& query, const std::string& body);
  bool flush(Conn* c);
  void tick();
  void send_json(Conn* c, int status, const std::string& body);
  void send_text(Conn* c, int status, const std::string& content_type, const std::string& body);
  void send_error(Conn* c, int status, const std::string& message);
  void serve_static(Conn* c, const std::string& path);

  std::string build_snapshot();
  std::string build_devices();
  std::string build_health();

  const Config cfg_;
  CollectorShared* shared_ = nullptr;
  Database* reader_ = nullptr;
  Database* writer_ = nullptr;

  int epfd_ = -1;
  int listen_fd_ = -1;
  int timer_fd_ = -1;
  int port_ = 0;
  int sse_clients_ = 0;
  int64_t started_ms_ = 0;
  std::map<int, Conn> conns_;
};
