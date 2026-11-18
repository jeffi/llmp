#pragma once
#include <string_view>

#include <llmp/core/affinity.hpp>
#include <llmp/core/backend.hpp>
#include <llmp/core/router.hpp>
#include <llmp/util/options.hpp>

namespace llmp::core {

struct ScoredBackend { BackendId id; double score; };

// M6c (self-tuning.md §5, decision #35): read side of the speed tier. Core
// stays dependency-free — the APP adapts perf::PerfModel to this interface.
// Contract: measured_tps returns true ONLY for a hot (trustworthy) estimate
// of decode tps at k=1; cold/unknown MUST return false so §7.1 falls back to
// the static hint (cold stat ⇒ exact v0.1.1 formula, plan §5 invariant).
class MeasuredSpeedSource {
 public:
  virtual ~MeasuredSpeedSource() = default;
  virtual bool measured_tps(std::string_view backend_name, double& out) const = 0;
};

class SelectionPolicy {
 public:
  virtual ~SelectionPolicy() = default;
  // Affinity target if resolvable (nullptr = none). Default impl uses index.
  virtual BackendId affinity_target(const RouteRequest&) const = 0;
  virtual double score(const Backend&, const RouteRequest&) const = 0;
      // §7.1 formula; returns -1.0 for "not a candidate"
};

class StaticWeightPolicy : public SelectionPolicy {
 public:
  StaticWeightPolicy(const AffinityIndex&, const util::Options&);
  BackendId affinity_target(const RouteRequest&) const override;
  double score(const Backend&, const RouteRequest&) const override;
  // NOTE(m0): spec shows "..." past the ctor; the two pure-virtual overrides
  // are the only remaining public surface named.
  // NOTE(M3): PRIVATE storage/helpers only — frozen public surface unchanged.
  // The index ref arrives const (frozen ctor) but resolve() is non-const
  // (frozen); its mutation is lock/LRU-internal only, so the pointer is held
  // mutable. affinity_target must NOT be consulted by score() (§7.1 purity:
  // a score() that consults affinity breaks the spill/re-decide paths).
  AffinityIndex* const affinity_;
  const util::Options& opts_;
  static bool excluded(const RouteRequest&, BackendId);

 protected:
  // The §7.1 "speed(b)" prior, factored out for TunedPolicy (M6c): the base
  // is the cfg.speed hint; the formula shape, warm penalty and tiebreaks
  // stay in score() — a subclass swaps ONLY the prior's value source.
  virtual double static_hint(const Backend& b) const { return b.cfg.speed; }
};

// speed tier (self-tuning.md §5): effective_speed = hot ? measured tps@1 :
// static hint; everything else is StaticWeightPolicy verbatim. score() runs
// under L3; measured_tps must be a short leaf read (L9 is the documented
// leaf lock — perf.md §4) and NEVER call back into core.
class TunedPolicy : public StaticWeightPolicy {
 public:
  TunedPolicy(const AffinityIndex&, const util::Options&,
              const MeasuredSpeedSource*);  // nullptr ⇒ identical to base

 private:
  double static_hint(const Backend&) const override;
  const MeasuredSpeedSource* src_;
};

}  // namespace llmp::core
