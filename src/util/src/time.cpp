#include <llmp/util/time.hpp>

#include <stdexcept>

namespace llmp::util {

Duration indefinite() { return Duration{-1}; }  // spec-pinned sentinel
bool is_indefinite(Duration d) { return d == indefinite(); }

TimePoint now() {
  throw std::logic_error("unimplemented: llmp::util::now");
}
std::string wall_clock_iso8601() {
  throw std::logic_error("unimplemented: llmp::util::wall_clock_iso8601");
}

}  // namespace llmp::util
