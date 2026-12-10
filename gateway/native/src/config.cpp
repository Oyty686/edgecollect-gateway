#include "config.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "log.h"

namespace {

std::string trim(const std::string& s) {
  size_t b = 0;
  size_t e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

}  // namespace

bool split_listen(const std::string& listen, std::string* host, int* port) {
  const size_t pos = listen.rfind(':');
  if (pos == std::string::npos) return false;
  *host = listen.substr(0, pos);
  if (host->empty()) *host = "0.0.0.0";
  const int p = std::atoi(listen.c_str() + pos + 1);
  if (p <= 0 || p > 65535) return false;
  *port = p;
  return true;
}

bool load_config(const std::string& path, Config* cfg, std::string* err) {
  std::ifstream in(path);
  if (!in) {
    if (err) *err = "无法读取配置文件：" + path;
    return false;
  }
  std::string line;
  int lineno = 0;
  while (std::getline(in, line)) {
    ++lineno;
    const std::string s = trim(line);
    if (s.empty() || s[0] == '#' || s[0] == ';' || s[0] == '[') continue;
    const size_t eq = s.find('=');
    if (eq == std::string::npos) {
      LOGW("%s:%d 忽略无法解析的行：%s", path.c_str(), lineno, s.c_str());
      continue;
    }
    const std::string key = trim(s.substr(0, eq));
    const std::string val = trim(s.substr(eq + 1));
    if (key == "db") {
      cfg->db_path = val;
    } else if (key == "listen") {
      cfg->listen = val;
    } else if (key == "port") {
      cfg->port = std::atoi(val.c_str());
    } else if (key == "web_root") {
      cfg->web_root = val;
    } else if (key == "retention_days") {
      cfg->retention_days = std::atoi(val.c_str());
    } else if (key == "verbose") {
      cfg->verbose = std::atoi(val.c_str());
    } else if (key == "mqtt") {
      cfg->mqtt_enabled = std::atoi(val.c_str()) != 0 ? 1 : 0;
    } else if (key == "mqtt_host") {
      cfg->mqtt_host = val;
    } else if (key == "mqtt_port") {
      cfg->mqtt_port = std::atoi(val.c_str());
    } else if (key == "mqtt_client_id") {
      cfg->mqtt_client_id = val;
    } else if (key == "mqtt_topic_prefix") {
      cfg->mqtt_topic_prefix = val;
    } else if (key == "mqtt_keepalive") {
      cfg->mqtt_keepalive = std::atoi(val.c_str());
    } else {
      LOGW("%s:%d 未知配置项：%s", path.c_str(), lineno, key.c_str());
    }
  }
  return true;
}

void print_config(const Config& cfg) {
  LOGI("配置：db=%s listen=%s port=%d web_root=%s retention_days=%d verbose=%d",
       cfg.db_path.c_str(), cfg.listen.c_str(), cfg.port, cfg.web_root.c_str(),
       cfg.retention_days, cfg.verbose);
  if (cfg.mqtt_enabled) {
    LOGI("MQTT：%s:%d client_id=%s prefix=%s keepalive=%ds", cfg.mqtt_host.c_str(),
         cfg.mqtt_port, cfg.mqtt_client_id.c_str(), cfg.mqtt_topic_prefix.c_str(),
         cfg.mqtt_keepalive);
  } else {
    LOGI("MQTT：未启用");
  }
}
