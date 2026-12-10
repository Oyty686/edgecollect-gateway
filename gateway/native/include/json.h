// 极简 JSON：解析 + 序列化（设备配置 / REST 请求体用，无第三方依赖）
#pragma once

#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace json {

class Value {
 public:
  enum Type { kNull, kBool, kNumber, kString, kArray, kObject };

  Value() = default;
  Value(bool v) : type_(kBool), b_(v) {}
  Value(int v) : type_(kNumber), n_(v) {}
  Value(int64_t v) : type_(kNumber), n_(static_cast<double>(v)) {}
  Value(double v) : type_(kNumber), n_(v) {}
  Value(const char* s) : type_(kString), s_(s) {}
  Value(std::string s) : type_(kString), s_(std::move(s)) {}

  static Value array() { Value v; v.type_ = kArray; return v; }
  static Value object() { Value v; v.type_ = kObject; return v; }

  Type type() const { return type_; }
  bool is_null() const { return type_ == kNull; }
  bool is_bool() const { return type_ == kBool; }
  bool is_number() const { return type_ == kNumber; }
  bool is_string() const { return type_ == kString; }
  bool is_array() const { return type_ == kArray; }
  bool is_object() const { return type_ == kObject; }

  bool as_bool(bool def = false) const { return type_ == kBool ? b_ : def; }
  double as_double(double def = 0) const { return type_ == kNumber ? n_ : def; }
  int64_t as_int(int64_t def = 0) const {
    return type_ == kNumber ? static_cast<int64_t>(n_) : def;
  }
  const std::string& as_string() const {
    static const std::string kEmpty;
    return type_ == kString ? s_ : kEmpty;
  }
  std::string as_string(const std::string& def) const {
    return type_ == kString ? s_ : def;
  }

  // object 访问；不存在时返回静态 null
  const Value& operator[](const std::string& key) const;
  Value& operator[](const std::string& key) { return obj_[key]; }
  bool has(const std::string& key) const { return obj_.find(key) != obj_.end(); }
  const std::map<std::string, Value>& items() const { return obj_; }

  // array
  void push(const Value& v) { arr_.push_back(v); }
  size_t size() const { return type_ == kArray ? arr_.size() : obj_.size(); }
  const Value& at(size_t i) const;
  const std::vector<Value>& elements() const { return arr_; }

  std::string dump() const;

 private:
  void dump_to(std::string* out) const;

  Type type_ = kNull;
  bool b_ = false;
  double n_ = 0;
  std::string s_;
  std::vector<Value> arr_;
  std::map<std::string, Value> obj_;
};

// 解析失败时返回 false 并写 err（含偏移位置）
bool parse(const std::string& text, Value* out, std::string* err);

}  // namespace json
