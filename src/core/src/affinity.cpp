#include <llmp/core/affinity.hpp>

#include <stdexcept>
#include <utility>

namespace llmp::core {

AffinityIndex::AffinityIndex(Config /*cfg*/, status::StatusSink* /*sink*/,
                             EvictSink /*evict*/) {}

void AffinityIndex::index(std::string_view /*session_id*/, const PromptDigest& /*d*/,
                          BackendId /*backend*/, util::TimePoint /*now*/) {
  throw std::logic_error("unimplemented: llmp::core::AffinityIndex::index");
}
std::optional<AffinityIndex::Hit> AffinityIndex::resolve(const PromptDigest& /*d*/,
                                                         util::TimePoint /*now*/) {
  throw std::logic_error("unimplemented: llmp::core::AffinityIndex::resolve");
}
void AffinityIndex::touch(std::string_view /*session_id*/, util::TimePoint /*now*/) {
  throw std::logic_error("unimplemented: llmp::core::AffinityIndex::touch");
}
void AffinityIndex::add_ref(std::string_view /*session_id*/) {
  throw std::logic_error("unimplemented: llmp::core::AffinityIndex::add_ref");
}
void AffinityIndex::drop_ref(std::string_view /*session_id*/) {
  throw std::logic_error("unimplemented: llmp::core::AffinityIndex::drop_ref");
}
void AffinityIndex::sweep(util::TimePoint /*now*/) {
  throw std::logic_error("unimplemented: llmp::core::AffinityIndex::sweep");
}
void AffinityIndex::evict_backend(BackendId /*backend*/, util::TimePoint /*now*/) {
  throw std::logic_error("unimplemented: llmp::core::AffinityIndex::evict_backend");
}

}  // namespace llmp::core
