#include <llmp/json/json.hpp>

#include <cmath>
#include <utility>

namespace llmp::json {
namespace {
const Value& null_sentinel() {  // at()/items()/elems() safe defaults
  static const Value kNull;
  return kNull;
}
const std::vector<std::pair<std::string, Value>>& empty_items() {
  static const std::vector<std::pair<std::string, Value>> kEmpty;
  return kEmpty;
}
const std::vector<Value>& empty_elems() {
  static const std::vector<Value> kEmpty;
  return kEmpty;
}
// operator[] on a non-Object hands out this scratch slot: the caller's writes
// land on a throwaway Null and are discarded. Checked access, never UB
// (json.md §1); mutating a non-Object is a silent no-op.
Value& scratch() {
  static Value s;
  return s;
}
// Doubles that hold an exact integer within int64 range (json.md §1:
// as_int works on "Int or integral Double"). (double)INT64_MAX rounds up to
// 2^63, so the upper bound is exclusive.
bool integral_in_i64(double d) {
  double frac = 0.0;
  return std::modf(d, &frac) == 0.0 && !std::isnan(frac) &&
         d >= -9223372036854775808.0 && d < 9223372036854775808.0;
}
}  // namespace

Value::Value() = default;
Value::Value(bool b) : type_(Type::Bool), b_(b) {}
Value::Value(int64_t i) : type_(Type::Int), i_(i) {}
Value::Value(double d) : type_(Type::Double), d_(d) {}
Value::Value(std::string s) : type_(Type::String), s_(std::move(s)) {}

Value Value::array() { Value v; v.type_ = Type::Array; return v; }
Value Value::object() { Value v; v.type_ = Type::Object; return v; }

Value::Type Value::type() const { return type_; }
bool Value::is_null() const { return type_ == Type::Null; }
bool Value::is_bool() const { return type_ == Type::Bool; }
bool Value::is_int() const { return type_ == Type::Int; }
bool Value::is_number() const { return type_ == Type::Int || type_ == Type::Double; }
bool Value::is_string() const { return type_ == Type::String; }
bool Value::is_array() const { return type_ == Type::Array; }
bool Value::is_object() const { return type_ == Type::Object; }

bool Value::as_bool(bool def) const { return is_bool() ? b_ : def; }

int64_t Value::as_int(int64_t def) const {
  if (type_ == Type::Int) return i_;
  if (type_ == Type::Double && integral_in_i64(d_)) return static_cast<int64_t>(d_);
  return def;
}

double Value::as_double(double def) const {
  if (type_ == Type::Double) return d_;
  if (type_ == Type::Int) return static_cast<double>(i_);
  return def;
}

std::string_view Value::as_string(std::string_view def) const {
  return is_string() ? std::string_view{s_} : def;
}

size_t Value::size() const {
  if (type_ == Type::Array) return arr_.size();
  if (type_ == Type::Object) return obj_.size();
  return 0;
}

const Value& Value::at(size_t i) const {
  return (type_ == Type::Array && i < arr_.size()) ? arr_[i] : null_sentinel();
}

bool Value::has(std::string_view key) const {
  if (type_ != Type::Object) return false;
  for (const auto& kv : obj_)
    if (kv.first == key) return true;
  return false;
}

const Value& Value::at(std::string_view key) const {
  if (type_ == Type::Object)
    for (const auto& kv : obj_)
      if (kv.first == key) return kv.second;
  return null_sentinel();
}

Value& Value::operator[](std::string_view key) {
  if (type_ != Type::Object) return scratch();
  for (auto& kv : obj_)
    if (kv.first == key) return kv.second;
  obj_.emplace_back(std::string{key}, Value{});
  return obj_.back().second;
}

void Value::erase(std::string_view key) {
  if (type_ != Type::Object) return;
  for (auto it = obj_.begin(); it != obj_.end(); ++it) {
    if (it->first == key) {
      obj_.erase(it);
      return;  // parse keeps keys unique; first hit is the only one
    }
  }
}

const std::vector<std::pair<std::string, Value>>& Value::items() const {
  return type_ == Type::Object ? obj_ : empty_items();
}

const std::vector<Value>& Value::elems() const {
  return type_ == Type::Array ? arr_ : empty_elems();
}

}  // namespace llmp::json
