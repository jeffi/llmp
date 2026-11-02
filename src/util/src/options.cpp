#include <llmp/util/options.hpp>

#include <stdexcept>

namespace llmp::util {

std::string validate(const Options& /*opts*/) {
  throw std::logic_error("unimplemented: llmp::util::validate");
}

}  // namespace llmp::util
