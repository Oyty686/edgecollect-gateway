#include "db.h"

#include <sys/stat.h>

#include <algorithm>
#include <cstring>

#include <sqlite3.h>

namespace {

bool exec(sqlite3* db, const char* sql, std::string* err) {
  char* msg = nullptr;
  if (sqlite3_exec(db, sql, nullptr, nullptr, &msg) != SQLITE_OK) {
    if (err) *err = msg ? msg : sqlite3_errmsg(db);
    sqlite3_free(msg);
    return false;
  }
  return true;
}

struct Stmt {
  sqlite3_stmt* p = nullptr;
  ~Stmt() { fin(); }
  void fin() {
    if (p) {
      sqlite3_finalize(p);
      p = nullptr;
    }
  }
  bool prep(sqlite3* db, const char* sql, std::string* err) {
    fin();
    if (sqlite3_prepare_v2(db, sql, -1, &p, nullptr) != SQLITE_OK) {
      if (err) *err = sqlite3_errmsg(db);
      return false;
    }
    return true;
  }
};

void bind_text(sqlite3_stmt* p, int idx, const std::string& v) {
  sqlite3_bind_text(p, idx, v.c_str(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
}

std::string col_text(sqlite3_stmt* p, int idx) {
  const unsigned char* t = sqlite3_column_text(p, idx);
  return t ? reinterpret_cast<const char*>(t) : "";
}

bool table_has_column(sqlite3* db, const char* table, const char* column) {
  std::string sql = std::string("PRAGMA table_info(") + table + ")";
  Stmt st;
  std::string err;
  if (!st.prep(db, sql.c_str(), &err)) return false;
  while (sqlite3_step(st.p) == SQLITE_ROW) {
    if (col_text(st.p, 1) == column) return true;
  }
  return false;
}

}  // namespace

Database::~Database() { close(); }

bool Database::open(const std::string& path, std::string* err) {
  path_ = path;
  if (sqlite3_open_v2(path.c_str(), &db_,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    if (err) *err = db_ ? sqlite3_errmsg(db_) : "无法打开数据库";
    if (db_) {
      sqlite3_close(db_);
      db_ = nullptr;
    }
    return false;
  }
  sqlite3_busy_timeout(db_, 5000);
  exec(db_, "PRAGMA journal_mode=WAL", nullptr);
  exec(db_, "PRAGMA synchronous=NORMAL", nullptr);
  exec(db_, "PRAGMA foreign_keys=ON", nullptr);
  return true;
}

void Database::close() {
  if (db_) {
    sqlite3_close(db_);
    db_ = nullptr;
  }
}

bool Database::init_schema(std::string* err) {
  if (!db_) {
    if (err) *err = "数据库未打开";
    return false;
  }
  // 旧版本 sample 表只有 (ts, device)；字段不同则改名留档
  {
    Stmt check;
    std::string e;
    if (check.prep(db_, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='sample'",
                   &e) &&
        sqlite3_step(check.p) == SQLITE_ROW && sqlite3_column_int(check.p, 0) > 0) {
      check.fin();
      if (!table_has_column(db_, "sample", "device_id")) {
        if (!exec(db_, "ALTER TABLE sample RENAME TO sample_legacy_v1", err)) return false;
      }
    }
  }

  const char* ddl =
      "CREATE TABLE IF NOT EXISTS meta (k TEXT PRIMARY KEY, v TEXT);"
      "CREATE TABLE IF NOT EXISTS device ("
      "  id TEXT PRIMARY KEY, name TEXT NOT NULL, driver TEXT NOT NULL,"
      "  transport TEXT NOT NULL DEFAULT 'serial', params TEXT NOT NULL DEFAULT '{}',"
      "  interval_ms INTEGER NOT NULL DEFAULT 1000, timeout_ms INTEGER NOT NULL DEFAULT 300,"
      "  retries INTEGER NOT NULL DEFAULT 1, enabled INTEGER NOT NULL DEFAULT 1,"
      "  created_at INTEGER NOT NULL DEFAULT 0, updated_at INTEGER NOT NULL DEFAULT 0);"
      "CREATE TABLE IF NOT EXISTS point ("
      "  device_id TEXT NOT NULL, key TEXT NOT NULL, label TEXT NOT NULL DEFAULT '',"
      "  unit TEXT NOT NULL DEFAULT '', type TEXT NOT NULL DEFAULT 'int16',"
      "  func INTEGER NOT NULL DEFAULT 3, addr INTEGER NOT NULL DEFAULT 0,"
      "  scale REAL NOT NULL DEFAULT 1, offset REAL NOT NULL DEFAULT 0,"
      "  PRIMARY KEY (device_id, key));"
      "CREATE TABLE IF NOT EXISTS sample ("
      "  ts INTEGER NOT NULL, device_id TEXT NOT NULL, point TEXT NOT NULL,"
      "  value REAL NOT NULL, PRIMARY KEY (ts, device_id, point)) WITHOUT ROWID;"
      "CREATE INDEX IF NOT EXISTS idx_sample_dpt ON sample(device_id, point, ts);"
      "CREATE TABLE IF NOT EXISTS device_status ("
      "  device_id TEXT PRIMARY KEY, online INTEGER NOT NULL DEFAULT 0,"
      "  last_seen INTEGER NOT NULL DEFAULT 0, rtt_ms INTEGER NOT NULL DEFAULT -1,"
      "  frames INTEGER NOT NULL DEFAULT 0, crc_errors INTEGER NOT NULL DEFAULT 0,"
      "  fail_count INTEGER NOT NULL DEFAULT 0, last_error TEXT NOT NULL DEFAULT '',"
      "  updated_at INTEGER NOT NULL DEFAULT 0);"
      "CREATE TABLE IF NOT EXISTS alarm ("
      "  id INTEGER PRIMARY KEY AUTOINCREMENT, ts INTEGER NOT NULL, device_id TEXT NOT NULL,"
      "  kind TEXT NOT NULL, message TEXT NOT NULL DEFAULT '');"
      "CREATE TABLE IF NOT EXISTS outbox ("
      "  id INTEGER PRIMARY KEY AUTOINCREMENT, ts INTEGER NOT NULL,"
      "  topic TEXT NOT NULL, payload TEXT NOT NULL);"
      "CREATE TABLE IF NOT EXISTS firmware_release ("
      "  id TEXT PRIMARY KEY, version INTEGER NOT NULL, size INTEGER NOT NULL,"
      "  crc32 INTEGER NOT NULL DEFAULT 0, path TEXT NOT NULL,"
      "  note TEXT NOT NULL DEFAULT '', created_at INTEGER NOT NULL DEFAULT 0);";
  if (!exec(db_, ddl, err)) return false;

  // 首次安装：写入一台默认设备，保证开箱可用
  bool has_seed = false;
  {
    Stmt seeded;
    std::string e;
    if (!seeded.prep(db_, "SELECT v FROM meta WHERE k='seeded'", &e)) return false;
    has_seed = sqlite3_step(seeded.p) == SQLITE_ROW;
  }
  if (!has_seed) {
    DeviceConfig dev;
    dev.id = "stm32-01";
    dev.name = "STM32 主控板";
    dev.driver = "modbus-rtu";
    dev.transport = "serial";
    dev.params = R"({"port":"/dev/serial0","baud":115200,"slave":1})";
    PointConfig p1;
    p1.key = "temp";
    p1.label = "温度";
    p1.unit = "°C";
    p1.type = "int16";
    p1.addr = 0;
    p1.scale = 0.1;
    PointConfig p2;
    p2.key = "adc";
    p2.label = "ADC 原始值";
    p2.type = "uint16";
    p2.addr = 1;
    PointConfig p3;
    p3.key = "uptime";
    p3.label = "运行时长";
    p3.unit = "s";
    p3.type = "uint32";
    p3.addr = 2;
    PointConfig p4;
    p4.key = "ver";
    p4.label = "固件版本";
    p4.type = "uint16";
    p4.addr = 6;
    p4.scale = 0.01;
    dev.points = {p1, p2, p3, p4};
    if (!upsert_device(dev, err)) return false;
    if (!exec(db_, "INSERT OR REPLACE INTO meta(k,v) VALUES('seeded','1')", err)) return false;
  }
  return true;
}

bool Database::load_devices(std::vector<DeviceConfig>* out, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  out->clear();
  Stmt st;
  if (!st.prep(db_,
               "SELECT id,name,driver,transport,params,interval_ms,timeout_ms,retries,enabled "
               "FROM device ORDER BY created_at, id",
               err)) {
    return false;
  }
  while (sqlite3_step(st.p) == SQLITE_ROW) {
    DeviceConfig d;
    d.id = col_text(st.p, 0);
    d.name = col_text(st.p, 1);
    d.driver = col_text(st.p, 2);
    d.transport = col_text(st.p, 3);
    d.params = col_text(st.p, 4);
    d.interval_ms = sqlite3_column_int(st.p, 5);
    d.timeout_ms = sqlite3_column_int(st.p, 6);
    d.retries = sqlite3_column_int(st.p, 7);
    d.enabled = sqlite3_column_int(st.p, 8) != 0;
    out->push_back(std::move(d));
  }

  Stmt ps;
  if (!ps.prep(db_,
               "SELECT device_id,key,label,unit,type,func,addr,scale,offset FROM point "
               "ORDER BY device_id, addr",
               err)) {
    return false;
  }
  while (sqlite3_step(ps.p) == SQLITE_ROW) {
    const std::string dev = col_text(ps.p, 0);
    for (auto& d : *out) {
      if (d.id != dev) continue;
      PointConfig p;
      p.key = col_text(ps.p, 1);
      p.label = col_text(ps.p, 2);
      p.unit = col_text(ps.p, 3);
      p.type = col_text(ps.p, 4);
      p.func = sqlite3_column_int(ps.p, 5);
      p.addr = sqlite3_column_int(ps.p, 6);
      p.scale = sqlite3_column_double(ps.p, 7);
      p.offset = sqlite3_column_double(ps.p, 8);
      d.points.push_back(std::move(p));
      break;
    }
  }
  return true;
}

bool Database::upsert_locked(const DeviceConfig& dev, std::string* err) {
  Stmt up;
  if (!up.prep(db_,
               "INSERT INTO device(id,name,driver,transport,params,interval_ms,timeout_ms,"
               "retries,enabled,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?) "
               "ON CONFLICT(id) DO UPDATE SET name=excluded.name,driver=excluded.driver,"
               "transport=excluded.transport,params=excluded.params,"
               "interval_ms=excluded.interval_ms,timeout_ms=excluded.timeout_ms,"
               "retries=excluded.retries,enabled=excluded.enabled,updated_at=excluded.updated_at",
               err)) {
    return false;
  }
  const int64_t now = now_ms();
  bind_text(up.p, 1, dev.id);
  bind_text(up.p, 2, dev.name);
  bind_text(up.p, 3, dev.driver);
  bind_text(up.p, 4, dev.transport);
  bind_text(up.p, 5, dev.params);
  sqlite3_bind_int(up.p, 6, dev.interval_ms);
  sqlite3_bind_int(up.p, 7, dev.timeout_ms);
  sqlite3_bind_int(up.p, 8, dev.retries);
  sqlite3_bind_int(up.p, 9, dev.enabled ? 1 : 0);
  sqlite3_bind_int64(up.p, 10, now);
  sqlite3_bind_int64(up.p, 11, now);
  if (sqlite3_step(up.p) != SQLITE_DONE) {
    if (err) *err = sqlite3_errmsg(db_);
    return false;
  }
  up.fin();

  Stmt del;
  if (!del.prep(db_, "DELETE FROM point WHERE device_id=?", err)) return false;
  bind_text(del.p, 1, dev.id);
  sqlite3_step(del.p);
  del.fin();

  for (const auto& p : dev.points) {
    Stmt ins;
    if (!ins.prep(db_,
                  "INSERT INTO point(device_id,key,label,unit,type,func,addr,scale,offset) "
                  "VALUES(?,?,?,?,?,?,?,?,?)",
                  err)) {
      return false;
    }
    bind_text(ins.p, 1, dev.id);
    bind_text(ins.p, 2, p.key);
    bind_text(ins.p, 3, p.label);
    bind_text(ins.p, 4, p.unit);
    bind_text(ins.p, 5, p.type);
    sqlite3_bind_int(ins.p, 6, p.func);
    sqlite3_bind_int(ins.p, 7, p.addr);
    sqlite3_bind_double(ins.p, 8, p.scale);
    sqlite3_bind_double(ins.p, 9, p.offset);
    if (sqlite3_step(ins.p) != SQLITE_DONE) {
      if (err) *err = sqlite3_errmsg(db_);
      return false;
    }
  }
  return true;
}

bool Database::upsert_device(const DeviceConfig& dev, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!exec(db_, "BEGIN IMMEDIATE", err)) return false;
  if (!upsert_locked(dev, err)) {
    exec(db_, "ROLLBACK", nullptr);
    return false;
  }
  return exec(db_, "COMMIT", err);
}

bool Database::replace_devices(const std::vector<DeviceConfig>& devs, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!exec(db_, "BEGIN IMMEDIATE", err)) return false;
  for (const char* sql : {"DELETE FROM point", "DELETE FROM device", "DELETE FROM device_status"}) {
    if (!exec(db_, sql, err)) {
      exec(db_, "ROLLBACK", nullptr);
      return false;
    }
  }
  for (const auto& dev : devs) {
    if (!upsert_locked(dev, err)) {
      exec(db_, "ROLLBACK", nullptr);
      return false;
    }
  }
  return exec(db_, "COMMIT", err);
}

bool Database::delete_device(const std::string& id, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!exec(db_, "BEGIN IMMEDIATE", err)) return false;
  for (const char* sql : {"DELETE FROM point WHERE device_id=?",
                          "DELETE FROM device WHERE id=?",
                          "DELETE FROM device_status WHERE device_id=?"}) {
    Stmt st;
    if (!st.prep(db_, sql, err)) {
      exec(db_, "ROLLBACK", nullptr);
      return false;
    }
    bind_text(st.p, 1, id);
    sqlite3_step(st.p);
  }
  return exec(db_, "COMMIT", err);
}

int64_t Database::device_count(std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  Stmt st;
  if (!st.prep(db_, "SELECT count(*) FROM device", err)) return -1;
  return sqlite3_step(st.p) == SQLITE_ROW ? sqlite3_column_int64(st.p, 0) : -1;
}

bool Database::insert_batch(const std::vector<Sample>& batch, std::string* err) {
  if (batch.empty()) return true;
  std::lock_guard<std::mutex> lock(mu_);
  if (!exec(db_, "BEGIN IMMEDIATE", err)) return false;
  Stmt ins;
  if (!ins.prep(db_, "INSERT OR REPLACE INTO sample(ts,device_id,point,value) VALUES(?,?,?,?)",
                err)) {
    exec(db_, "ROLLBACK", nullptr);
    return false;
  }
  for (const auto& s : batch) {
    sqlite3_reset(ins.p);
    sqlite3_bind_int64(ins.p, 1, s.ts);
    bind_text(ins.p, 2, s.device);
    bind_text(ins.p, 3, s.point);
    sqlite3_bind_double(ins.p, 4, s.value);
    if (sqlite3_step(ins.p) != SQLITE_DONE) {
      if (err) *err = sqlite3_errmsg(db_);
      exec(db_, "ROLLBACK", nullptr);
      return false;
    }
  }
  return exec(db_, "COMMIT", err);
}

bool Database::update_device_status(const DeviceLatest& st, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  Stmt ins;
  if (!ins.prep(db_,
                "INSERT OR REPLACE INTO device_status(device_id,online,last_seen,rtt_ms,frames,"
                "crc_errors,fail_count,last_error,updated_at) VALUES(?,?,?,?,?,?,?,?,?)",
                err)) {
    return false;
  }
  bind_text(ins.p, 1, st.id);
  sqlite3_bind_int(ins.p, 2, st.online ? 1 : 0);
  sqlite3_bind_int64(ins.p, 3, st.last_seen);
  sqlite3_bind_int(ins.p, 4, st.rtt_ms);
  sqlite3_bind_int(ins.p, 5, static_cast<int>(st.frames));
  sqlite3_bind_int(ins.p, 6, static_cast<int>(st.crc_errors));
  sqlite3_bind_int(ins.p, 7, static_cast<int>(st.fail_count));
  bind_text(ins.p, 8, st.last_error);
  sqlite3_bind_int64(ins.p, 9, now_ms());
  if (sqlite3_step(ins.p) != SQLITE_DONE) {
    if (err) *err = sqlite3_errmsg(db_);
    return false;
  }
  return true;
}

bool Database::query_series(const std::string& device, const std::string& point, int64_t from,
                            int64_t to, int limit, std::vector<Sample>* out, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  out->clear();
  Stmt st;
  if (!st.prep(db_,
               "SELECT ts,device_id,point,value FROM sample "
               "WHERE device_id=? AND point=? AND ts>=? AND ts<=? ORDER BY ts DESC LIMIT ?",
               err)) {
    return false;
  }
  bind_text(st.p, 1, device);
  bind_text(st.p, 2, point);
  sqlite3_bind_int64(st.p, 3, from);
  sqlite3_bind_int64(st.p, 4, to);
  sqlite3_bind_int(st.p, 5, limit);
  while (sqlite3_step(st.p) == SQLITE_ROW) {
    Sample s;
    s.ts = sqlite3_column_int64(st.p, 0);
    s.device = col_text(st.p, 1);
    s.point = col_text(st.p, 2);
    s.value = sqlite3_column_double(st.p, 3);
    out->push_back(s);
  }
  std::reverse(out->begin(), out->end());
  return true;
}

bool Database::latest_values(std::vector<DeviceLatest>* out, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  out->clear();
  Stmt all;
  if (!all.prep(db_, "SELECT id FROM device ORDER BY created_at, id", err)) return false;
  while (sqlite3_step(all.p) == SQLITE_ROW) {
    DeviceLatest d;
    d.id = col_text(all.p, 0);
    out->push_back(std::move(d));
  }
  all.fin();

  Stmt st;
  if (!st.prep(db_,
               "SELECT s.device_id,s.point,s.value,s.ts FROM sample s JOIN "
               "(SELECT device_id,point,MAX(ts) AS mts FROM sample GROUP BY device_id,point) m "
               "ON s.device_id=m.device_id AND s.point=m.point AND s.ts=m.mts",
               err)) {
    return false;
  }
  while (sqlite3_step(st.p) == SQLITE_ROW) {
    const std::string dev = col_text(st.p, 0);
    for (auto& d : *out) {
      if (d.id != dev) continue;
      d.values[col_text(st.p, 1)] = sqlite3_column_double(st.p, 2);
      const int64_t ts = sqlite3_column_int64(st.p, 3);
      if (ts > d.last_seen) d.last_seen = ts;
      break;
    }
  }
  return true;
}

int64_t Database::count_samples(std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  Stmt st;
  if (!st.prep(db_, "SELECT count(*) FROM sample", err)) return -1;
  return sqlite3_step(st.p) == SQLITE_ROW ? sqlite3_column_int64(st.p, 0) : -1;
}

int64_t Database::max_ts(std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  Stmt st;
  if (!st.prep(db_, "SELECT COALESCE(MAX(ts),0) FROM sample", err)) return 0;
  return sqlite3_step(st.p) == SQLITE_ROW ? sqlite3_column_int64(st.p, 0) : 0;
}

int64_t Database::prune_before(int64_t ts, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  Stmt st;
  if (!st.prep(db_, "DELETE FROM sample WHERE ts < ?", err)) return -1;
  sqlite3_bind_int64(st.p, 1, ts);
  if (sqlite3_step(st.p) != SQLITE_DONE) {
    if (err) *err = sqlite3_errmsg(db_);
    return -1;
  }
  return sqlite3_changes(db_);
}

bool Database::checkpoint(std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  return exec(db_, "PRAGMA wal_checkpoint(TRUNCATE)", err);
}

// ---- MQTT outbox ----

bool Database::outbox_push(const std::vector<OutboxMsg>& msgs, std::string* err) {
  if (msgs.empty()) return true;
  std::lock_guard<std::mutex> lock(mu_);
  if (!exec(db_, "BEGIN IMMEDIATE", err)) return false;
  Stmt ins;
  if (!ins.prep(db_, "INSERT INTO outbox(ts,topic,payload) VALUES(?,?,?)", err)) {
    exec(db_, "ROLLBACK", nullptr);
    return false;
  }
  for (const auto& m : msgs) {
    sqlite3_reset(ins.p);
    sqlite3_bind_int64(ins.p, 1, m.ts);
    bind_text(ins.p, 2, m.topic);
    bind_text(ins.p, 3, m.payload);
    if (sqlite3_step(ins.p) != SQLITE_DONE) {
      if (err) *err = sqlite3_errmsg(db_);
      exec(db_, "ROLLBACK", nullptr);
      return false;
    }
  }
  return exec(db_, "COMMIT", err);
}

bool Database::outbox_pop(int limit, std::vector<OutboxMsg>* out, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  Stmt st;
  if (!st.prep(db_, "SELECT id,ts,topic,payload FROM outbox ORDER BY id LIMIT ?", err))
    return false;
  sqlite3_bind_int(st.p, 1, limit <= 0 ? 100 : limit);
  out->clear();
  while (sqlite3_step(st.p) == SQLITE_ROW) {
    OutboxMsg m;
    m.id = sqlite3_column_int64(st.p, 0);
    m.ts = sqlite3_column_int64(st.p, 1);
    m.topic = col_text(st.p, 2);
    m.payload = col_text(st.p, 3);
    out->push_back(std::move(m));
  }
  return true;
}

bool Database::outbox_delete(const std::vector<int64_t>& ids, std::string* err) {
  if (ids.empty()) return true;
  std::lock_guard<std::mutex> lock(mu_);
  if (!exec(db_, "BEGIN IMMEDIATE", err)) return false;
  Stmt del;
  if (!del.prep(db_, "DELETE FROM outbox WHERE id=?", err)) {
    exec(db_, "ROLLBACK", nullptr);
    return false;
  }
  for (int64_t id : ids) {
    sqlite3_reset(del.p);
    sqlite3_bind_int64(del.p, 1, id);
    if (sqlite3_step(del.p) != SQLITE_DONE) {
      if (err) *err = sqlite3_errmsg(db_);
      exec(db_, "ROLLBACK", nullptr);
      return false;
    }
  }
  return exec(db_, "COMMIT", err);
}

int64_t Database::outbox_count(std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  Stmt st;
  if (!st.prep(db_, "SELECT count(*) FROM outbox", err)) return -1;
  return sqlite3_step(st.p) == SQLITE_ROW ? sqlite3_column_int64(st.p, 0) : -1;
}

bool Database::integrity_check(std::string* result, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  Stmt st;
  if (!st.prep(db_, "PRAGMA integrity_check", err)) return false;
  if (sqlite3_step(st.p) == SQLITE_ROW) *result = col_text(st.p, 0);
  return true;
}

// ---- 固件库（版本回溯 / 检查更新）----

bool Database::firmware_save(const FirmwareRelease& rel, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  Stmt st;
  if (!st.prep(db_,
               "INSERT OR REPLACE INTO firmware_release"
               "(id, version, size, crc32, path, note, created_at) VALUES(?,?,?,?,?,?,?)",
               err)) {
    return false;
  }
  sqlite3_bind_text(st.p, 1, rel.id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st.p, 2, rel.version);
  sqlite3_bind_int64(st.p, 3, rel.size);
  sqlite3_bind_int64(st.p, 4, rel.crc32);
  sqlite3_bind_text(st.p, 5, rel.path.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st.p, 6, rel.note.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st.p, 7, rel.created_at);
  if (sqlite3_step(st.p) != SQLITE_DONE) {
    if (err) *err = sqlite3_errmsg(db_);
    return false;
  }
  return true;
}

bool Database::firmware_list(std::vector<FirmwareRelease>* out, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  Stmt st;
  if (!st.prep(db_,
               "SELECT id, version, size, crc32, path, note, created_at"
               " FROM firmware_release ORDER BY version DESC",
               err)) {
    return false;
  }
  while (sqlite3_step(st.p) == SQLITE_ROW) {
    FirmwareRelease r;
    r.id = col_text(st.p, 0);
    r.version = sqlite3_column_int(st.p, 1);
    r.size = sqlite3_column_int64(st.p, 2);
    r.crc32 = static_cast<uint32_t>(sqlite3_column_int64(st.p, 3));
    r.path = col_text(st.p, 4);
    r.note = col_text(st.p, 5);
    r.created_at = sqlite3_column_int64(st.p, 6);
    out->push_back(r);
  }
  return true;
}

bool Database::firmware_get(const std::string& id, FirmwareRelease* out, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  Stmt st;
  if (!st.prep(db_,
               "SELECT id, version, size, crc32, path, note, created_at"
               " FROM firmware_release WHERE id=?",
               err)) {
    return false;
  }
  sqlite3_bind_text(st.p, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  if (sqlite3_step(st.p) != SQLITE_ROW) return false;
  out->id = col_text(st.p, 0);
  out->version = sqlite3_column_int(st.p, 1);
  out->size = sqlite3_column_int64(st.p, 2);
  out->crc32 = static_cast<uint32_t>(sqlite3_column_int64(st.p, 3));
  out->path = col_text(st.p, 4);
  out->note = col_text(st.p, 5);
  out->created_at = sqlite3_column_int64(st.p, 6);
  return true;
}

int64_t Database::db_bytes() const {
  int64_t total = 0;
  for (const char* suffix : {"", "-wal"}) {
    struct stat sb;
    const std::string p = path_ + suffix;
    if (::stat(p.c_str(), &sb) == 0) total += static_cast<int64_t>(sb.st_size);
  }
  return total;
}
