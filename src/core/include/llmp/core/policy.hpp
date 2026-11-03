#pragma once
#include <llmp/core/affinity.hpp>
#include <llmp/core/backend.hpp>
#include <llmp/core/router.hpp>
#include <llmp/util/options.hpp>

namespace llmp::core {

struct ScoredBackend { BackendId id; double score; };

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
};

}  // namespace llmp::core
