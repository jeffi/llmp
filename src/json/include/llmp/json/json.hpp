#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace llmp::json {

class Value {
 public:
  enum class Type { Null, Bool, Int, Double, String, Array, Object };
  // construction
  Value();                                   // Null
  Value(bool); Value(int64_t); Value(double); Value(std::string);
  static Value array(); static Value object();

  Type type() const;
  // is_number() == Int || Double (json.md §1 shorthand expanded)
  bool is_null() const;
  bool is_bool() const;
  bool is_int() const;
  bool is_number() const;
  bool is_string() const;
  bool is_array() const;
  bool is_object() const;
  // access (checked; never UB): as_* return std::optional or defaults
  bool                as_bool  (bool def = false) const;
  int64_t             as_int   (int64_t def = 0) const;    // Int or integral Double
  double              as_double(double def = 0.0) const;
  std::string_view    as_string(std::string_view def = {}) const;
  // arrays
  size_t size() const;                        // array/object element count
  const Value& at(size_t i) const;            // Null sentinel if OOB
  // objects — insertion-ordered (dump preserves insertion order)
  bool has(std::string_view key) const;
  const Value& at(std::string_view key) const;// Null sentinel if missing
  Value& operator[](std::string_view key);    // creates (Object only)
  void erase(std::string_view key);
  // iteration
  const std::vector<std::pair<std::string, Value>>& items() const; // Object
  const std::vector<Value>& elems() const;                          // Array

 private:
  // NOTE(m0): storage shape is implementation freedom; flat members keep the
  // stub dead-simple (real impl may switch to a variant).
  Type type_ = Type::Null;
  bool b_ = false;
  int64_t i_ = 0;
  double d_ = 0.0;
  std::string s_;
  std::vector<Value> arr_;
  std::vector<std::pair<std::string, Value>> obj_;
};

struct ParseError { size_t offset; std::string message; };
// Strict RFC 8259. Rejects: trailing garbage, NaN/Infinity, bare CR, invalid
// UTF-8, nesting > 128. Duplicate object keys: KEPT-LAST with a debug log.
// Throws nothing on any input (fuzz requirement).
std::variant<Value, ParseError> parse(std::string_view text);

// Serializer: compact, spec-escaped, valid UTF-8 enforced (invalid sequences
// replaced U+FFFD).
std::string dump(const Value&, bool pretty = false);

// ---- domain helpers (live here so core/proxy share them) ----
// Volatile (non-cache-affecting) request keys per llmp-spec §6.1:
bool is_volatile_key(std::string_view);            // "stream", "temperature", ...
// Canonical cache text per llmp-spec §6.1 (blacklist semantics, parse-order
// keys, 0x00–0x05 separators; nullopt for: body not a JSON object; chat body
// without a `messages` array; completions body without `prompt`).
std::optional<std::string> canonical_prompt(const Value& request_body);

}  // namespace llmp::json
