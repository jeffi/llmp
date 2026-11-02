#include <llmp/json/json.hpp>

#include <stdexcept>

namespace llmp::json {

std::string dump(const Value& /*v*/, bool /*pretty*/) {
  throw std::logic_error("unimplemented: llmp::json::dump");
}

}  // namespace llmp::json
