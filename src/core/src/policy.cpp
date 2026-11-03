// StaticWeightPolicy — llmp-spec §7.1, verbatim:
//   candidates = { b healthy, active(b) < b.slots }
//   base(b)    = speed(b) / (active(b) + 1)
//   warm penalty → base *= warm_penalty
//   tie-break: fewer active → least recently used → cfg.name
// score() is pure math over the Backend snapshot + request (called under L3;
// pure by contract, core.md §2) and NEVER consults the affinity index.
#include <llmp/core/policy.hpp>

#include <algorithm>
#include <limits>

namespace llmp::core {

StaticWeightPolicy::StaticWeightPolicy(const AffinityIndex& affinity,
                                       const util::Options& opts)
    : affinity_(const_cast<AffinityIndex*>(&affinity)), opts_(opts) {}

bool StaticWeightPolicy::excluded(const RouteRequest& req, BackendId id) {
  return std::find(req.exclude.begin(), req.exclude.end(), id) !=
         req.exclude.end();
}

// Index resolution is non-const (touch-free, but the frozen signature says
// so); the mutable pointer carries it through the const method. Returns 0 —
// the BackendId "none" sentinel standing in for the frozen "nullptr = none"
// comment (policy.hpp NOTE(M3)) — when the digest resolves to nothing.
BackendId StaticWeightPolicy::affinity_target(const RouteRequest& req) const {
  if (!req.digest || req.digest->chain.empty()) return 0;
  const auto hit = affinity_->resolve(*req.digest, req.now);
  if (!hit) return 0;
  return hit->backend;
}

double StaticWeightPolicy::score(const Backend& b, const RouteRequest& req) const {
  if (!b.healthy()) return -1.0;             // Unknown/Unhealthy: never (§7.4)
  if (b.active >= b.cfg.slots) return -1.0;  // slot-full filter (§7.1)
  if (excluded(req, b.id)) return -1.0;      // retry blacklist (§7.3): never a
                                             // candidate at decision OR wake
  double s = b.cfg.speed / static_cast<double>(b.active + 1);
  // Warm reservation: a backend whose cache belongs to another session and
  // whose reservation window (measured from the last admit AND release — the
  // cache is complete when a request FINISHES, llmp-spec §7.1) is still open
  // is penalized so it only wins when nothing better exists.
  // cache_reserve == 0 disables the penalty entirely (core.md §2).
  const bool in_window = opts_.cache_reserve.count() > 0 &&
                         req.now - b.warm_since <= opts_.cache_reserve;
  if (opts_.warm_penalty_enabled && b.warm_holder.has_value() &&
      b.warm_holder.value() != req.session.id && in_window) {
    s *= opts_.warm_penalty;
  }
  return s;
}

}  // namespace llmp::core
