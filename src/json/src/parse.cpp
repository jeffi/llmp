#include <llmp/json/json.hpp>

#include <stdexcept>

namespace llmp::json {

std::variant<Value, ParseError> parse(std::string_view /*text*/) {
  // NOTE(m0): stub throws; the real parse must never throw (fuzz req., json.md §2).
  throw std::logic_error("unimplemented: llmp::json::parse");
}

}  // namespace llmp::json
