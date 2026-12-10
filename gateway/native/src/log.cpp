#include "log.h"

#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <sys/time.h>

namespace logx {
namespace {

Level g_level = kInfo;
std::mutex g_mutex;

const char* level_name(Level l) {
  switch (l) {
    case kDebug: return "DEBUG";
    case kInfo: return "INFO ";
    case kWarn: return "WARN ";
    case kError: return "ERROR";
  }
  return "?????";
}

}  // namespace

void set_level(Level level) { g_level = level; }
Level level() { return g_level; }

void write(Level l, const char* fmt, ...) {
  if (l < g_level) return;

  timeval tv{};
  gettimeofday(&tv, nullptr);
  tm tm_buf{};
  localtime_r(&tv.tv_sec, &tm_buf);

  std::lock_guard<std::mutex> lock(g_mutex);
  std::fprintf(stderr, "%04d-%02d-%02d %02d:%02d:%02d.%03ld [%s] ",
               tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
               tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec,
               static_cast<long>(tv.tv_usec / 1000), level_name(l));

  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(stderr, fmt, ap);
  va_end(ap);

  std::fputc('\n', stderr);
  std::fflush(stderr);
}

}  // namespace logx
