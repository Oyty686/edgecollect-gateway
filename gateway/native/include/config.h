// 进程级配置：从 INI 读取，命令行可覆盖。
#pragma once

#include <string>

#include "types.h"

// 读取 ini（缺失返回 false 并写 err；文件不存在视为错误）。
bool load_config(const std::string& path, Config* cfg, std::string* err);

// 解析 "host:port" 形式的监听地址；失败返回 false。
bool split_listen(const std::string& listen, std::string* host, int* port);

void print_config(const Config& cfg);
