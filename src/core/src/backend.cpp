#include <llmp/core/backend.hpp>

#include <utility>

namespace llmp::core {

BackendRegistry::BackendRegistry(const util::Options& opts) : opts_(opts) {}

std::span<Backend* const> BackendRegistry::all() { return {}; }
Backend* BackendRegistry::by_name(std::string_view /*name*/) { return nullptr; }
Backend* BackendRegistry::by_id(BackendId /*id*/) { return nullptr; }
int BackendRegistry::total_slots() const { return 0; }

}  // namespace llmp::core
