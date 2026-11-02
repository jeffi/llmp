#include <llmp/json/json.hpp>

#include <stdexcept>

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
}  // namespace

// constructors store args (M0 rule); semantics final per json.md §1.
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
int64_t Value::as_int(int64_t def) const { return is_int() ? i_ : def; }
double Value::as_double(double def) const { return type_ == Type::Double ? d_ : def; }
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
bool Value::has(std::string_view /*key*/) const {
  // M0 default; real impl searches obj_ (dup keys kept-last, json.md §2).
  return false;
}
const Value& Value::at(std::string_view /*key*/) const { return null_sentinel(); }
Value& Value::operator[](std::string_view /*key*/) {
  throw std::logic_error("unimplemented: llmp::json::Value::operator[]");
}
void Value::erase(std::string_view /*key*/) {
  throw std::logic_error("unimplemented: llmp::json::Value::erase");
}
const std::vector<std::pair<std::string, Value>>& Value::items() const {
  return type_ == Type::Object ? obj_ : empty_items();
}
const std::vector<Value>& Value::elems() const {
  return type_ == Type::Array ? arr_ : empty_elems();
}

}  // namespace llmp::json
