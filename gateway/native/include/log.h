// 极简分级日志：时间戳 + 级别 + 模块名
#pragma once

namespace logx {

enum Level { kDebug = 0, kInfo, kWarn, kError };

void set_level(Level level);
Level level();

// 输出一行： "2026-12-04 08:45:00.123 [INFO ] msg"
void write(Level level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

}  // namespace logx

#define LOGD(...) logx::write(logx::kDebug, __VA_ARGS__)
#define LOGI(...) logx::write(logx::kInfo, __VA_ARGS__)
#define LOGW(...) logx::write(logx::kWarn, __VA_ARGS__)
#define LOGE(...) logx::write(logx::kError, __VA_ARGS__)
