#include <llmp/core/digest.hpp>

#include <stdexcept>

namespace llmp::core {

PromptDigest make_digest(const json::Value& /*body*/, size_t /*prefix_block*/) {
  throw std::logic_error("unimplemented: llmp::core::make_digest");
}
std::string session_id_for_digest(const PromptDigest& /*digest*/) {
  throw std::logic_error("unimplemented: llmp::core::session_id_for_digest");
}

}  // namespace llmp::core
