#include <llmp/json/json.hpp>

#include <stdexcept>

namespace llmp::json {

bool is_volatile_key(std::string_view /*key*/) {
  throw std::logic_error("unimplemented: llmp::json::is_volatile_key");
}
std::optional<std::string> canonical_prompt(const Value& /*request_body*/) {
  throw std::logic_error("unimplemented: llmp::json::canonical_prompt");
}

}  // namespace llmp::json
