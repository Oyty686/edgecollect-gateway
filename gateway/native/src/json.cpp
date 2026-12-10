#include "json.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace json {
namespace {

const Value& null_value() {
  static const Value kNull;
  return kNull;
}

void append_utf8(std::string* out, uint32_t cp) {
  if (cp <= 0x7F) {
    out->push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

struct Parser {
  const std::string& text;
  size_t pos = 0;
  std::string* err;

  bool fail(const std::string& msg) {
    *err = msg + "（偏移 " + std::to_string(pos) + "）";
    return false;
  }

  void skip_ws() {
    while (pos < text.size()) {
      const char c = text[pos];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        ++pos;
      } else {
        break;
      }
    }
  }

  bool parse_value(Value* out) {
    skip_ws();
    if (pos >= text.size()) return fail("意外的结尾");
    const char c = text[pos];
    if (c == '{') return parse_object(out);
    if (c == '[') return parse_array(out);
    if (c == '"') {
      std::string s;
      if (!parse_string(&s)) return false;
      *out = Value(std::move(s));
      return true;
    }
    if (c == 't') {
      if (text.compare(pos, 4, "true") == 0) { pos += 4; *out = Value(true); return true; }
      return fail("非法字面量");
    }
    if (c == 'f') {
      if (text.compare(pos, 5, "false") == 0) { pos += 5; *out = Value(false); return true; }
      return fail("非法字面量");
    }
    if (c == 'n') {
      if (text.compare(pos, 4, "null") == 0) { pos += 4; *out = Value(); return true; }
      return fail("非法字面量");
    }
    return parse_number(out);
  }

  bool parse_number(Value* out) {
    const size_t start = pos;
    while (pos < text.size()) {
      const char c = text[pos];
      if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E') {
        ++pos;
      } else {
        break;
      }
    }
    if (pos == start) return fail("非法的值");
    const std::string num = text.substr(start, pos - start);
    char* end = nullptr;
    const double v = std::strtod(num.c_str(), &end);
    if (end == nullptr || *end != '\0') return fail("非法数字");
    *out = Value(v);
    return true;
  }

  bool parse_string(std::string* out) {
    if (pos >= text.size() || text[pos] != '"') return fail("期望字符串");
    ++pos;
    out->clear();
    while (pos < text.size()) {
      const char c = text[pos++];
      if (c == '"') return true;
      if (c != '\\') {
        out->push_back(c);
        continue;
      }
      if (pos >= text.size()) return fail("字符串未闭合");
      const char esc = text[pos++];
      switch (esc) {
        case '"': out->push_back('"'); break;
        case '\\': out->push_back('\\'); break;
        case '/': out->push_back('/'); break;
        case 'b': out->push_back('\b'); break;
        case 'f': out->push_back('\f'); break;
        case 'n': out->push_back('\n'); break;
        case 'r': out->push_back('\r'); break;
        case 't': out->push_back('\t'); break;
        case 'u': {
          if (pos + 4 > text.size()) return fail("\\u 转义不完整");
          uint32_t cp = 0;
          for (int k = 0; k < 4; ++k) {
            const int h = hex_digit(text[pos + k]);
            if (h < 0) return fail("\\u 转义非法");
            cp = (cp << 4) | static_cast<uint32_t>(h);
          }
          pos += 4;
          if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= text.size() &&
              text[pos] == '\\' && text[pos + 1] == 'u') {
            uint32_t lo = 0;
            bool ok = true;
            for (int k = 0; k < 4; ++k) {
              const int h = hex_digit(text[pos + 2 + k]);
              if (h < 0) { ok = false; break; }
              lo = (lo << 4) | static_cast<uint32_t>(h);
            }
            if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
              pos += 6;
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            }
          }
          append_utf8(out, cp);
          break;
        }
        default:
          return fail("未知转义");
      }
    }
    return fail("字符串未闭合");
  }

  bool parse_array(Value* out) {
    ++pos;  // [
    Value arr = Value::array();
    skip_ws();
    if (pos < text.size() && text[pos] == ']') {
      ++pos;
      *out = std::move(arr);
      return true;
    }
    while (true) {
      Value item;
      if (!parse_value(&item)) return false;
      arr.push(item);
      skip_ws();
      if (pos >= text.size()) return fail("数组未闭合");
      if (text[pos] == ',') { ++pos; continue; }
      if (text[pos] == ']') { ++pos; break; }
      return fail("数组内期望 , 或 ]");
    }
    *out = std::move(arr);
    return true;
  }

  bool parse_object(Value* out) {
    ++pos;  // {
    Value obj = Value::object();
    skip_ws();
    if (pos < text.size() && text[pos] == '}') {
      ++pos;
      *out = std::move(obj);
      return true;
    }
    while (true) {
      skip_ws();
      std::string key;
      if (!parse_string(&key)) return false;
      skip_ws();
      if (pos >= text.size() || text[pos] != ':') return fail("对象内期望 :");
      ++pos;
      Value val;
      if (!parse_value(&val)) return false;
      obj[key] = std::move(val);
      skip_ws();
      if (pos >= text.size()) return fail("对象未闭合");
      if (text[pos] == ',') { ++pos; continue; }
      if (text[pos] == '}') { ++pos; break; }
      return fail("对象内期望 , 或 }");
    }
    *out = std::move(obj);
    return true;
  }
};

}  // namespace

const Value& Value::operator[](const std::string& key) const {
  if (type_ != kObject) return null_value();
  auto it = obj_.find(key);
  return it == obj_.end() ? null_value() : it->second;
}

const Value& Value::at(size_t index) const {
  static const Value kNull;
  if (type_ != kArray || index >= arr_.size()) return kNull;
  return arr_[index];
}

std::string Value::dump() const {
  std::string out;
  out.reserve(128);
  dump_to(&out);
  return out;
}

void Value::dump_to(std::string* out) const {
  switch (type_) {
    case kNull: out->append("null"); break;
    case kBool: out->append(b_ ? "true" : "false"); break;
    case kNumber: {
      if (std::isfinite(n_) && n_ == static_cast<double>(static_cast<int64_t>(n_)) &&
          std::fabs(n_) < 9.0e15) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(n_));
        out->append(buf);
      } else {
        char buf[40];
        std::snprintf(buf, sizeof(buf), "%.10g", n_);
        out->append(buf);
      }
      break;
    }
    case kString: {
      out->push_back('"');
      for (unsigned char c : s_) {
        switch (c) {
          case '"': out->append("\\\""); break;
          case '\\': out->append("\\\\"); break;
          case '\n': out->append("\\n"); break;
          case '\r': out->append("\\r"); break;
          case '\t': out->append("\\t"); break;
          default:
            if (c < 0x20) {
              char buf[8];
              std::snprintf(buf, sizeof(buf), "\\u%04x", c);
              out->append(buf);
            } else {
              out->push_back(static_cast<char>(c));
            }
        }
      }
      out->push_back('"');
      break;
    }
    case kArray: {
      out->push_back('[');
      for (size_t i = 0; i < arr_.size(); ++i) {
        if (i) out->push_back(',');
        arr_[i].dump_to(out);
      }
      out->push_back(']');
      break;
    }
    case kObject: {
      out->push_back('{');
      bool first = true;
      for (const auto& kv : obj_) {
        if (!first) out->push_back(',');
        first = false;
        Value(kv.first).dump_to(out);
        out->push_back(':');
        kv.second.dump_to(out);
      }
      out->push_back('}');
      break;
    }
  }
}

bool parse(const std::string& text, Value* out, std::string* err) {
  Parser p{text, 0, err};
  Value v;
  if (!p.parse_value(&v)) return false;
  p.skip_ws();
  if (p.pos != text.size()) {
    *err = "JSON 结尾有多余内容（偏移 " + std::to_string(p.pos) + "）";
    return false;
  }
  *out = std::move(v);
  return true;
}

}  // namespace json
