#include <llmp/http/message.hpp>

#include <stdexcept>
#include <utility>

namespace llmp::http {

std::string_view to_string(Method /*m*/) {
  throw std::logic_error("unimplemented: llmp::http::to_string");
}

void Headers::add(std::string /*name*/, std::string /*value*/) {
  throw std::logic_error("unimplemented: llmp::http::Headers::add");
}
bool Headers::set(std::string_view /*name*/, std::string /*value*/) {
  throw std::logic_error("unimplemented: llmp::http::Headers::set");
}
std::optional<std::string_view> Headers::get(std::string_view /*name*/) const {
  return std::nullopt;  // M0 safe default (real impl: case-insensitive lookup)
}
std::vector<std::pair<std::string, std::string>> Headers::all(std::string_view /*name*/) const {
  return {};
}
bool Headers::contains(std::string_view /*name*/) const { return false; }
void Headers::erase(std::string_view /*name*/) {
  throw std::logic_error("unimplemented: llmp::http::Headers::erase");
}
const std::vector<std::pair<std::string, std::string>>& Headers::vec() const {
  return fields_;
}

}  // namespace llmp::http
