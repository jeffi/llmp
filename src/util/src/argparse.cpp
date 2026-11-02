#include <llmp/util/argparse.hpp>

#include <stdexcept>

namespace llmp::util {

ParseResult parse_args(int /*argc*/, char** /*argv*/, const Options& /*base*/) {
  throw std::logic_error("unimplemented: llmp::util::parse_args");
}
std::optional<BackendOpt> parse_backend_spec(std::string_view /*spec*/) {
  throw std::logic_error("unimplemented: llmp::util::parse_backend_spec");
}

}  // namespace llmp::util
