#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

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
  util::Options opts_;              // M0 placeholder storage
};

}  // namespace llmp::core
