// BackendRegistry — static build from Options.backends (core.md §1). All
// Backend MUTABLE fields are guarded by Router::mtx_ (L3) once a Router
// operates on them; construction itself is single-threaded (app wiring).
#include <llmp/core/backend.hpp>

#include <utility>

namespace llmp::core {

// NOTE(M3): ids are assigned 1-based in Options order so that BackendId 0 is
// the "no backend" sentinel. The frozen policy.hpp comment names affinity
// "none" as `nullptr`; BackendId is uint32_t, so 0 is its stand-in (spec
// ambiguity recorded: core.md §4). Registry iteration order is Options
// order (determinism, core.md §2).
BackendRegistry::BackendRegistry(const util::Options& opts) : opts_(opts) {
  backends_.reserve(opts_.backends.size());
  for (std::size_t i = 0; i < opts_.backends.size(); ++i) {
    auto b = std::make_unique<Backend>();
    b->id = static_cast<BackendId>(i) + 1;  // NOTE(M3): 1-based; 0 = none
    b->cfg = opts_.backends[i];
    backends_.push_back(std::move(b));
  }
  ptrs_.reserve(backends_.size());
  for (auto& b : backends_) ptrs_.push_back(b.get());
}

std::span<Backend* const> BackendRegistry::all() { return ptrs_; }

Backend* BackendRegistry::by_name(std::string_view name) {
  for (Backend* b : ptrs_)
    if (b->cfg.name == name) return b;
  return nullptr;
}

Backend* BackendRegistry::by_id(BackendId id) {
  if (id == 0 || id > ptrs_.size()) return nullptr;
  return ptrs_[id - 1];
}

int BackendRegistry::total_slots() const {
  int n = 0;
  for (const auto& b : backends_) n += b->cfg.slots;
  return n;
}

}  // namespace llmp::core
