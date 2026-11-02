#include <llmp/util/str.hpp>

#include <stdexcept>

namespace llmp::util {

std::string_view trim(std::string_view /*s*/) {
  throw std::logic_error("unimplemented: llmp::util::trim");
}
std::vector<std::string_view> split(std::string_view /*s*/, char /*sep*/) {
  throw std::logic_error("unimplemented: llmp::util::split");
}
bool iequals(std::string_view /*a*/, std::string_view /*b*/) {
  throw std::logic_error("unimplemented: llmp::util::iequals");
}
bool starts_with_ic(std::string_view /*s*/, std::string_view /*prefix*/) {
  throw std::logic_error("unimplemented: llmp::util::starts_with_ic");
}
bool ends_with_ic(std::string_view /*s*/, std::string_view /*suffix*/) {
  throw std::logic_error("unimplemented: llmp::util::ends_with_ic");
}
std::string to_lower(std::string_view /*s*/) {
  throw std::logic_error("unimplemented: llmp::util::to_lower");
}
std::string percent_decode(std::string_view /*s*/) {
  throw std::logic_error("unimplemented: llmp::util::percent_decode");
}
bool parse_bool(std::string_view /*s*/) {
  throw std::logic_error("unimplemented: llmp::util::parse_bool");
}
bool parse_duration(std::string_view /*s*/, Duration& /*out*/) {
  throw std::logic_error("unimplemented: llmp::util::parse_duration");
}
bool parse_size(std::string_view /*s*/, uint64_t& /*out*/) {
  throw std::logic_error("unimplemented: llmp::util::parse_size");
}

}  // namespace llmp::util
