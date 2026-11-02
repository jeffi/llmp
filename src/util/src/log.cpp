#include <llmp/util/log.hpp>

#include <stdexcept>

namespace llmp::util {

std::optional<LogLevel> parse_log_level(std::string_view /*text*/) {
  throw std::logic_error("unimplemented: llmp::util::parse_log_level");
}
void log_init(LogLevel /*level*/, std::string_view /*file_path*/, bool /*json*/) {
  throw std::logic_error("unimplemented: llmp::util::log_init");
}
void log(LogLevel /*level*/, std::string_view /*module*/, std::string_view /*msg*/) {
  throw std::logic_error("unimplemented: llmp::util::log");
}

}  // namespace llmp::util
