#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <llmp/util/options.hpp>
#include <llmp/util/time.hpp>

namespace llmp::core {

using BackendId = uint32_t;
enum class HealthState { Unknown, Healthy, Unhealthy };   // llmp-spec §7.4

struct Backend {                    // fields guarded by Router::mtx_ (L3)
  BackendId id; util::BackendOpt cfg;
  int active = 0;
  HealthState health = HealthState::Unknown;
  util::TimePoint last_ok, last_used, down_since;
  std::string last_error;
  std::optional<std::string> warm_holder;   // session whose cache lives here
  util::TimePoint warm_since;               // refreshed at admit AND release (§7.1)
  // M6d (load tier): projection of this backend's bound-FIFO depth, stamped
  // by the Router under L3 immediately before every score() pass. Valid ONLY
  // inside selection; no other reader, never persisted.
  int queued_hint = 0;
  bool healthy() const { return health == HealthState::Healthy; }
};

class BackendRegistry {             // built once from Options.backends
 public:
  explicit BackendRegistry(const util::Options&);
  std::span<Backend* const> all();
  Backend* by_name(std::string_view);
  Backend* by_id(BackendId);
  int total_slots() const;

 private:
  // NOTE(M3): PRIVATE storage only — frozen public surface unchanged. The
  // registry owns the Backend objects (stable addresses for Backend* and
  // Lease::backend_ref()); ptrs_ is the span view all() hands out. Ids are
  // assigned 1-based so BackendId 0 is the "none" sentinel the frozen
  // policy.hpp comment ("nullptr = none") stands in for (llmp-spec §5.2).
  util::Options opts_;              // configuration snapshot
  std::vector<std::unique_ptr<Backend>> backends_;
  std::vector<Backend*> ptrs_;
};

}  // namespace llmp::core
